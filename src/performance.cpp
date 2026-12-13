#include "performance.h"
#include <cwchar>
#include <string_view>
#include <objidl.h>
namespace Gdiplus {
using std::max;
using std::min;
} // namespace Gdiplus
#include <gdiplus.h>

#pragma comment(lib, "Gdi32.lib")
#pragma comment(lib, "User32.lib")

namespace tmgr {
namespace {
using Text = std::wstring_view;
int width(RECT r) { return r.right - r.left; }
int height(RECT r) { return r.bottom - r.top; }
RECT inset(RECT r, int x, int y) { return {r.left + x, r.top + y, r.right - x, r.bottom - y}; }
COLORREF mix(COLORREF base, COLORREF ink, int percent) {
    auto channel = [=](int a, int b) { return (a * (100 - percent) + b * percent + 50) / 100; };
    return RGB(channel(GetRValue(base), GetRValue(ink)), channel(GetGValue(base), GetGValue(ink)),
               channel(GetBValue(base), GetBValue(ink)));
}
Gdiplus::Color gpColor(COLORREF c, BYTE alpha = 255) {
    return Gdiplus::Color(alpha, GetRValue(c), GetGValue(c), GetBValue(c));
}
Str amount(double n, Text unit) {
    if (n < 0 || !std::isfinite(n)) return {};
    wchar_t value[48]{};
    swprintf_s(value, unit == L"GB" || n < 1 ? L"%.1f" : L"%.0f", n);
    Str text = value;
    if (unit != L"%" && !unit.empty()) text += L' ';
    text += unit;
    return text;
}
Text title(const Device& d) {
    if (d.key == L"cpu") return L"CPU";
    if (d.key.starts_with(L"gpu:")) return Text(d.name).substr(0, d.name.find(L'（'));
    return d.name;
}
Str chartCacheKey(const Str& devKey, size_t idx) {
    return devKey + L"#" + std::to_wstring(idx);
}
// Detect if cur is prev shifted left by 1 sample (standard 1-second tick update).
bool isShiftOne(const std::vector<double>& prev, const std::vector<double>& cur) {
    if (prev.size() < 2 || cur.size() < 2) return false;
    if (cur.size() == prev.size() + 1) {
        for (size_t i = 0; i < prev.size(); ++i)
            if (std::abs(prev[i] - cur[i]) > 1e-4) return false;
        return true;
    }
    if (cur.size() == prev.size() && cur.size() >= 3) {
        const size_t n = std::min<size_t>(cur.size() - 1, 10);
        for (size_t i = 0; i < n; ++i)
            if (std::abs(prev[prev.size() - n + i] - cur[cur.size() - 1 - n + i]) > 1e-4) return false;
        return true;
    }
    return false;
}

// The view draws into the caller's buffer. Restore its clip, fonts, pens and text settings.
struct Canvas {
    HDC dc;
    int saved, dpi;
    bool dark;
    COLORREF paper, text, muted, rule, active, hover, accent;
    HFONT fonts[33]{};
    double blendT = 1.0;
    const std::unordered_map<Str, std::vector<double>>* prevValues{};
    const std::unordered_map<Str, std::vector<double>>* prevSecondary{};
    const std::unordered_map<Str, double>* prevCeilings{};

