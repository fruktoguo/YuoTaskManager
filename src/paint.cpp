#include "window.h"
#include <dwmapi.h>
#include <uxtheme.h>

namespace tmgr {
using std::to_wstring;
namespace {
COLORREF mix(COLORREF a, COLORREF b, double ratio) {
    return mixColor(a, b, ratio);
}
Colors lerpColors(const Colors& a, const Colors& b, double t) {
    return {mix(a.bg, b.bg, t),           mix(a.panel, b.panel, t),     mix(a.fg, b.fg, t),
            mix(a.muted, b.muted, t),     mix(a.dim, b.dim, t),         mix(a.line, b.line, t),
            mix(a.hover, b.hover, t),     mix(a.selected, b.selected, t), mix(a.nav, b.nav, t),
            mix(a.blue, b.blue, t),       mix(a.accent, b.accent, t),   mix(a.edit, b.edit, t),
            mix(a.scroll, b.scroll, t),   mix(a.heat, b.heat, t),       mix(a.green, b.green, t)};
}
uint64_t hashHeatKey(const Str& rowKey, int field) {
    uint64_t h = 14695981039346656037ULL;
    for (wchar_t ch : rowKey) {
        h ^= uint64_t(ch);
        h *= 1099511628211ULL;
    }
    h ^= uint64_t(field) * 0x9e3779b97f4a7c15ULL;
    return h;
}
constexpr wchar_t navGlyph[] = {0xe7c4, 0xe9d9, 0xe81c, 0xec4a, 0xe716, 0xea37, 0xe9f5, 0xe8f1, 0xe713};
} // namespace

float Window::hoverOf(int cmd) const {
    if (!hwnd) return 0.f;
    auto it = anim.hoverMap.find(cmd);
    return it == anim.hoverMap.end() ? 0.f : it->second;
}

float Window::pressOf(int cmd) const {
    if (!hwnd) return 0.f;
    auto it = anim.pressMap.find(cmd);
    return it == anim.pressMap.end() ? 0.f : it->second;
}

void Window::style() {
    DWORD light = 1, bytes = sizeof(light);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                 L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &bytes);
    dark = options.theme == 2 || (!options.theme && !light);
    BOOL flag = dark;
    if (hwnd) DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &flag, sizeof(flag));
    Colors target{};
    if (dark)
        target = {RGB(32, 32, 32),   RGB(39, 39, 39), RGB(247, 247, 247), RGB(201, 201, 201), RGB(137, 137, 137),
                  RGB(62, 62, 62),   RGB(51, 51, 51), RGB(61, 61, 61),    RGB(49, 49, 49),    RGB(100, 196, 255),
                  RGB(96, 205, 255), RGB(47, 47, 47), RGB(157, 157, 157), RGB(20, 110, 163),  RGB(114, 200, 112)};
    else
        target = {RGB(243, 243, 243), RGB(255, 255, 255), RGB(27, 27, 27),    RGB(87, 87, 87),    RGB(153, 153, 153),
                  RGB(231, 231, 231), RGB(245, 245, 245), RGB(230, 240, 249), RGB(232, 232, 232), RGB(0, 95, 184),
                  RGB(0, 103, 192),   RGB(250, 250, 250), RGB(132, 132, 132), RGB(68, 160, 224),  RGB(16, 126, 47)};

    if (!hwnd || !anim.themeInitialized) {
        c = anim.fromColors = anim.targetColors = target;
        anim.themeProgress = 1.f;
        anim.themeInitialized = true;
    } else {
        anim.fromColors = c;
        anim.targetColors = target;
        anim.themeProgress = 0.f;
        kickAnimation();
    }
    if (!hwnd) return;
    if (searchBrush) DeleteObject(searchBrush);
    searchBrush = CreateSolidBrush(c.edit);
    SetWindowTheme(search, dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
    InvalidateRect(search, nullptr, TRUE);
    if (regPathEdit) {
        SetWindowTheme(regPathEdit, dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
        InvalidateRect(regPathEdit, nullptr, TRUE);
    }
    repaint();
}

void Window::fonts(bool create) {
    auto font = [&](HFONT& handle, int size, int weight = FW_NORMAL, bool icon = false) {
        if (handle) DeleteObject(handle);
        handle = create ? CreateFontW(-px(size), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                      OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH,
                                      icon ? L"Segoe Fluent Icons" : L"Microsoft YaHei UI")
                        : nullptr;
    };
    font(regular, 14);
    font(captionFont, 12);
    font(bold, 14, FW_SEMIBOLD);
    font(heading, 17, FW_SEMIBOLD);
    font(symbol, 16, FW_NORMAL, true);
    font(tinySymbol, 11, FW_NORMAL, true);
    font(large, 21, FW_SEMIBOLD);
    if (create && search) SendMessageW(search, WM_SETFONT, WPARAM(regular), TRUE);
    if (create && regPathEdit) SendMessageW(regPathEdit, WM_SETFONT, WPARAM(regular), TRUE);
}

void Window::fill(HDC dc, RECT r, COLORREF color, int radius) {
    if (r.right <= r.left || r.bottom <= r.top) return;
    if (radius > 0) {
        Surface surf(dc);
        if (surf.valid()) {
            surf.fillRoundRect(float(r.left), float(r.top), float(r.right - r.left), float(r.bottom - r.top),
                               float(px(radius)), color, 1.f);
            return;
        }
        SetDCBrushColor(dc, color);
        auto b = SelectObject(dc, GetStockObject(DC_BRUSH)), p = SelectObject(dc, GetStockObject(NULL_PEN));
        RoundRect(dc, r.left, r.top, r.right + 1, r.bottom + 1, px(radius * 2), px(radius * 2));
        SelectObject(dc, p);
        SelectObject(dc, b);
    } else {
        SetDCBrushColor(dc, color);
        FillRect(dc, &r, (HBRUSH)GetStockObject(DC_BRUSH));
    }
}

void Window::text(HDC dc, RECT r, const Str& str, HFONT font, COLORREF color, UINT align) {
    if (str.empty() || r.right <= r.left || r.bottom <= r.top) return;
    SelectObject(dc, font);
    SetTextColor(dc, color);
    SIZE size{};
    const auto len = int(str.size());
    if (len <= 64 && GetTextExtentPoint32W(dc, str.c_str(), len, &size) && size.cx <= r.right - r.left) {
        const int x = align == DT_RIGHT    ? r.right - size.cx
                      : align == DT_CENTER ? (r.left + r.right - size.cx) / 2
                                           : r.left;
        ExtTextOutW(dc, x, (r.top + r.bottom - size.cy) / 2, ETO_CLIPPED, &r, str.c_str(), len, nullptr);
    } else
        DrawTextW(dc, str.c_str(), len, &r, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX | align);
}

void Window::glyph(HDC dc, RECT r, wchar_t code, COLORREF color, bool tiny) {
    text(dc, r, Str(1, code), tiny ? tinySymbol : symbol, color, DT_CENTER);
}

HBITMAP canvasBitmap(HDC target, int width, int height) {
    BITMAPINFO format{};
    format.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    format.bmiHeader.biWidth = width;
    format.bmiHeader.biHeight = -height;
    format.bmiHeader.biPlanes = 1;
    format.bmiHeader.biBitCount = 32;
    format.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    return CreateDIBSection(target, &format, DIB_RGB_COLORS, &bits, nullptr, 0);
}

void Window::releaseBuffer() {
    if (!buffer) return;
    SelectObject(buffer, oldBitmap);
    DeleteObject(pixels);
    DeleteDC(buffer);
    buffer = nullptr;
}

void Window::layout() {
    RECT r{};
    GetClientRect(hwnd, &r);
    width = r.right;
    height = r.bottom;
    collapsed = options.narrow || width < px(995);
    const double targetSideDip = collapsed ? 50.0 : 218.0;
    if (!hwnd || !anim.sideDip.initialized) {
        anim.sideDip.snap(targetSideDip);
        anim.navTextAlpha = collapsed ? 0.f : 1.f;
    } else if (std::abs(anim.sideDip.target - targetSideDip) > 0.1) {
        anim.sideDip.setTarget(targetSideDip);
        kickAnimation();
    }
    side = int(std::lround(anim.sideDip.value * double(dpi) / 96.0));
    titleH = px(48);
    toolbarH = px(48);
    const int sw = std::max(0, std::min(px(410), width - px(370)));
    searchBox = {(width - sw) / 2, px(7), (width + sw) / 2, px(40)};
    const bool show = (grid() || page() == Registry) && sw > px(160);
    if (show) {
        RECT desired{searchBox.left + px(34), searchBox.top + px(6), searchBox.left + px(34) + sw - px(67),
                     searchBox.top + px(6) + px(22)};
        if (!EqualRect(&desired, &lastSearchMove)) {
            MoveWindow(search, desired.left, desired.top, desired.right - desired.left, desired.bottom - desired.top,
                       TRUE);
            lastSearchMove = desired;
        }
    }
    ShowWindow(search, show ? SW_SHOWNA : SW_HIDE);
    if (regPathEdit) {
        const bool showReg = page() == Registry && width - side > px(260);
        if (showReg) {
            RECT rEdit = reg.pathEditRect(perfBounds(), dpi);
            if (!EqualRect(&rEdit, &lastRegPathMove)) {
                MoveWindow(regPathEdit, rEdit.left, rEdit.top, rEdit.right - rEdit.left, rEdit.bottom - rEdit.top, TRUE);
                lastRegPathMove = rEdit;
            }
            syncRegPathBox();
        }
        ShowWindow(regPathEdit, showReg ? SW_SHOWNA : SW_HIDE);
    }
    geometry();
    repaint();
}

void Window::geometry() {
    if (hwnd && anim.sideDip.initialized) side = int(std::lround(anim.sideDip.value * double(dpi) / 96.0));
    right = width - px(11);
    headerTop = titleH + toolbarH + (page() == History ? px(36) : 0);
    rowH = px(page() == Processes || page() == Users ? 26 : 25);
    rowTop = headerTop + px(hasResources(page()) ? 50 : 34);
    auto& l = table.layout();

    if (colDrag.active) {
        // Lock horizontal scroll and column pixel widths 1:1 to mouse drag without spare redistribution.
        l.x = colDrag.frozenScrollX;
        int total = 0;
        for (int w : colDrag.curWidths) total += w;
        xMax = std::max(0, total - (right - side));
        bottom = height - ((xMax > 0 || l.x > 0) ? px(12) : 0);
        scrollMax = std::max(0, int(table.rows.size()) * rowH - (bottom - rowTop));
        l.scroll = std::clamp(l.scroll, 0, scrollMax);
        bands.clear();
        int x = side - l.x;
        for (size_t j = 0; j < colDrag.visCols.size(); ++j) {
            const int w = colDrag.curWidths[j];
            bands.push_back({colDrag.visCols[j], x, w});
            x += w;
        }
        return;
    }

    int total = 0;
    for (auto& col : l.columns)
        if (col.visible) total += px(col.width);
    xMax = std::max(0, total - (right - side));
    l.x = std::clamp(l.x, 0, xMax);
    bottom = height - (xMax ? px(12) : 0);
    scrollMax = std::max(0, int(table.rows.size()) * rowH - (bottom - rowTop));
    l.scroll = std::clamp(l.scroll, 0, scrollMax);
    bands.clear();
    int x = side - l.x;
    const int spare = std::max(0, right - side - total);
    int consumed = 0;
    for (int i = 0; i < int(l.columns.size()); ++i) {
        const auto& col = l.columns[i];
        if (!col.visible) continue;
        int extra = 0;
        if (spare > 0 && total > 0) {
            if (col.id == Name) extra = spare / 2;
            int prefix = x - side + l.x - consumed;
            extra += MulDiv(spare - spare / 2, prefix + px(col.width), total) -
                     MulDiv(spare - spare / 2, prefix, total);
            consumed += extra;
        }
        int w = px(col.width) + extra;
        bands.push_back({i, x, w});
        x += w;
    }
}

void Window::paint() {
    PAINTSTRUCT ps{};
    auto target = BeginPaint(hwnd, &ps);
    if (!width || !height || IsIconic(hwnd)) {
        EndPaint(hwnd, &ps);
        return;
    }
    if (!buffer || bitmapSize.cx != width || bitmapSize.cy != height) {
        releaseBuffer();
        buffer = CreateCompatibleDC(target);
        pixels = canvasBitmap(target, width, height);
        oldBitmap = (HBITMAP)SelectObject(buffer, pixels);
        bitmapSize = {width, height};
    }
    auto dc = pixels ? buffer : target;
    auto save = SaveDC(dc);
    SetBkMode(dc, TRANSPARENT);
    const auto& dirty = ps.rcPaint;
    IntersectClipRect(dc, dirty.left, dirty.top, dirty.right, dirty.bottom);
    drawPage(dc);
    RestoreDC(dc, save);
    auto& r = ps.rcPaint;
    if (dc != target)
        BitBlt(target, r.left, r.top, r.right - r.left, r.bottom - r.top, dc, r.left, r.top, SRCCOPY);
    EndPaint(hwnd, &ps);
}

void Window::drawPage(HDC dc) {
    hits.clear();
    geometry();
    chrome(dc);
    toolbar(dc);

    const float enterT = (hwnd && anim.pageAnimating) ? float(easeOutQuint(anim.pageProgress)) : 1.f;
    const int contentTop = titleH + toolbarH;

    if (grid())
        list(dc);
    else if (page() == Settings)
        settings(dc);
    else if (page() == Registry) {
        RECT bounds = perfBounds();
        RegistryView::ColorsPalette pal{c.bg,   c.panel,  c.fg,   c.muted, c.dim,    c.line,  c.hover,
                                        c.selected, c.nav, c.blue, c.accent, c.edit, c.scroll, c.green, dark};
        reg.draw(dc, bounds, dpi, pal, regular, bold, captionFont, symbol, tinySymbol, mouse, hwnd != nullptr);
    } else if (table.frame.hardware) {
        RECT bounds = perfBounds();
        perf.draw(dc, bounds, dpi, dark, *table.frame.hardware, mouse, hwnd != nullptr);
    }

    // Subtle Fluent page cross-fade veil on page transitions (settles cleanly in ~180ms).
    if (enterT < 0.995f) {
        Surface surf(dc);
        if (surf.valid()) {
            const float veilAlpha = (1.f - enterT) * 0.45f;
            surf.fillRectAlpha({side + 1, contentTop, width, height}, c.panel, veilAlpha);
        }
    }
}

void Window::chrome(HDC dc) {
    Surface surf(dc);
    fill(dc, {0, 0, width, height}, c.bg);

    // Smooth anti-aliased main rounded container card (Fluent mica-style surface separation).
    const float panelRadius = float(px(9));
    if (surf.valid()) {
        surf.fillRoundRect(float(side), float(titleH), float(width - side + px(12)), float(height - titleH + px(12)),
                           panelRadius, c.panel, 1.f);
        surf.strokeRoundRect(float(side), float(titleH), float(width - side + px(12)), float(height - titleH + px(12)),
                             panelRadius, 1.f, c.line, 1.f);
    } else {
        fill(dc, {side, titleH, width + px(10), height + px(10)}, c.line, 9);
        fill(dc, {side + 1, titleH + 1, width + px(10), height + px(10)}, c.panel, 8);
    }

    DrawIconEx(dc, px(15), px(14), appIcon, px(18), px(18), 0, nullptr, DI_NORMAL);
    text(dc, {px(46), 0, px(188), titleH}, L"YuoTaskManager", bold, c.fg);
    if (elevated && (!IsWindowVisible(search) || searchBox.left > px(238))) {
        RECT badge{px(176), px(15), px(228), px(33)};
        if (surf.valid())
            surf.fillRoundRect(float(badge.left), float(badge.top), float(badge.right - badge.left),
                               float(badge.bottom - badge.top), float(px(9)), c.accent, dark ? 0.22f : 0.14f);
        text(dc, badge, L"管理员", captionFont, c.accent, DT_CENTER);
    }

    if ((grid() || page() == Registry) && IsWindowVisible(search)) {
        RECT r = searchBox;
        const bool focus = GetFocus() == search;
        const float focusT = hwnd ? float(easeOutCubic(anim.searchFocus)) : (focus ? 1.f : 0.f);
        const float hoverT = hoverOf(SearchBox);
        if (surf.valid()) {
            const COLORREF boxFill = mix(c.edit, c.panel, focusT * 0.5f + hoverT * 0.25f);
            const COLORREF borderCol = mix(mix(c.line, c.fg, 0.08), c.fg, hoverT * 0.07);
            surf.fillRoundRect(float(r.left), float(r.top), float(r.right - r.left), float(r.bottom - r.top),
                               float(px(5)), boxFill, 1.f);
            surf.strokeRoundRect(float(r.left), float(r.top), float(r.right - r.left), float(r.bottom - r.top),
                                 float(px(5)), 1.f, borderCol, 1.f);
            // Subtle resting bottom underline
            surf.fillRoundRect(float(r.left + px(2)), float(r.bottom - 1), float(r.right - r.left - px(4)), 1.f, 0.5f,
                               c.dim, 0.7f * (1.f - focusT));
            // WinUI 3 center-out expanding accent focus line
            if (focusT > 0.01f) {
                const float fullW = float(r.right - r.left - px(4));
                const float curW = fullW * focusT;
                const float midX = float(r.left + r.right) * 0.5f;
                const float barH = float(std::max(2, px(2)));
                surf.fillRoundRect(midX - curW * 0.5f, float(r.bottom) - barH, curW, barH, barH * 0.5f, c.accent,
                                   focusT);
            }
        } else {
            fill(dc, r, mix(c.line, c.fg, .07), 5);
            fill(dc, {r.left, r.top + px(5), r.right, r.bottom}, focus ? c.accent : c.dim, 5);
            fill(dc, {r.left + 1, r.top + 1, r.right - 1, r.bottom - (focus ? px(2) : 1)}, c.edit, 4);
        }
        glyph(dc, {r.left + px(6), r.top, r.left + px(29), r.bottom}, 0xe721,
              mix(c.muted, c.accent, focusT * 0.75));
        hit(r, SearchBox);
        if (!table.filter.empty()) {
            RECT b{r.right - px(29), r.top + px(3), r.right - px(3), r.bottom - px(3)};
            const float ht = std::max(hoverOf(ClearSearch), over(b) && !hwnd ? 1.f : 0.f);
            const float pt = pressOf(ClearSearch);
            if (ht > 0.01f || pt > 0.01f) {
                if (surf.valid())
                    surf.fillRoundRect(float(b.left), float(b.top), float(b.right - b.left), float(b.bottom - b.top),
                                       float(px(4)), mix(c.nav, c.fg, pt * 0.06), std::max(ht, pt));
                else
                    fill(dc, b, c.nav, 4);
            }
            glyph(dc, b, 0xe8bb, c.fg, true);
            hit(b, ClearSearch);
        }
    }

    // Window caption buttons with smooth hover & press color transitions.
    for (int i = 0; i < 3; i++) {
        const int cmd = Minimize + i;
        RECT r{width - px(46 * (3 - i)), 0, width - px(46 * (2 - i)), px(33)};
        const float ht = hwnd ? hoverOf(cmd) : (over(r) ? 1.f : 0.f);
        const float pt = pressOf(cmd);
        const float strength = std::max(ht, pt);
        if (strength > 0.01f) {
            const COLORREF targetBg =
                i == 2 ? mix(RGB(196, 43, 28), RGB(174, 34, 21), pt) : mix(c.nav, c.fg, pt * 0.05);
            if (surf.valid())
                surf.fillRectAlpha(r, targetBg, strength);
            else
                fill(dc, r, targetBg);
        }
        const COLORREF iconCol = i == 2 ? mix(c.fg, RGB(255, 255, 255), strength) : c.fg;
        glyph(dc, r,
              i == 2   ? 0xe8bb
              : i == 1 ? (IsZoomed(hwnd) ? 0xe923 : 0xe922)
                       : 0xe921,
              iconCol, true);
        hit(r, cmd);
    }

    // Hamburger navigation menu toggle with smooth feedback.
    RECT menu{px(5), titleH + px(3), px(44), titleH + px(39)};
    {
        const float ht = hwnd ? hoverOf(Menu) : (over(menu) ? 1.f : 0.f);
        const float pt = pressOf(Menu);
        const float s = std::max(ht, pt);
        if (s > 0.01f) {
            const COLORREF col = mix(c.nav, c.fg, pt * 0.06);
            if (surf.valid())
                surf.fillRoundRect(float(menu.left), float(menu.top), float(menu.right - menu.left),
                                   float(menu.bottom - menu.top), float(px(5)), col, s);
            else
                fill(dc, menu, col, 5);
        }
    }
    glyph(dc, menu, 0xe700, c.fg);
    hit(menu, Menu);

    // Navigation items + animated text reveal during sidebar spring expansion/collapse.
    const float textAlpha = hwnd ? anim.navTextAlpha : (collapsed ? 0.f : 1.f);
    for (int i = 0; i < PageCount; ++i) {
        const int cmd = Navigate + i;
        int y = i == Settings ? height - px(45) : titleH + px(43 + 37 * i);
        RECT r{px(4), y, side - px(5), y + px(34)};
        const bool active = page() == i;
        const float ht = hwnd ? hoverOf(cmd) : (over(r) ? 1.f : 0.f);
        const float pt = pressOf(cmd);
        COLORREF itemBg = c.bg;
        if (active) {
            itemBg = mix(c.nav, c.fg, ht * 0.025 + pt * 0.05);
            if (surf.valid())
                surf.fillRoundRect(float(r.left), float(r.top), float(r.right - r.left), float(r.bottom - r.top),
                                   float(px(5)), itemBg, 1.f);
            else
                fill(dc, r, itemBg, 5);
        } else if (ht > 0.01f || pt > 0.01f) {
            const COLORREF hoverCol = mix(c.bg, c.fg, dark ? 0.055 : 0.045);
            itemBg = mix(c.bg, hoverCol, std::max(ht, pt));
            if (surf.valid())
                surf.fillRoundRect(float(r.left), float(r.top), float(r.right - r.left), float(r.bottom - r.top),
                                   float(px(5)), mix(hoverCol, c.fg, pt * 0.03), std::max(ht, pt));
            else
                fill(dc, r, itemBg, 5);
        }
        const COLORREF glyphCol = active ? mix(c.fg, c.accent, 0.22) : mix(c.muted, c.fg, 0.65 + ht * 0.35);
        glyph(dc, {px(5), y, px(44), r.bottom}, navGlyph[i], glyphCol);
        if (textAlpha > 0.03f && r.right - px(6) > px(52)) {
            const COLORREF labelCol = mix(itemBg, active ? c.fg : mix(c.muted, c.fg, 0.8 + ht * 0.2), textAlpha);
            text(dc, {px(47), y, r.right - px(6), r.bottom}, titles[i], active ? bold : regular, labelCol);
        }
        hit(r, cmd);
    }

    // Spring-driven WinUI 3 navigation pill indicator (stretches subtly with velocity).
    {
        surf.refreshClip();
        const int cur = page();
        const int targetTop = (cur == Settings ? height - px(45) : titleH + px(43 + 37 * cur)) + px(9);
        const float targetCenterY = float(targetTop + px(8));
        const float baseH = float(px(16));
        float pillCenterY = targetCenterY;
        float pillH = baseH;
        float pillAlpha = 1.f;
        if (hwnd && anim.navPillReady) {
            pillCenterY = float(anim.navPillY.value);
            const float stretch = std::min(float(px(10)), float(std::abs(anim.navPillY.velocity)) * 0.008f);
            pillH = float(anim.navPillH.value) + stretch;
            pillAlpha = anim.navPillAlpha;
        }
        const float pillW = float(std::max(3, px(3)));
        const float pillX = float(px(4));
        const float pillY = pillCenterY - pillH * 0.5f;
        if (surf.valid()) {
            surf.fillRoundRect(pillX, pillY, pillW, pillH, pillW * 0.5f, c.accent, pillAlpha);
        } else {
            fill(dc, {int(pillX), int(pillY), int(pillX + pillW), int(pillY + pillH)}, c.accent, 2);
        }
    }
}

void Window::toolbar(HDC dc) {
    Surface surf(dc);
    int y = titleH, b = y + toolbarH;
    fill(dc, {side + 1, b - 1, width, b}, c.line);
    int x = width - px(8);
    auto button = [&](int id, wchar_t icon, const Str& title, bool enabled = true, int n = 0) {
        int w = n ? px(n) : title.empty() ? px(36) : px(int(title.size()) * 14 + 47);
        RECT rect{x - w, y + px(7), x, b - px(7)};
        const float ht = enabled ? (hwnd ? hoverOf(id) : (over(rect) ? 1.f : 0.f)) : 0.f;
        const float pt = enabled ? pressOf(id) : 0.f;
        const float s = std::max(ht, pt);
        if (s > 0.01f) {
            const COLORREF bgCol = mix(c.hover, c.fg, pt * 0.055);
            if (surf.valid()) {
                surf.fillRoundRect(float(rect.left), float(rect.top), float(rect.right - rect.left),
                                   float(rect.bottom - rect.top), float(px(5)), bgCol, s);
                surf.strokeRoundRect(float(rect.left), float(rect.top), float(rect.right - rect.left),
                                     float(rect.bottom - rect.top), float(px(5)), 1.f, c.line, s * 0.55f);
            } else {
                fill(dc, rect, bgCol, 5);
            }
        }
        const int pressShift = pt > 0.35f ? 1 : 0;
        const auto color = enabled ? c.fg : c.dim;
        RECT glyphRect{rect.left + px(6), rect.top + pressShift, rect.left + px(30), rect.bottom + pressShift};
        RECT centerRect{rect.left, rect.top + pressShift, rect.right, rect.bottom + pressShift};
        glyph(dc, title.empty() ? centerRect : glyphRect, icon, color);
        text(dc, {rect.left + px(35), rect.top + pressShift, rect.right - px(3), rect.bottom + pressShift}, title,
             regular, color);
        hit(rect, id, enabled);
        x -= w + px(3);
    };
    auto separator = [&] {
        fill(dc, {x - px(4), y + px(15), x - px(4) + 1, b - px(15)}, c.line);
        x -= px(9);
    };
    Row* row = table.selected();
    auto p = row ? row->process : nullptr;
    bool can = p && !p->critical && p->pid != GetCurrentProcessId() && !busy;
    if (page() != Settings) {
        button(More, 0xe712, L"");
        if (page() == Processes || page() == Details) {
            if (page() == Processes) button(Eco, 0xf1e8, L"效率模式", can && row && !row->count);
            DWORD shell = 0;
            GetWindowThreadProcessId(GetShellWindow(), &shell);
            if (p && p->pid == shell && page() == Processes)
                button(RestartShell, 0xe72c, L"重新启动", can);
            else
                button(EndTask, 0xe8bb, L"结束任务", can);
            separator();
        } else if (page() == Startups) {
            auto a = row ? row->startup : nullptr;
            button(Enable, a && a->enabled ? 0xe711 : 0xe73e, a && a->enabled ? L"禁用" : L"启用",
                   a && a->canChange && !busy);
            separator();
        } else if (page() == Users) {
            DWORD own = 0;
            ProcessIdToSessionId(GetCurrentProcessId(), &own);
            if (p)
                button(EndTask, 0xe8bb, L"结束任务", can);
            else
                button(Disconnect, 0xe8cd, L"断开连接", row && row->session && row->session->id != own && !busy);
            separator();
        } else if (page() == Services) {
            auto s = row ? row->service : nullptr;
            bool stop = s && ((s->controls & SERVICE_ACCEPT_STOP) != 0) && !busy;
            if (width - side > px(775)) {
                button(OpenServices, 0xe8a7, L"打开服务");
                separator();
            }
            button(Restart, 0xe72c, L"重新启动", stop);
            button(Stop, 0xe71a, L"停止", stop);
            button(Start, 0xe768, L"启动", s && s->state == SERVICE_STOPPED && !busy);
            separator();
        } else if (page() == Registry) {
            if (width - side > px(740)) {
                button(RegOpenRegedit, 0xe8a7, L"系统编辑器");
                separator();
            }
            button(RegExport, 0xe74e, L"导出", reg.currentNode() != nullptr);
            button(RegNewSz, 0xe70f, L"新建值", reg.currentNode() != nullptr);
            button(RegNewKey, 0xe8f4, L"新建子项", reg.currentNode() != nullptr);
            separator();
        }
        if (page() != Registry) button(RunNew, 0xe710, L"运行新任务");
    }
    Str title = titles[page()];
    if (options.rate == 3 && page() != Settings) title += L"   已暂停";
    const int slideY = (hwnd && anim.pageAnimating)
                           ? int(std::lround((1.0 - easeOutQuint(anim.pageProgress)) * px(5)))
                           : 0;
    text(dc, {side + px(17), y + slideY, x - px(4), b + slideY}, title, bold, c.fg);
    if (page() == History) {
        int w = px(125);
        text(dc, {side + px(17), b, width - w, headerTop}, L"自 " + table.frame.since + L" 以来的资源使用情况",
             regular, c.muted);
        RECT r{width - w, b, width - px(9), headerTop};
        const float ht = hoverOf(ClearUsage);
        if (ht > 0.01f && surf.valid())
            surf.fillRoundRect(float(r.left + px(4)), float(r.top + px(4)), float(r.right - r.left - px(8)),
                               float(r.bottom - r.top - px(8)), float(px(4)), c.hover, ht);
        text(dc, r, L"删除使用历史记录", regular, mix(c.blue, c.accent, ht * 0.4), DT_CENTER);
        hit(r, ClearUsage);
    }
}

void Window::list(HDC dc) {
    if (rowH <= 0) return;
    const auto& l = table.layout();
    auto& data = table.rows;
    auto snap = table.frame.snapshot;
    const bool heat = hasResources(page());
    int save = SaveDC(dc);
    IntersectClipRect(dc, side + 1, headerTop, right, bottom);
    Surface surf(dc);

    int first = l.scroll / rowH, last = std::min(int(data.size()), (bottom - rowTop + l.scroll + rowH - 1) / rowH);
    RECT dirty{};
    GetClipBox(dc, &dirty);
    first = std::max(first, int(dirty.top - rowTop + l.scroll) / rowH);
    last = std::min(last, int(dirty.bottom - rowTop + l.scroll + rowH - 1) / rowH);
    first = std::clamp(first, 0, int(data.size()));
    last = std::clamp(last, first, int(data.size()));
    const int selection = table.index();
    hoverRow = rowAt(mouse);

    auto rowHoverAlpha = [&](int idx) -> float {
        if (!hwnd) return idx == hoverRow ? 1.f : 0.f;
        for (const auto& rf : anim.rowFades)
            if (rf.row == idx) return rf.alpha;
        return idx == hoverRow ? 1.f : 0.f;
    };

    // Keep track of which column divider is actively hovered or dragged so we can draw a crisp highlight line on top.
    int activeDividerX = -1;
    float activeDividerStrength = 0.f;
    bool activeDividerDragging = false;

    for (auto& band : bands) {
        int x = band.x, end = x + band.width;
        if (end < side || x >= right) continue;
        auto& col = l.columns[band.index];
        auto f = col.id;
        bool hot = heat && resource(f), numeric = resource(f) || f == Pid || f == GpuBytes || f == Commit ||
                                                  f == Peak || f == Working || f == Threads || f == Handles ||
                                                  f == Read || f == Written || f == NetTotal || f == CpuTime;
        RECT head{x, headerTop, end, rowTop - 1};
        const int headCmd = Header + band.index;
        const int resizeCmd = ResizeCol + band.index;
        const bool isDraggingThis = colDrag.active && colDrag.colIndex == band.index;
        const float divHover = hwnd ? hoverOf(resizeCmd) : 0.f;
        const float headHover = hwnd ? hoverOf(headCmd) : (over(head) ? 1.f : 0.f);
        const float headPress = pressOf(headCmd);
        const float headTint = isDraggingThis ? 0.85f : std::max({headHover, headPress, divHover * 0.45f});
        if (headTint > 0.01f) {
            const COLORREF hc = mix(c.hover, c.accent, isDraggingThis ? 0.08 : headPress * 0.06);
            if (surf.valid())
                surf.fillRectAlpha(head, hc, headTint);
            else
                fill(dc, head, hc);
        }
        if (hot && snap) {
            double v[] = {snap->cpu, snap->memory, snap->disk, snap->net, snap->gpu};
            double n = v[f - CPU];
            text(dc, {x + px(5), headerTop + px(2), end - px(7), headerTop + px(29)},
                 n < 0 ? L"—" : amount(n, 0) + L"%", heading, c.fg, DT_RIGHT);
        }
        text(dc,
             {x + px(f == Name ? 16 : 7), heat ? rowTop - px(24) : headerTop + px(4), end - px(7), rowTop - px(2)},
             col.label, regular, c.muted, hot ? DT_RIGHT : DT_LEFT);
        if (l.sort == f) {
            int mid = hot ? x + px(12) : x + band.width / 2;
            glyph(dc, {mid - px(9), headerTop, mid + px(9), headerTop + px(13)}, l.descending ? 0xe70d : 0xe70e,
                  c.blue, true);
        }
        fill(dc, {end - 1, headerTop, end, bottom}, c.line);

        if (isDraggingThis || divHover > 0.02f) {
            activeDividerX = end;
            activeDividerStrength = isDraggingThis ? 1.f : divHover;
            activeDividerDragging = isDraggingThis;
        }

        const int handleHalf = px(5);
        const int headRight = std::min(end - handleHalf, right);
        if (headRight > std::max(x, side + 1))
            hit({std::max(x, side + 1), headerTop, headRight, rowTop}, headCmd);
        // Only expose a resize handle when the column's right edge is actually inside the viewport.
        if (end > side + px(2) && end <= right + handleHalf)
            hit({std::max(side + 1, end - handleHalf), headerTop, std::min(end + handleHalf, right), rowTop},
                resizeCmd);

        int clipped = SaveDC(dc);
        IntersectClipRect(dc, side + 1, rowTop, right, bottom);
        for (int i = first; i < last; i++) {
            const Row& r = data[i];
            int y = rowTop + i * rowH - l.scroll;
            RECT cell{x, y, end - 1, y + rowH};
            if (r.kind == Section) {
                if (f == Name) text(dc, {x + px(16), y + px(1), end - px(5), y + rowH}, r.cell(f), heading, c.fg);
                continue;
            }
            const bool selected = i == selection;
            const float ha = selected ? 0.f : rowHoverAlpha(i);
            COLORREF bg = selected ? c.selected : (ha > 0.01f ? mix(c.panel, c.hover, ha) : c.panel);
            if (hot) {
                double v = r.value(f);
                if (f == Memory) v = snap && snap->totalMemory ? 100 * v / snap->totalMemory : 0;
                if (f == Disk) v = v * 100. / (100. * 1048576);
                if (f == Network) v = v / 125000.;
                if (v >= 0) {
                    float targetRatio = float((dark ? .14 : .105) + .57 * std::sqrt(std::min(1., v / 50.)));
                    float drawRatio = targetRatio;
                    if (hwnd) {
                        const uint64_t hk = hashHeatKey(r.key, int(f));
                        auto [it, inserted] = anim.heatCache.emplace(hk, targetRatio);
                        if (!inserted) drawRatio = it->second;
                    }
                    bg = mix(bg, c.heat, drawRatio);
                }
            }
            const bool netBlocked = (f == Network || f == NetTotal) && r.kind != Section && isBlockedPath(r.path());
            if (netBlocked) {
                const COLORREF warnCol = dark ? RGB(150, 46, 46) : RGB(220, 62, 62);
                bg = mix(bg, warnCol, dark ? 0.34 : 0.14);
            }
            if (bg != c.panel) fill(dc, cell, bg);
            auto color = c.fg;
            if (f == Name) {
                if (selected && !hwnd) {
                    fill(dc, {x, y + px(4), x + px(3), y + rowH - px(4)}, c.accent, 2);
                }
                int start = x + px(9);
                if (heat) {
                    if (r.count)
                        glyph(dc, {start, y, start + px(17), y + rowH}, r.expanded ? 0xe70d : 0xe76c, c.fg, true);
                    start += px(20 + r.indent * 19);
                }
                if (page() != Services) {
                    const int iconSize = px(16);
                    if (auto icon = r.icon())
                        DrawIconEx(dc, start, y + (rowH - iconSize) / 2, icon, iconSize, iconSize, 0, nullptr,
                                   DI_NORMAL);
                    else
                        glyph(dc, {start, y, start + iconSize, y + rowH}, r.session ? 0xe77b : 0xe8b8,
                              r.session ? c.muted : c.blue);
                    start += px(23);
                }
                cell.left = start;
            } else
                cell.left += px(7);
            cell.right -= px(7);
            if (netBlocked) {
                const COLORREF redText = dark ? RGB(255, 138, 128) : RGB(196, 38, 28);
                text(dc, cell, L"已禁网", bold, redText, DT_RIGHT);
                continue;
            }
            if (f == Status && heat && r.status == L"效率模式") {
                glyph(dc, cell, 0xf1e8, c.green);
                continue;
            }
            if (f == Status && heat && r.status == L"已挂起") {
                glyph(dc, cell, 0xe769, RGB(201, 138, 32));
                continue;
            }
            if (f == Status && r.process && r.process->hung) color = dark ? RGB(255, 157, 145) : RGB(187, 41, 29);
            text(dc, cell, r.cell(f), regular, color, numeric ? DT_RIGHT : DT_LEFT);
        }
        RestoreDC(dc, clipped);
    }

    // Smooth anti-aliased row selection pill indicator on the left edge of the Name band.
    if (hwnd && selection >= 0 && !bands.empty()) {
        int clipped = SaveDC(dc);
        IntersectClipRect(dc, side + 1, rowTop, right, bottom);
        surf.refreshClip();
        const int pillX = std::max(side + 1, bands.front().x);
        const float targetContentY = float(selection * rowH + px(4));
        const float drawY = float(rowTop) + (anim.rowSelReady ? float(anim.rowSelY.value) : targetContentY) - float(l.scroll);
        const float stretch = anim.rowSelReady
                                  ? std::min(float(px(8)), float(std::abs(anim.rowSelY.velocity)) * 0.006f)
                                  : 0.f;
        const float baseH = float(std::max(px(10), rowH - px(8)));
        const float pillH = baseH + stretch;
        const float pillW = float(std::max(3, px(3)));
        const float drawTop = drawY - stretch * 0.5f;
        if (drawTop + pillH > rowTop && drawTop < bottom && anim.rowSelAlpha > 0.01f) {
            surf.fillRoundRect(float(pillX), drawTop, pillW, pillH, pillW * 0.5f, c.accent, anim.rowSelAlpha);
        }
        RestoreDC(dc, clipped);
        surf.refreshClip();
    }

    // Crisp visual guide when hovering or dragging a column divider.
    if (activeDividerX > side && activeDividerX <= right + 2 && activeDividerStrength > 0.01f && surf.valid()) {
        const float guideW = activeDividerDragging ? float(std::max(2, px(2))) : float(std::max(2, px(2)));
        const float gx = float(activeDividerX) - guideW * 0.5f - 0.5f;
        if (activeDividerDragging) {
            // Subtle soft halo + vivid full-height guide line locked 1:1 to cursor.
            surf.fillRectAlpha({activeDividerX - px(3), headerTop, activeDividerX + px(2), bottom}, c.accent, 0.11f);
            surf.fillRoundRect(gx, float(headerTop + px(2)), guideW, float(bottom - headerTop - px(4)), guideW * 0.5f,
                               c.accent, 0.95f);
        } else {
            // Gentle Fluent highlight inside the header band on divider hover.
            surf.fillRoundRect(gx, float(headerTop + px(6)), guideW, float(rowTop - headerTop - px(12)), guideW * 0.5f,
                               c.accent, activeDividerStrength * 0.78f);
        }
    }

    fill(dc, {side + 1, rowTop - 1, right, rowTop}, c.line);
    if (data.empty()) text(dc, {side, rowTop, width, bottom}, table.empty, regular, c.muted, DT_CENTER);
    RestoreDC(dc, save);

    // Fluent breathing scrollbars (slim when idle, smoothly expand & brighten on hover/scroll/drag).
    surf.refreshClip();
    if (scrollMax) {
        int track = bottom - rowTop - px(8),
            h = std::max(px(34), MulDiv(track, bottom - rowTop, bottom - rowTop + scrollMax));
        int top = rowTop + px(4) + MulDiv(l.scroll, track - h, scrollMax);
        const float exp = hwnd ? anim.vBarExpand : (mouse.x >= right ? 1.f : 0.f);
        const float barW = float(px(3)) + float(px(3)) * exp;
        const float barX = float(width - px(2)) - barW;
        const float alpha = 0.50f + 0.42f * exp;
        const COLORREF col = drag == VertBar ? mix(c.scroll, c.fg, 0.35) : c.scroll;
        if (surf.valid())
            surf.fillRoundRect(barX, float(top), barW, float(h), barW * 0.5f, col, alpha);
        else
            fill(dc, {int(barX), top, int(barX + barW), top + h}, col, 3);
        hit({right - px(2), top, width, top + h}, VertBar);
    }
    if (xMax) {
        int track = right - side - px(8), w = std::max(px(38), MulDiv(track, right - side, right - side + xMax));
        int start = side + px(4) + MulDiv(std::clamp(l.x, 0, xMax), track - w, xMax);
        const float exp = hwnd ? anim.hBarExpand : (mouse.y >= bottom ? 1.f : 0.f);
        const float barH = float(px(3)) + float(px(3)) * exp;
        const float barY = float(height - px(2)) - barH;
        const float alpha = 0.50f + 0.42f * exp;
        const COLORREF col = drag == HorizBar ? mix(c.scroll, c.fg, 0.35) : c.scroll;
        if (surf.valid())
            surf.fillRoundRect(float(start), barY, float(w), barH, barH * 0.5f, col, alpha);
        else
            fill(dc, {start, int(barY), start + w, int(barY + barH)}, col, 3);
        hit({start, bottom - px(2), start + w, height}, HorizBar);
    }
}

void Window::settings(HDC dc) {
    auto saved = SaveDC(dc);
    int top = titleH + toolbarH;
    IntersectClipRect(dc, side + 1, top, width, height);
    Surface surf(dc);

    int x = side + px(30), end = width - px(35);
    const int contentW = std::max(px(260), end - x);
    settingsMax = std::max(0, settingsContentH - (height - top));
    settingsScroll = std::clamp(settingsScroll, 0, settingsMax);
    const int slideY = (hwnd && anim.pageAnimating)
                           ? int(std::lround((1.0 - easeOutQuint(anim.pageProgress)) * px(8)))
                           : 0;
    const int baseY = top + px(14) - settingsScroll + slideY;
    int y = baseY;

    auto label = [&](const Str& s) {
        text(dc, {x, y, end, y + px(39)}, s, heading, c.fg);
        y += px(42);
    };

    auto drawCardBase = [&](RECT area, float ht, float pt) {
        const COLORREF cardBg = mix(mix(c.panel, c.bg, .55), c.hover, ht * 0.45 + pt * 0.25);
        const COLORREF cardBorder = mix(c.line, c.fg, ht * 0.08);
        if (surf.valid()) {
            surf.fillRoundRect(float(area.left), float(area.top), float(area.right - area.left),
                               float(area.bottom - area.top), float(px(6)), cardBg, 1.f);
            surf.strokeRoundRect(float(area.left), float(area.top), float(area.right - area.left),
                                 float(area.bottom - area.top), float(px(6)), 1.f, cardBorder, 1.f);
        } else {
            fill(dc, area, cardBorder, 6);
            RECT inner = area;
            InflateRect(&inner, -1, -1);
            fill(dc, inner, cardBg, 6);
        }
    };

    auto drawActionBtn = [&](RECT b, int cmd, const Str& caption, bool primary) {
        const float ht = hwnd ? hoverOf(cmd) : (over(b) ? 1.f : 0.f);
        const float pt = pressOf(cmd);
        const COLORREF bgCol = primary
                                   ? (pt > 0.1f ? mix(c.accent, RGB(0, 0, 0), dark ? 0.14 : 0.16)
                                                : mix(c.accent, RGB(255, 255, 255), ht * 0.11))
                                   : mix(c.panel, c.hover, std::max(ht, pt));
        const COLORREF borderCol = primary ? bgCol : mix(c.line, c.fg, ht * 0.12 + pt * 0.18);
        const COLORREF txtCol = primary ? (dark ? RGB(16, 16, 16) : RGB(255, 255, 255)) : c.fg;
        if (surf.valid()) {
            surf.fillRoundRect(float(b.left), float(b.top), float(b.right - b.left), float(b.bottom - b.top),
                               float(px(5)), bgCol, 1.f);
            if (!primary)
                surf.strokeRoundRect(float(b.left), float(b.top), float(b.right - b.left), float(b.bottom - b.top),
                                     float(px(5)), 1.f, borderCol, 1.f);
        } else {
            fill(dc, b, bgCol, 5);
        }
        const int shift = pt > 0.35f ? 1 : 0;
        text(dc, {b.left, b.top + shift, b.right, b.bottom + shift}, caption, primary ? bold : regular, txtCol,
             DT_CENTER);
        RECT hb{b.left, std::max<LONG>(top, b.top), b.right, b.bottom};
        if (hb.bottom > hb.top) hit(hb, cmd);
    };

    auto drawToggleCard = [&](int cmd, wchar_t icon, const Str& title, const Str& subtitle, bool enabled,
                              bool subtitleGreen = false, bool showShield = false) {
        const int cardH = px(62);
        RECT area{x, y, end, y + cardH};
        const float ht = hwnd ? hoverOf(cmd) : (over(area) ? 1.f : 0.f);
        const float pt = pressOf(cmd);
        float tt = enabled ? 1.f : 0.f;
        if (hwnd) {
            auto it = anim.checkMap.find(cmd);
            if (it != anim.checkMap.end()) tt = it->second;
        }
        drawCardBase(area, ht, pt);
        glyph(dc, {x + px(10), y, x + px(42), y + cardH}, icon, mix(c.fg, c.accent, tt * 0.35));

        const int swW = px(40), swH = px(20);
        const int swRight = end - px(16);
        const int swLeft = swRight - swW;
        const int swTop = y + (cardH - swH) / 2;
        const int stateRight = swLeft - px(8);
        const int textRight = stateRight - px(showShield ? 48 : 26);

        text(dc, {x + px(49), y + px(10), textRight, y + px(33)}, title, regular, c.fg);
        text(dc, {x + px(49), y + px(33), textRight, y + px(52)}, subtitle, captionFont,
             subtitleGreen ? c.green : c.muted);

        if (showShield) {
            glyph(dc, {stateRight - px(44), y, stateRight - px(24), y + cardH}, 0xea18, c.muted, true);
        }
        text(dc, {stateRight - px(24), y, stateRight, y + cardH}, enabled ? L"开" : L"关", captionFont,
             enabled ? c.fg : c.muted, DT_RIGHT);

        // Win11 Fluent animated pill Toggle Switch.
        if (surf.valid()) {
            const float fx = float(swLeft), fy = float(swTop), fw = float(swW), fh = float(swH);
            const float rad = fh * 0.5f;
            const COLORREF trackOff = mix(c.panel, c.hover, ht);
            const COLORREF trackCol = mix(trackOff, c.accent, tt);
            const COLORREF borderCol = mix(mix(c.dim, c.fg, ht * 0.28), c.accent, tt);
            surf.fillRoundRect(fx, fy, fw, fh, rad, trackCol, 1.f);
            surf.strokeRoundRect(fx, fy, fw, fh, rad, 1.2f, borderCol, 1.f);

            const float baseKnob = float(px(12)) + ht * float(px(1));
            const float stretchW = pt * float(px(3));
            const float knobH = baseKnob;
            const float knobW = baseKnob + stretchW;
            const float pad = (fh - knobH) * 0.5f;
            const float travel = fw - pad * 2.f - knobW;
            const float knobX = fx + pad + travel * tt;
            const float knobY = fy + pad;
            const COLORREF knobCol = mix(mix(c.muted, c.fg, 0.55 + ht * 0.25), dark ? RGB(18, 18, 18) : RGB(255, 255, 255), tt);
            surf.fillRoundRect(knobX, knobY, knobW, knobH, knobH * 0.5f, knobCol, 1.f);
        } else {
            fill(dc, {swLeft, swTop, swRight, swTop + swH}, enabled ? c.accent : c.dim, 10);
        }

        RECT hitArea{x, std::max<LONG>(top, y), end, y + cardH};
        if (hitArea.bottom > hitArea.top) hit(hitArea, cmd);
        y += cardH + px(5);
    };

    auto select = [&](int cmd, wchar_t icon, const Str& title, const Str& value) {
        RECT area{x, y, end, y + px(57)};
        const float ht = hwnd ? hoverOf(cmd) : (over(area) ? 1.f : 0.f);
        const float pt = pressOf(cmd);
        drawCardBase(area, ht, pt);
        glyph(dc, {x + px(10), y, x + px(42), y + px(57)}, icon, c.fg);
        text(dc, {x + px(49), y, end - px(240), y + px(57)}, title, regular, c.fg);
        RECT box{end - px(226), y + px(12), end - px(14), y + px(45)};
        const COLORREF boxBg = mix(c.panel, c.hover, std::max(ht, pt));
        if (surf.valid()) {
            surf.fillRoundRect(float(box.left), float(box.top), float(box.right - box.left),
                               float(box.bottom - box.top), float(px(5)), boxBg, 1.f);
            surf.strokeRoundRect(float(box.left), float(box.top), float(box.right - box.left),
                                 float(box.bottom - box.top), float(px(5)), 1.f, mix(c.line, c.accent, pt * 0.5),
                                 1.f);
        } else {
            fill(dc, box, c.line, 5);
            InflateRect(&box, -1, -1);
            fill(dc, box, boxBg, 4);
        }
        text(dc, {box.left + px(12), box.top, box.right - px(28), box.bottom}, value, regular, c.fg);
        glyph(dc, {box.right - px(31), box.top, box.right, box.bottom}, 0xe70d, c.fg, true);
        RECT hitArea{x, std::max<LONG>(top, y), end, y + px(57)};
        if (hitArea.bottom > hitArea.top) hit(hitArea, cmd);
        y += px(62);
    };
    auto check = [&](int cmd, const Str& title, bool enabled) {
        RECT rowRect{x - px(6), y + px(2), end, y + px(36)};
        const float ht = hwnd ? hoverOf(cmd) : (over(rowRect) ? 1.f : 0.f);
        const float pt = pressOf(cmd);
        float ct = enabled ? 1.f : 0.f;
        if (hwnd) {
            auto it = anim.checkMap.find(cmd);
            if (it != anim.checkMap.end()) ct = it->second;
        }
        if ((ht > 0.01f || pt > 0.01f) && surf.valid()) {
            surf.fillRoundRect(float(rowRect.left), float(rowRect.top), float(rowRect.right - rowRect.left),
                               float(rowRect.bottom - rowRect.top), float(px(5)), c.hover,
                               std::max(ht * 0.65f, pt * 0.9f));
        }
        RECT box{x + px(3), y + px(9), x + px(23), y + px(29)};
        if (surf.valid()) {
            const float bw = float(box.right - box.left);
            const float bh = float(box.bottom - box.top);
            const float br = float(px(4));
            const COLORREF fillBg = mix(c.panel, c.accent, ct);
            const COLORREF borderCol = mix(mix(c.dim, c.fg, ht * 0.25), c.accent, ct);
            surf.fillRoundRect(float(box.left), float(box.top), bw, bh, br, fillBg, 1.f);
            surf.strokeRoundRect(float(box.left), float(box.top), bw, bh, br, 1.2f, borderCol, 1.f);
            if (ct > 0.15f)
                glyph(dc, box, 0xe73e, mix(fillBg, dark ? c.bg : c.panel, clamp01((ct - 0.15f) / 0.85f)), true);
        } else {
            fill(dc, box, enabled ? c.accent : c.dim, 4);
            if (enabled)
                glyph(dc, box, 0xe73e, dark ? c.bg : c.panel, true);
            else {
                InflateRect(&box, -1, -1);
                fill(dc, box, c.panel, 3);
            }
        }
        text(dc, {x + px(34), y, end, y + px(38)}, title, regular, c.fg);
        RECT hitArea{x, std::max(y, top), end, y + px(38)};
        if (hitArea.bottom > hitArea.top) hit(hitArea, cmd);
        y += px(38);
    };

    // Section 1: Installation, Autostart & System Task Manager replacement
    label(L"安装与系统集成");
    {
        const int cardH = px(68);
        RECT area{x, y, end, y + cardH};
        drawCardBase(area, 0.f, 0.f);
        const bool isInstalled = integration.installed;
        const bool canUpdate = integration.updateAvailable;
        glyph(dc, {x + px(10), y, x + px(42), y + cardH}, isInstalled ? 0xe73e : 0xe896,
              isInstalled ? c.green : c.accent);

        // Right-side action buttons
        int btnCursor = end - px(14);
        const int btnTop = y + (cardH - px(32)) / 2;
        const int btnBottom = btnTop + px(32);
        if (isInstalled) {
            RECT uninstBtn{btnCursor - px(64), btnTop, btnCursor, btnBottom};
            drawActionBtn(uninstBtn, UninstallApp, L"卸载", false);
            btnCursor = uninstBtn.left - px(8);
            if (canUpdate) {
                RECT updBtn{btnCursor - px(94), btnTop, btnCursor, btnBottom};
                drawActionBtn(updBtn, QuickInstall, L"更新安装", true);
                btnCursor = updBtn.left - px(10);
            } else {
                RECT dirBtn{btnCursor - px(86), btnTop, btnCursor, btnBottom};
                drawActionBtn(dirBtn, OpenInstallDir, L"打开位置", false);
                btnCursor = dirBtn.left - px(10);
            }
        } else {
            RECT instBtn{btnCursor - px(104), btnTop, btnCursor, btnBottom};
            drawActionBtn(instBtn, QuickInstall, L"快速安装", true);
            btnCursor = instBtn.left - px(10);
        }

        const Str instTitle = !isInstalled  ? L"快速安装到本机"
                              : canUpdate   ? L"已安装（检测到可更新版本）"
                                            : L"已安装到本机";
        const Str instSub = !isInstalled
                                ? L"一键复制到用户程序目录，添加开始菜单与系统卸载入口（免管理员权限）"
                                : integration.installedExe;
        const Str badge = !isInstalled ? L"便携模式" : canUpdate ? L"可更新" : L"已安装";
        const COLORREF badgeCol = !isInstalled ? c.muted : canUpdate ? c.accent : c.green;

        SelectObject(dc, bold);
        SIZE titleSz{};
        GetTextExtentPoint32W(dc, instTitle.c_str(), int(instTitle.size()), &titleSz);
        const int titleEnd = std::min<int>(btnCursor - px(64), x + px(49) + int(titleSz.cx) + px(4));
        text(dc, {x + px(49), y + px(11), std::max(x + px(120), titleEnd), y + px(35)}, instTitle, bold, c.fg);
        if (titleEnd + px(62) < btnCursor && contentW > px(420)) {
            RECT badgeRect{titleEnd + px(8), y + px(14), titleEnd + px(66), y + px(32)};
            if (surf.valid())
                surf.fillRoundRect(float(badgeRect.left), float(badgeRect.top), float(badgeRect.right - badgeRect.left),
                                   float(badgeRect.bottom - badgeRect.top), float(px(9)), badgeCol, dark ? 0.22f : 0.14f);
            text(dc, badgeRect, badge, captionFont, badgeCol, DT_CENTER);
        }
        text(dc, {x + px(49), y + px(36), btnCursor, y + px(56)}, instSub, captionFont, c.muted);
        y += cardH + px(5);
    }

    drawToggleCard(ToggleAutostart, 0xe7e8, L"开机自动启动",
                   integration.autostart
                       ? (hasElevatedAutostartTask()
                              ? L"已启用（管理员静默自启）· 登录 Windows 免弹窗驻留托盘"
                              : L"已启用 · 登录 Windows 时静默常驻托盘，按快捷键即可秒开")
                       : L"登录 Windows 时静默启动到系统托盘，随时秒开且几乎零占用",
                   integration.autostart, integration.autostart, false);

    drawToggleCard(TogglePreferAdmin, 0xea18, L"始终以管理员身份运行",
                   options.preferAdmin
                       ? (elevated ? L"已记忆并在管理员模式下运行 · 完整 ETW 流量、防火墙断网与系统注册表编辑可用"
                                   : L"已记忆 · 下次启动将自动请求管理员权限（切换到管理员模式时也会自动记住）")
                       : L"开启后记忆管理员模式，下次启动自动进入管理员模式（开启自启时可免弹窗高权限自启）",
                   options.preferAdmin, options.preferAdmin && elevated, !elevated);

    {
        const Str repSub = integration.replacedTaskMgr
                               ? L"已接管 Ctrl+Shift+Esc、任务栏右键与 Ctrl+Alt+Del · 随时可一键还原"
                               : !integration.externalDebugger.empty()
                                     ? L"当前由其他程序接管，点击可切换为本程序（需管理员授权）"
                                     : L"接管 Ctrl+Shift+Esc、任务栏右键与 Ctrl+Alt+Del（需管理员授权）";
        drawToggleCard(ToggleReplaceTaskMgr, 0xe765, L"替换系统任务管理器 (Ctrl+Shift+Esc)", repSub,
                       integration.replacedTaskMgr, integration.replacedTaskMgr, !elevated);
    }

    y += px(10);
    label(L"常规");
    select(DefaultSelect, 0xe80f, L"默认开始页", titles[options.initial]);
    select(SpeedSelect, 0xe72c, L"实时更新速度", ratesText[options.rate]);
    select(ThemeSelect, 0xe790, L"应用主题", themes[options.theme]);
    y += px(10);
    label(L"窗口管理");
    check(Topmost, L"置于顶层", options.top);
    check(MinimizeOnUse, L"使用时最小化", options.minOnUse);
    check(HideOnMinimize, L"最小化时隐藏", options.hide);
    y += px(12);
    label(L"其他选项");
    check(PromptEco, L"在应用效率模式之前询问", options.promptEco);
    check(Grouping, L"按类型分组", table.grouped);
    check(AllHistory, L"显示所有进程的历史记录", table.allHistory);
    y += px(22);
    {
        RECT resetHit{x, std::max(y, top), x + px(186), y + px(36)};
        const float ht = hoverOf(RestoreDefaults);
        if (ht > 0.01f && surf.valid())
            surf.fillRoundRect(float(x - px(6)), float(y + px(2)), float(px(192)), float(px(32)), float(px(5)),
                               c.hover, ht);
        text(dc, {x, y, end, y + px(36)}, L"将所有设置重置为默认值", regular, mix(c.blue, c.accent, ht * 0.4));
        if (resetHit.bottom > resetHit.top) hit(resetHit, RestoreDefaults);
        y += px(36);
    }

    settingsContentH = std::max(px(665), (y - baseY) + px(28));
    settingsMax = std::max(0, settingsContentH - (height - top));

    if (settingsMax) {
        int track = height - top - px(10),
            size = std::max(px(34), MulDiv(track, height - top, std::max(1, settingsContentH)));
        int pos = top + px(5) + MulDiv(track - size, std::clamp(settingsScroll, 0, settingsMax), settingsMax);
        const float exp = hwnd ? anim.vBarExpand : (mouse.x >= right ? 1.f : 0.f);
        const float barW = float(px(3)) + float(px(3)) * exp;
        const float barX = float(width - px(2)) - barW;
        const float alpha = 0.50f + 0.42f * exp;
        const COLORREF col = drag == VertBar ? mix(c.scroll, c.fg, 0.35) : c.scroll;
        if (surf.valid())
            surf.fillRoundRect(barX, float(pos), barW, float(size), barW * 0.5f, col, alpha);
        else
            fill(dc, {int(barX), pos, int(barX + barW), pos + size}, col, 2);
        hit({right - px(2), pos, width, pos + size}, VertBar);
    }
    RestoreDC(dc, saved);
}

} // namespace tmgr