    Canvas(HDC target, UINT scale, bool night)
        : dc(target), saved(SaveDC(dc)), dpi(scale ? int(scale) : 96), dark(night),
          paper(dark ? RGB(39, 39, 39) : RGB(255, 255, 255)), text(dark ? RGB(247, 247, 247) : RGB(27, 27, 27)),
          muted(dark ? RGB(201, 201, 201) : RGB(93, 93, 93)), rule(dark ? RGB(64, 64, 64) : RGB(231, 231, 231)),
          active(dark ? RGB(62, 62, 62) : RGB(238, 238, 238)), hover(dark ? RGB(52, 52, 52) : RGB(246, 246, 246)),
          accent(dark ? RGB(96, 205, 255) : RGB(0, 103, 192)) {
        if (!saved) return;
        SetBkMode(dc, TRANSPARENT);
        SetTextAlign(dc, TA_LEFT | TA_TOP | TA_NOUPDATECP);
        SelectObject(dc, GetStockObject(DC_PEN));
        SelectObject(dc, GetStockObject(DC_BRUSH));
    }
    ~Canvas() {
        if (saved) RestoreDC(dc, saved);
        for (auto font : fonts)
            if (font) DeleteObject(font);
    }
    int px(int dip) const { return MulDiv(dip, dpi, 96); }
    float fpx(float dip) const { return dip * float(dpi) / 96.f; }
    void font(int size) {
        auto& face = fonts[size];
        if (!face)
            face = CreateFontW(-px(size), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                               CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
        if (face) SelectObject(dc, face);
    }
    int extent(Text s, int size) {
        font(size);
        SIZE measured{};
        GetTextExtentPoint32W(dc, s.data(), int(s.size()), &measured);
        return measured.cx;
    }
    void label(RECT r, Text s, int size, COLORREF color, UINT align = DT_LEFT, int minimum = 0) {
        if (s.empty() || width(r) <= 0 || height(r) <= 0) return;
        if (minimum)
            while (size > minimum && extent(s, size) > width(r)) --size;
        font(size);
        SetTextColor(dc, color);
        DrawTextW(dc, s.data(), int(s.size()), &r, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS | align);
    }
    void fill(RECT r, COLORREF color, int radius = 0, float alpha = 1.f) {
        if (width(r) <= 0 || height(r) <= 0 || alpha <= 0.002f) return;
        Surface surf(dc);
        if (surf.valid()) {
            if (radius > 0)
                surf.fillRoundRect(float(r.left), float(r.top), float(width(r)), float(height(r)), float(radius), color,
                                   alpha);
            else
                surf.fillRectAlpha(r, color, alpha);
            return;
        }
        SetDCBrushColor(dc, color);
        if (!radius)
            FillRect(dc, &r, HBRUSH(GetStockObject(DC_BRUSH)));
        else {
            auto old = SelectObject(dc, GetStockObject(NULL_PEN));
            RoundRect(dc, r.left, r.top, r.right, r.bottom, 2 * radius, 2 * radius);
            SelectObject(dc, old);
        }
    }
    void outline(RECT r, COLORREF color) {
        SetDCBrushColor(dc, color);
        FrameRect(dc, &r, HBRUSH(GetStockObject(DC_BRUSH)));
    }
    COLORREF ink(COLORREF color) const { return dark ? mix(color, RGB(255, 255, 255), 32) : color; }

    enum class Overlay { none, dashed, kernel };
    COLORREF kernelColor() const { return dark ? RGB(255, 157, 135) : RGB(196, 66, 42); }

    void plot(RECT box, const Chart& c, COLORREF color, bool miniature = false, Overlay overlay = Overlay::dashed,
              const Str& key = {}, bool showLiveDot = true) {
        if (width(box) < 4 || height(box) < 4) return;
        const COLORREF stroke = ink(color);
        const RECT r = inset(box, 1, 1);
        const COLORREF plotBg = dark ? mix(paper, RGB(0, 0, 0), 8) : paper;
        fill(r, plotBg);

        double ceiling = c.ceiling > 0 && std::isfinite(c.ceiling) ? c.ceiling : 1.0;
        const std::vector<double>* prevMain = nullptr;
        const std::vector<double>* prevSec = nullptr;
        if (blendT < 0.995 && !key.empty() && prevValues && prevCeilings) {
            if (auto it = prevCeilings->find(key); it != prevCeilings->end() && it->second > 0) {
                ceiling = it->second + (ceiling - it->second) * blendT;
            }
            if (auto it = prevValues->find(key); it != prevValues->end()) prevMain = &it->second;
            if (prevSecondary)
                if (auto it = prevSecondary->find(key); it != prevSecondary->end()) prevSec = &it->second;
        }
        const double scale = ceiling > 0 && std::isfinite(ceiling) ? ceiling : 1.0;

        // Draw subtle background grid first so the translucent gradient fill blends harmoniously over it.
        if (!miniature) {
            const int cols = width(r) >= px(430) ? 20 : width(r) >= px(180) ? 12 : width(r) >= px(90) ? 6 : 3;
            const int rows = height(r) >= px(180) ? 10 : height(r) >= px(85) ? 5 : height(r) >= px(45) ? 3 : 2;
            const auto grid = mix(plotBg, stroke, dark ? 22 : 16);
            for (int i = 1; i < cols; ++i) {
                const int x = r.left + MulDiv(width(r), i, cols);
                fill({x, r.top, x + 1, r.bottom}, grid);
            }
            for (int i = 1; i < rows; ++i) {
                const int y = r.top + MulDiv(height(r), i, rows);
                fill({r.left, y, r.right, y + 1}, grid);
            }
        }

        // High-precision anti-aliased curve + vertical gradient area fill via GDI+.
        const int gpSave = SaveDC(dc);
        {
            Gdiplus::Graphics g(dc);
            g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
            g.SetClip(Gdiplus::Rect(r.left, r.top, width(r), height(r)));

            const float leftF = float(r.left);
            const float topF = float(r.top);
            const float wF = float(std::max(1, width(r) - 1));
            const float hF = float(std::max(1, height(r) - 1));
            const float bottomF = float(r.bottom);
            const float stepX = wF / 59.f;

            auto drawSeries = [&](const std::vector<double>& series, const std::vector<double>* prev, bool shade,
                                  COLORREF lineCol, bool dashed, bool drawDot) {
                const bool shifted = (blendT < 0.995 && prev && isShiftOne(*prev, series));
                const float shiftOffset = shifted ? float(1.0 - blendT) * stepX : 0.f;

                Gdiplus::PointF pts[64]{};
                int count = 0;
                bool hasLast = false;
                Gdiplus::PointF lastPt{};

                Gdiplus::Pen pen(gpColor(lineCol, 245),
                                 miniature ? std::max(1.1f, fpx(1.1f)) : std::max(1.4f, fpx(1.55f)));
                pen.SetLineJoin(Gdiplus::LineJoinRound);
                pen.SetStartCap(Gdiplus::LineCapRound);
                pen.SetEndCap(Gdiplus::LineCapRound);
                if (dashed) {
                    const Gdiplus::REAL dashPattern[2] = {3.5f, 2.5f};
                    pen.SetDashPattern(dashPattern, 2);
                }

                Gdiplus::LinearGradientBrush gradBrush(
                    Gdiplus::PointF(leftF, topF), Gdiplus::PointF(leftF, bottomF),
                    gpColor(lineCol, miniature ? (dark ? 78 : 54) : (dark ? 96 : 62)),
                    gpColor(lineCol, dark ? 10 : 6));

                auto flush = [&] {
                    if (count <= 0) return;
                    if (shade && count > 1) {
                        Gdiplus::PointF poly[66]{};
                        for (int i = 0; i < count; ++i) poly[i] = pts[i];
                        poly[count] = Gdiplus::PointF(pts[count - 1].X, bottomF);
                        poly[count + 1] = Gdiplus::PointF(pts[0].X, bottomF);
                        g.FillPolygon(&gradBrush, poly, count + 2);
                    }
                    if (count > 1) {
                        g.DrawLines(&pen, pts, count);
                    } else {
                        Gdiplus::SolidBrush dotB(gpColor(lineCol, 245));
                        g.FillEllipse(&dotB, pts[0].X - 1.f, pts[0].Y - 1.f, 2.f, 2.f);
                    }
                    lastPt = pts[count - 1];
                    hasLast = true;
                    count = 0;
                };

                const size_t n = std::min<size_t>(60, series.size());
                // If smoothly shifting left by 1 sample, prepend the exiting left edge sample for seamless entry.
                if (shifted && n == 60 && prev && !prev->empty()) {
                    const double v0 = (*prev)[prev->size() >= 60 ? prev->size() - 60 : 0];
                    if (v0 >= 0 && std::isfinite(v0)) {
                        const float x = leftF - stepX + shiftOffset;
                        const float y = topF + hF - float(std::min(1.0, v0 / scale)) * hF;
                        pts[count++] = Gdiplus::PointF(x, y);
                    }
                }
                for (size_t i = 0; i < n; ++i) {
                    double v = series[series.size() - n + i];
                    if (!shifted && blendT < 0.995 && prev && prev->size() == series.size()) {
                        const double pv = (*prev)[prev->size() - n + i];
                        if (pv >= 0 && v >= 0 && std::isfinite(pv) && std::isfinite(v))
                            v = pv + (v - pv) * blendT;
                    }
                    if (v < 0 || !std::isfinite(v)) {
                        flush();
                        continue;
                    }
                    const float x = leftF + float(60 - n + i) * stepX + shiftOffset;
                    const float y = topF + hF - float(std::min(1.0, v / scale)) * hF;
                    pts[count++] = Gdiplus::PointF(x, y);
                }
                flush();

                if (drawDot && !miniature && hasLast && width(r) >= px(120) && height(r) >= px(60)) {
                    const float dotX = std::min(lastPt.X, leftF + wF - 1.5f);
                    const float dotY = lastPt.Y;
                    const float haloR = fpx(4.2f);
                    const float coreR = fpx(2.1f);
                    Gdiplus::SolidBrush halo(gpColor(lineCol, dark ? 76 : 56));
                    Gdiplus::SolidBrush core(gpColor(lineCol, 255));
                    g.FillEllipse(&halo, dotX - haloR, dotY - haloR, haloR * 2.f, haloR * 2.f);
                    g.FillEllipse(&core, dotX - coreR, dotY - coreR, coreR * 2.f, coreR * 2.f);
                }
            };

            drawSeries(c.values, prevMain, true, stroke, false, showLiveDot);
            if (overlay != Overlay::none && !c.secondary.empty()) {
                const bool kernel = overlay == Overlay::kernel;
                const auto line = kernel ? kernelColor() : mix(stroke, text, 22);
                drawSeries(c.secondary, prevSec, false, line, !kernel, false);
            }
        }
        if (gpSave) RestoreDC(dc, gpSave);

        outline(box, mix(rule, stroke, dark ? 52 : 64));
    }

    void device(RECT row, const Device& d, bool chosen, float hoverT, const Str& devKey) {
        const auto card = inset(row, px(4), px(2));
        const int middle = (row.top + row.bottom) / 2;
        if (chosen) {
            fill(card, mix(active, text, int(hoverT * 3.f)), px(5));
        } else if (hoverT > 0.01f) {
            fill(card, hover, px(5), hoverT);
        }
        RECT chart{row.left + px(14), middle - px(22), row.left + px(78), middle + px(22)};
        if (!d.charts.empty()) plot(chart, d.charts.front(), d.color, true, Overlay::dashed, chartCacheKey(devKey, 0), false);
        const int x = chart.right + px(10), end = row.right - px(9);
        Text main = title(d), extra, value = d.summary;
        if (d.key.starts_with(L"net:")) {
            const auto sep = main.find(L" · ");
            if (sep != Text::npos) {
                extra = main.substr(sep + 3);
                main = main.substr(0, sep);
            }
            if (!value.empty() && extent(value, 12) > end - x) {
                const auto at = value.find(L"  ");
                if (at != Text::npos) {
                    if (!extra.empty()) main = extent(d.name, 13) <= end - x ? Text(d.name) : extra;
                    extra = value.substr(0, at);
                    value.remove_prefix(at + 2);
                }
            }
        } else if (d.key.starts_with(L"gpu:"))
            extra = d.model;
        const int y = middle - px(extra.empty() ? 21 : 29);
        label({x, y, end, y + px(24)}, main, 16, text, DT_LEFT, 13);
        int line = y + px(24);
        if (!extra.empty()) {
            label({x, line, end, line + px(17)}, extra, 12, muted);
            line += px(17);
        }
        label({x, line, end, line + px(18)}, value, 13, muted, DT_LEFT, 11);
    }

    static int processorColumns(RECT r, int n) {
        double best = 1e9;
        int columns = 1;
        for (int x = 1; x <= n; ++x) {
            const int y = (n + x - 1) / x;
            const double ratio = double(width(r)) * y / (double(height(r)) * x);
            const double cost = std::abs(std::log(ratio / 1.8)) + 3. * (x * y - n) / n;
            if (cost < best) {
                best = cost;
                columns = x;
            }
        }
        return columns;
    }

    void cpuChart(RECT r, const Device& d, bool compact, const PerformanceView& view) {
        if (d.charts.empty()) return;
        const int caption = view.summary ? 0 : px(compact ? 18 : 22);
        const auto grid = inset(r, 0, caption);
        if (height(grid) < 4 || width(grid) < 4) return;
        const int total = d.charts.size() > 1 ? 1 : 0;
        const bool split = view.logical && d.charts.size() > 2;
        const int n = split ? int(d.charts.size()) - 2 : 1;
        const int columns = processorColumns(grid, n), rows = (n + columns - 1) / columns;
        const int gap = std::min({px(compact ? 3 : 5), width(grid) / columns / 6, height(grid) / rows / 6});
        const auto overlay = view.kernel ? Overlay::kernel : Overlay::none;
        bool hasKernel = false;
        for (int i = 0; i < n; ++i) {
            const int row = i / columns, col = i % columns;
            const int w = width(grid) + gap, h = height(grid) + gap;
            const RECT cell{grid.left + w * col / columns, grid.top + h * row / rows,
                            grid.left + w * (col + 1) / columns - gap, grid.top + h * (row + 1) / rows - gap};
            const size_t chartIdx = size_t(split ? i + 2 : total);
            const auto& chart = d.charts[chartIdx];
            plot(cell, chart, d.color, false, overlay, chartCacheKey(d.key, chartIdx), !split);
            hasKernel |= !chart.secondary.empty();
        }
        if (view.summary) return;
        const int size = compact ? 12 : 13;
        const RECT heading{r.left, r.top, r.right, grid.top};
        const Text name = split ? L"% 利用率（逻辑处理器）" : L"% 利用率";
        label(heading, name, size, muted);
        label(heading, L"100%", size, muted, DT_RIGHT);
        if (view.kernel && hasKernel) {
            const int x = r.left + extent(name, size) + px(14), y = r.top + caption / 2;
            fill({x, y, x + px(13), y + px(2)}, kernelColor(), px(1));
            label({x + px(17), r.top, r.right - px(50), grid.top}, L"内核时间", size, kernelColor());
        }
        RECT axis{r.left, grid.bottom, r.right, r.bottom};
        label(axis, L"60 秒", compact ? 11 : 12, muted);
        label(axis, L"0", compact ? 11 : 12, muted, DT_RIGHT);
    }

    void charts(RECT r, const Device& d, bool compact) {
        const int count = int(d.charts.size());
        if (!count) return;
        const int first = count > 1 ? 1 : 0;
        const int n = count - first;
        const int cols = n > 2 ? 2 : 1;
        const int rows = (n + cols - 1) / cols;
        const int gap = px(compact ? 8 : 14), caption = px(compact ? 18 : 22);
        const int h = height(r) - caption;
        for (int i = 0; i < n; ++i) {
            const size_t chartIdx = size_t(first + i);
            const Chart& c = d.charts[chartIdx];
            const int row = i / cols, col = i % cols;
            RECT cell{r.left + (width(r) + gap) * col / cols, r.top + h * row / rows,
                      r.left + (width(r) + gap) * (col + 1) / cols - gap, r.top + h * (row + 1) / rows};
            if (i == n - 1) cell.right = r.right;
            if (row + 1 < rows) cell.bottom -= px(compact ? 2 : 5);
            if (n == 2 && d.key.starts_with(L"disk:")) {
                const int extra = h / 10;
                if (i == 0)
                    cell.bottom += extra;
                else
                    cell.top += extra;
            }
            const int size = compact ? 12 : 13;
            Str right = amount(c.ceiling, c.unit);
            Str left = c.label;
            if (cols == 2 && c.unit == L"%") {
                if (!c.values.empty()) right = amount(c.values.back(), L"%");
            } else if (c.unit == L"%")
                left = L"% " + left;
            const int split = cell.right - extent(right, size);
            label({cell.left, cell.top, split - px(4), cell.top + caption}, left, size, muted, DT_LEFT, 11);
            label({split, cell.top, cell.right, cell.top + caption}, right, size, muted, DT_RIGHT);
            cell.top += caption;
            plot(cell, c, d.color, false, Overlay::dashed, chartCacheKey(d.key, chartIdx), true);
        }
        RECT axis{r.left, r.bottom - caption, r.right, r.bottom};
        label(axis, L"60 秒", compact ? 11 : 12, muted);
        label(axis, L"0", compact ? 11 : 12, muted, DT_RIGHT);
    }

    void composition(RECT r, const Device& d, bool compact, double smoothRatio) {
        const int top = r.top + px(compact ? 18 : 22);
        label({r.left, r.top, r.right, top}, L"内存组成", compact ? 12 : 13, muted);
        r.top = top;
        if (height(r) < 3) return;
        const auto stroke = ink(d.color);
        Surface surf(dc);
        const float rad = float(px(4));
        if (surf.valid()) {
            surf.fillRoundRect(float(r.left), float(r.top), float(width(r)), float(height(r)), rad,
                               dark ? mix(paper, RGB(0, 0, 0), 10) : mix(paper, rule, 25), 1.f);
            surf.strokeRoundRect(float(r.left), float(r.top), float(width(r)), float(height(r)), rad, 1.f,
                                 mix(rule, stroke, dark ? 52 : 64), 1.f);
        } else {
            outline(r, stroke);
        }
        double ratio = smoothRatio;
        if (ratio < 0.0) {
            if (d.charts.empty() || d.charts.front().values.empty()) return;
            const auto& usage = d.charts.front();
            const double v = usage.values.back();
            if (!std::isfinite(v) || v < 0 || !(usage.ceiling > 0)) return;
            ratio = std::clamp(v / usage.ceiling, 0.0, 1.0);
        }
        const float fillW = float(std::max(0, width(r) - 2)) * float(std::clamp(ratio, 0.0, 1.0));
        if (fillW > 1.f) {
            if (surf.valid()) {
                const COLORREF c0 = mix(paper, stroke, dark ? 28 : 16);
                const COLORREF c1 = mix(paper, stroke, dark ? 52 : 34);
                surf.fillHorizontalGradientRoundRect(float(r.left + 1), float(r.top + 1), fillW,
                                                     float(std::max(1, height(r) - 2)), std::max(1.f, rad - 1.f), c0,
                                                     c1, 1.f);
                const float tipX = float(r.left + 1) + fillW;
                surf.fillRoundRect(tipX - 1.f, float(r.top + 1), float(std::max(2, px(2))),
                                   float(std::max(1, height(r) - 2)), 1.f, stroke, 0.95f);
            } else {
                const int x = r.left + 1 + int(fillW);
                fill({r.left + 1, r.top + 1, x, r.bottom - 1}, mix(paper, stroke, dark ? 31 : 18));
                fill({x, r.top, x + 1, r.bottom}, stroke);
            }
        }
    }

    void readings(RECT r, const Device& d, bool compact) {
        const bool cpu = d.key == L"cpu" && d.stats.size() == 6;
        const bool narrow = width(r) < px(520);
        const int gap = px(narrow ? 12 : 26);
        const int detailW = d.details.empty() ? 0 : std::min(px(420), width(r) * (narrow ? 42 : 44) / 100);
        const int split = r.right - detailW;
        const int statsW = width(r) - detailW - (detailW ? gap : 0);
        const int rows = cpu ? 3 : (int(d.stats.size()) + 1) / 2;
        const int rowH = std::min(px(60), height(r) / std::max(1, rows));
        const int caption = px(compact ? 16 : 20);
        int index = 0;
        for (int row = 0; row < rows; ++row) {
            const int count = cpu ? (row == 1 ? 3 : row == 2 ? 1 : 2) : std::min(2, int(d.stats.size()) - index);
            const int top = r.top + row * rowH;
            for (int col = 0; col < count; ++col, ++index) {
                const auto& [name, value] = d.stats[index];
                const int right = r.left + statsW * (col + 1) / count - px(3);
                int x = r.left + statsW * col / count;
                if (d.key.starts_with(L"net:") || (d.key.starts_with(L"disk:") && row == 1)) {
                    const bool dashed = d.key.starts_with(L"net:") ? col == 0 : col == 1;
                    const int length = dashed ? px(4) : rowH;
                    for (int y = top + px(3); y < top + rowH - px(5); y += length + px(2))
                        fill({x, y, x + px(2), std::min(y + length, top + rowH - px(5))}, ink(d.color));
                    x += px(8);
                }
                label({x, top, right, top + caption}, name, compact ? 12 : 14, muted, DT_LEFT, 11);
                const int size = compact ? 17 : (cpu && row == 1) ? 19 : 22;
                label({x, top + caption, right, top + rowH - px(compact ? 1 : 6)}, value, size, text, DT_LEFT, 11);
            }
        }
        const int lineH = std::min(px(compact ? 18 : 23), height(r) / std::max(1, int(d.details.size())));
        const int size = compact || narrow ? 12 : 14;
        auto spec = [narrow](Text key) -> Text {
            if (narrow && key == L"专用 GPU 内存容量") return L"专用内存容量";
            if (narrow && key == L"共享 GPU 内存容量") return L"共享内存容量";
            return key;
        };
        int labelWidth = 0;
        for (const auto& [key, value] : d.details) labelWidth = std::max(labelWidth, extent(spec(key), size));
        labelWidth = std::min(labelWidth, detailW * 55 / 100);
        int y = r.top;
        for (const auto& [key, value] : d.details) {
            label({split, y, split + labelWidth, y + lineH}, spec(key), size, muted, DT_LEFT, 11);
            label({split + labelWidth + px(5), y, r.right, y + lineH}, value, size, text, DT_RIGHT, 11);
            y += lineH;
        }
    }

    void detail(RECT r, const Device& d, const PerformanceView& view, double memSmooth, int enterOffsetY) {
        const bool compact = height(r) < px(510);
        const bool narrow = width(r) < px(520);
        const bool memory = d.key == L"memory";
        r = inset(r, px(narrow ? 14 : 26), px(compact ? 8 : 19));
        r.top += enterOffsetY;
        if (width(r) <= 0 || height(r) <= 0) return;
        const Text main = title(d);
        const int titleFont = compact || narrow ? 24 : 30, modelFont = narrow ? 15 : 17;
        const int titleW = extent(main, titleFont) + px(12);
        const bool stack = !d.model.empty() && titleW + extent(d.model, modelFont) > width(r);
        int bottom = r.top + px(compact ? 32 : 43);
        label({r.left, r.top, stack ? r.right : r.left + titleW, bottom}, main, titleFont, text, DT_LEFT, 18);
        if (stack) {
            const int next = bottom + px(compact ? 19 : 23);
            label({r.left, bottom, r.right, next}, d.model, modelFont, text, DT_LEFT, 12);
            bottom = next;
        } else {
            label({r.left + titleW, r.top + px(6), r.right, bottom}, d.model, modelFont, text, DT_RIGHT);
        }
        r.top = bottom + px(compact ? 5 : 14);
        const int statsRows = (int(d.stats.size()) + 1) / 2;
        const int desired = std::max(statsRows * px(compact ? 41 : 54), int(d.details.size()) * px(compact ? 16 : 21));
        const int reserve = std::min(desired, std::max(0, height(r) - px(140)));
        const int start = r.bottom - reserve;
        const int band = memory ? px(compact ? 38 : 65) : 0;
        const int end = start - px(compact ? 7 : 16);
        const RECT plotArea{r.left, r.top, r.right, end - band};
        if (d.key == L"cpu")
            cpuChart(plotArea, d, compact, view);
        else
            charts(plotArea, d, compact);
        if (memory) composition({r.left, end - band, r.right, end}, d, compact, memSmooth);
        readings({r.left, start, r.right, r.bottom}, d, compact);
    }
};
} // namespace

void PerformanceView::setDividerWidthDip(int d) {
    dividerDip = double(std::clamp(d, 156, 380));
    dividerSpring.snap(dividerDip);
}

Str PerformanceView::selectedDeviceKey(const Hardware* hw) const {
    if (hw && selected >= 0 && selected < int(hw->devices.size())) return hw->devices[selected].key;
    return savedDeviceKey;
}

void PerformanceView::applySavedDevice(const Hardware& hw) {
    if (savedDeviceKey.empty() || hw.devices.empty()) return;
    for (int i = 0; i < int(hw.devices.size()); ++i) {
        if (hw.devices[i].key == savedDeviceKey) {
            selected = i;
            lastSelection = i;
            savedDeviceKey.clear();
            return;
        }
    }
    savedDeviceKey.clear();
}

int PerformanceView::clampDividerDip(double dipVal, RECT area, UINT dpi) const {
    const int scale = dpi ? int(dpi) : 96;
    const int maxPx = std::min(MulDiv(380, scale, 96), width(area) * 46 / 100);
    const int minPx = std::min(MulDiv(156, scale, 96), maxPx);
    const int maxDip = std::max(120, MulDiv(maxPx, 96, scale));
    const int minDip = std::min(maxDip, MulDiv(minPx, 96, scale));
    return std::clamp(int(std::lround(dipVal)), minDip, maxDip);
}

int PerformanceView::dividerX(RECT area, UINT dpi) const {
    const int scale = dpi ? int(dpi) : 96;
    const double curDip = dividerSpring.initialized ? dividerSpring.value : dividerDip;
    const int clampedDip = clampDividerDip(curDip, area, dpi);
    const int leftW = std::min(MulDiv(clampedDip, scale, 96), width(area) * 46 / 100);
    return area.left + std::max(0, leftW);
}

bool PerformanceView::overDivider(POINT pt, RECT area, UINT dpi) const {
    if (summary || width(area) <= 0 || pt.y < area.top || pt.y >= area.bottom) return false;
    const int divX = dividerX(area, dpi);
    const int half = MulDiv(5, dpi ? int(dpi) : 96, 96);
    return pt.x >= divX - half && pt.x <= divX + half;
}

bool PerformanceView::beginDividerDrag(POINT pt, RECT area, UINT dpi, bool twice) {
    if (!overDivider(pt, area, dpi)) return false;
    if (twice) {
        dividerDip = 214.0;
        dividerSpring.setTarget(214.0);
        return true;
    }
    const int curX = dividerX(area, dpi);
    dividerDragging = true;
    dividerDragOffset = pt.x - curX;
    dividerSpring.snap(dividerSpring.value);
    return true;
}

void PerformanceView::updateDividerDrag(POINT pt, RECT area, UINT dpi) {
    if (!dividerDragging) return;
    const int scale = dpi ? int(dpi) : 96;
    const int targetX = pt.x - dividerDragOffset;
    const int desiredPx = targetX - area.left;
    const double desiredDip = double(desiredPx) * 96.0 / double(scale);
    const int clamped = clampDividerDip(desiredDip, area, dpi);
    dividerDip = double(clamped);
    dividerSpring.snap(dividerDip);
}

void PerformanceView::endDividerDrag() {
    dividerDragging = false;
}

int PerformanceView::limit(const Hardware& hw) const {
    return std::max(0, int(hw.devices.size()) * itemHeight - height(list));
}
RECT PerformanceView::thumb(const Hardware& hw) const {
    const int travel = height(list);
    const int maximum = limit(hw);
    if (!maximum || travel <= 0) return {};
    const int length = std::min(travel, std::max(itemHeight / 3, MulDiv(travel, travel, maximum + travel)));
    const int y = list.top + MulDiv(scroll, travel - length, maximum);
    return {list.right - gutter, y, list.right, y + length};
}
bool PerformanceView::overBar(POINT pt, const Hardware& hw) const {
    if (summary || !itemHeight) return false;
    const auto bar = thumb(hw);
    return width(bar) > 0 && PtInRect(&bar, pt) != FALSE;
}
bool PerformanceView::beginBarDrag(POINT pt, const Hardware& hw) {
    if (!overBar(pt, hw)) return false;
    const auto bar = thumb(hw);
    barDragging = true;
    barDragStartY = pt.y;
    barDragStartScroll = scroll;
    barDragRange = std::max(1, height(list) - height(bar));
    scrollSpring.snap(double(scroll));
    barActivity = 0.6;
    return true;
}
void PerformanceView::updateBarDrag(POINT pt, const Hardware& hw) {
    if (!barDragging) return;
    const int maximum = limit(hw);
    const int shift = MulDiv(pt.y - barDragStartY, maximum, std::max(1, barDragRange));
    scroll = std::clamp(barDragStartScroll + shift, 0, maximum);
    scrollSpring.snap(double(scroll));
    barActivity = 0.6;
}
void PerformanceView::endBarDrag() {
    barDragging = false;
}
void PerformanceView::select(int index, const Hardware& hw) {
    const int next = std::clamp(index, 0, std::max(0, int(hw.devices.size()) - 1));
    if (next != selected) detailProgress = 0.f;
    selected = next;
    lastSelection = selected;
    savedDeviceKey.clear();
    const int maximum = limit(hw);
    int target = int(std::lround(scrollSpring.initialized ? scrollSpring.target : double(scroll)));
    const int top = selected * itemHeight;
    if (top < target)
        target = top;
    else if (top + itemHeight > target + height(list))
        target = top + itemHeight - height(list);
    target = std::clamp(target, 0, maximum);
    if (scrollSpring.initialized) {
        scrollSpring.setTarget(double(target));
        if (target != scroll) barActivity = 0.55;
    } else {
        scroll = target;
        scrollSpring.snap(double(scroll));
    }
}
void PerformanceView::wheel(double steps, const Hardware& hw) {
    if (summary) return;
    const int maximum = limit(hw);
    if (!scrollSpring.initialized) scrollSpring.snap(double(scroll));
    const double target = std::clamp(scrollSpring.target - steps * double(itemHeight), 0.0, double(maximum));
    scrollSpring.setTarget(target);
    barActivity = 0.65;
}
bool PerformanceView::click(POINT pt, const Hardware& hw) {
    if (summary || !itemHeight || !PtInRect(&list, pt)) return false;
    const auto bar = thumb(hw);
    if (width(bar) && pt.x >= bar.left) {
        const int page = std::max(itemHeight, height(list) - itemHeight);
        const int maximum = limit(hw);
        if (!scrollSpring.initialized) scrollSpring.snap(double(scroll));
        if (pt.y < bar.top)
            scrollSpring.setTarget(std::max(0.0, scrollSpring.target - page));
        else if (pt.y >= bar.bottom)
            scrollSpring.setTarget(std::min(double(maximum), scrollSpring.target + page));
        barActivity = 0.6;
        return true;
    }
    const int index = (pt.y - list.top + scroll) / itemHeight;
    if (index >= int(hw.devices.size())) return false;
    select(index, hw);
    return true;
}

void PerformanceView::onNewHardware(const std::shared_ptr<const Hardware>& hw) {
    if (!hw) return;
    applySavedDevice(*hw);
    if (lastHardware && lastHardware.get() != hw.get()) {
        prevValues.clear();
        prevSecondary.clear();
        prevCeilings.clear();
        for (const auto& d : lastHardware->devices) {
            for (size_t i = 0; i < d.charts.size(); ++i) {
                const Str key = chartCacheKey(d.key, i);
                prevValues[key] = d.charts[i].values;
                if (!d.charts[i].secondary.empty()) prevSecondary[key] = d.charts[i].secondary;
                prevCeilings[key] = d.charts[i].ceiling;
            }
        }
        sampleBlend = 0.0;
    }
    lastHardware = hw;
}

void PerformanceView::onThemeOrPageEnter() {
    detailProgress = 0.f;
}

bool PerformanceView::step(double dt, const Hardware* hw, POINT mouse, RECT area, UINT dpi) {
    bool active = false;
    if (dividerSpring.step(dt)) active = true;
    const bool divHot = dividerDragging || overDivider(mouse, area, dpi);
    if (approach(dividerHoverT, divHot ? 1.f : 0.f, divHot ? 20.f : 12.f, dt)) active = true;

    if (detailProgress < 1.f) {
        detailProgress = std::min(1.f, detailProgress + float(dt / 0.17));
        if (detailProgress < 1.f) active = true;
    }

    if (sampleBlend < 1.0) {
        sampleBlend = std::min(1.0, sampleBlend + dt / 0.30);
        if (sampleBlend < 1.0) active = true;
    }

    if (hw) {
        const int maximum = limit(*hw);
        if (!barDragging) {
            scrollSpring.target = std::clamp(scrollSpring.target, 0.0, double(maximum));
            if (scrollSpring.step(dt)) {
                scroll = std::clamp(int(std::lround(scrollSpring.value)), 0, maximum);
                active = true;
            } else {
                scroll = std::clamp(int(std::lround(scrollSpring.target)), 0, maximum);
            }
        }
        if (barActivity > 0.0) {
            barActivity = std::max(0.0, barActivity - dt);
            if (barActivity > 0.0) active = true;
        }
        const auto bar = thumb(*hw);
        const bool barHot = barDragging || (width(bar) > 0 && mouse.x >= list.right - gutter - 4 &&
                                            mouse.x <= list.right + 4 && mouse.y >= list.top && mouse.y < list.bottom) ||
                            barActivity > 0.0;
        if (approach(barExpandT, barHot ? 1.f : 0.f, barHot ? 18.f : 10.f, dt)) active = true;

        // Device selection pill spring in content coordinates so scrolling never lags the active card.
        if (!summary && itemHeight > 0 && !hw->devices.empty()) {
            const int sel = std::clamp(selected, 0, int(hw->devices.size()) - 1);
            const double targetContentY = double(sel * itemHeight + itemHeight / 2);
            if (!pillY.initialized)
                pillY.snap(targetContentY);
            else
                pillY.setTarget(targetContentY);
            if (pillY.step(dt)) active = true;

            // Smooth hover states for device cards
            int hotIdx = -1;
            if (!dividerDragging && !barDragging && PtInRect(&list, mouse) &&
                !(width(bar) > 0 && mouse.x >= bar.left)) {
                const int idx = (mouse.y - list.top + scroll) / itemHeight;
                if (idx >= 0 && idx < int(hw->devices.size())) hotIdx = idx;
            }
            if (hotIdx >= 0) cardHover.try_emplace(hotIdx, 0.f);
            for (auto it = cardHover.begin(); it != cardHover.end();) {
                const float target = (it->first == hotIdx) ? 1.f : 0.f;
                if (approach(it->second, target, target > 0.5f ? 22.f : 13.f, dt, 0.006f)) active = true;
                if (target == 0.f && it->second <= 0.006f)
                    it = cardHover.erase(it);
                else
                    ++it;
            }
        }

        // Smooth memory composition bar
        for (const auto& d : hw->devices) {
            if (d.key == L"memory" && !d.charts.empty() && !d.charts.front().values.empty()) {
                const auto& u = d.charts.front();
                const double v = u.values.back();
                if (std::isfinite(v) && v >= 0 && u.ceiling > 0) {
                    const double targetRatio = std::clamp(v / u.ceiling, 0.0, 1.0);
                    if (memSmooth < 0.0)
                        memSmooth = targetRatio;
                    else if (approach(memSmooth, targetRatio, 10.0, dt, 0.001))
                        active = true;
                }
                break;
            }
        }
    }
    return active;
}

void PerformanceView::draw(HDC dc, RECT area, UINT dpi, bool dark, const Hardware& hw, POINT mouse, bool animate) {
    if (!dc || width(area) <= 0 || height(area) <= 0) return;
    Canvas c(dc, dpi, dark);
    if (!c.saved) return;
    c.blendT = animate ? easeOutCubic(sampleBlend) : 1.0;
    c.prevValues = &prevValues;
    c.prevSecondary = &prevSecondary;
    c.prevCeilings = &prevCeilings;

    c.fill(area, c.paper);
    applySavedDevice(hw);
    const int count = int(hw.devices.size());
    selected = std::clamp(selected, 0, std::max(count - 1, 0));
    if (summary) {
        if (count && !hw.devices[selected].charts.empty()) {
            const auto& d = hw.devices[selected];
            if (d.key == L"cpu")
                c.cpuChart(area, d, false, *this);
            else
                c.plot(area, d.charts.front(), d.color, false, Canvas::Overlay::dashed, chartCacheKey(d.key, 0), true);
        }
        return;
    }

    const int divider = dividerX(area, dpi);
    const auto old = list;
    list = {area.left, area.top + c.px(6), divider - 1, area.bottom - c.px(6)};
    const bool changed = height(old) != height(list) || itemHeight != c.px(74);
    itemHeight = c.px(74);
    gutter = c.px(8);
    if (changed || lastSelection != selected) select(selected, hw);
    if (!animate) {
        scroll = std::clamp(scroll, 0, limit(hw));
        scrollSpring.snap(double(scroll));
    } else {
        scroll = std::clamp(scroll, 0, limit(hw));
    }

    c.fill({divider - 1, area.top, divider, area.bottom}, c.rule);

    const int clip = SaveDC(dc);
    if (clip && itemHeight > 0) {
        IntersectClipRect(dc, list.left, list.top, list.right, list.bottom);
        const RECT bar = thumb(hw);
        for (int i = scroll / itemHeight; i < count; ++i) {
            const int y = list.top + i * itemHeight - scroll;
            if (y >= list.bottom) break;
            RECT row{list.left, y, list.right - width(bar), y + itemHeight};
            float ht = 0.f;
            if (animate) {
                if (auto it = cardHover.find(i); it != cardHover.end()) ht = it->second;
            } else {
                ht = PtInRect(&row, mouse) != FALSE ? 1.f : 0.f;
            }
            c.device(row, hw.devices[i], selected == i, ht, hw.devices[i].key);
        }

        // Elastic WinUI 3 vertical accent pill indicator for the active device card.
        if (count > 0) {
            const float targetContentY = float(selected * itemHeight + itemHeight / 2);
            const float contentY = (animate && pillY.initialized) ? float(pillY.value) : targetContentY;
            const float centerY = float(list.top) + contentY - float(scroll);
            const float stretch = animate ? std::min(float(c.px(12)), float(std::abs(pillY.velocity)) * 0.008f) : 0.f;
            const float pillH = float(c.px(22)) + stretch;
            const float pillW = float(std::max(3, c.px(3)));
            const float pillX = float(list.left + c.px(4));
            Surface surf(dc);
            if (surf.valid()) {
                surf.fillRoundRect(pillX, centerY - pillH * 0.5f, pillW, pillH, pillW * 0.5f, c.accent, 1.f);
            } else {
                c.fill({int(pillX), int(centerY - pillH * 0.5f), int(pillX + pillW), int(centerY + pillH * 0.5f)},
                       c.accent, c.px(2));
            }
        }

        // Fluent breathing scrollbar for device list.
        if (width(bar)) {
            const float exp = animate ? barExpandT : (PtInRect(&bar, mouse) ? 1.f : 0.f);
            const float barW = float(c.px(3)) + float(c.px(3)) * exp;
            const float barX = float(list.right - c.px(1)) - barW;
            const float alpha = 0.48f + 0.42f * exp;
            const COLORREF col = barDragging ? mix(c.paper, c.text, 68) : mix(c.paper, c.text, 48);
            Surface surf(dc);
            if (surf.valid())
                surf.fillRoundRect(barX, float(bar.top), barW, float(height(bar)), barW * 0.5f, col, alpha);
            else
                c.fill(inset(bar, c.px(exp > 0.5f ? 1 : 2), 0), col, c.px(2));
        }
        RestoreDC(dc, clip);
    }

    if (count) {
        const float dtReveal = animate ? float(easeOutQuint(detailProgress)) : 1.f;
        const int slideY = animate ? int(std::lround((1.f - dtReveal) * float(c.px(9)))) : 0;
        RECT detailRect{divider, area.top, area.right, area.bottom};
        c.detail(detailRect, hw.devices[selected], *this, animate ? memSmooth : -1.0, slideY);
        if (animate && dtReveal < 0.995f) {
            Surface surf(dc);
            if (surf.valid()) surf.fillRectAlpha(detailRect, c.paper, (1.f - dtReveal) * 0.45f);
        }
    }

    // Crisp interactive split-pane divider highlight on hover or drag.
    if (animate && (dividerDragging || dividerHoverT > 0.01f)) {
        Surface surf(dc);
        if (surf.valid()) {
            const float lineW = float(std::max(2, c.px(2)));
            const float lx = float(divider) - lineW * 0.5f - 0.5f;
            if (dividerDragging) {
                surf.fillRectAlpha({divider - c.px(3), area.top, divider + c.px(2), area.bottom}, c.accent, 0.11f);
                surf.fillRoundRect(lx, float(area.top + c.px(4)), lineW, float(height(area) - c.px(8)), lineW * 0.5f,
                                   c.accent, 0.95f);
            } else {
                const float gripH = float(c.px(44));
                const float midY = float(area.top + area.bottom) * 0.5f;
                surf.fillRoundRect(lx, midY - gripH * 0.5f, lineW, gripH, lineW * 0.5f, c.accent,
                                   dividerHoverT * 0.85f);
            }
        }
    }
}
} // namespace tmgr
