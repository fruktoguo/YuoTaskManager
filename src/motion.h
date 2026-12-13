#pragma once
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace tmgr {

inline float clamp01(float v) {
    return std::clamp(v, 0.f, 1.f);
}

inline double easeOutCubic(double t) {
    t = std::clamp(t, 0.0, 1.0);
    const double u = 1.0 - t;
    return 1.0 - u * u * u;
}

inline double easeOutQuint(double t) {
    t = std::clamp(t, 0.0, 1.0);
    const double u = 1.0 - t;
    return 1.0 - u * u * u * u * u;
}

inline COLORREF mixColor(COLORREF a, COLORREF b, double ratio) {
    ratio = std::clamp(ratio, 0.0, 1.0);
    auto ch = [ratio](int x, int y) { return int(std::lround(x + (y - x) * ratio)); };
    return RGB(ch(GetRValue(a), GetRValue(b)), ch(GetGValue(a), GetGValue(b)), ch(GetBValue(a), GetBValue(b)));
}

// Analytical damped harmonic spring (critically damped when damping >= 1,
// smoothly underdamped when 0 < damping < 1). Unconditionally stable at any dt
// and continuously interruptible when targets change mid-flight.
struct Spring {
    double value = 0.0;
    double target = 0.0;
    double velocity = 0.0;
    double omega = 22.0;    // angular frequency (rad/s)
    double damping = 1.0;   // damping ratio (1.0 = critically damped, <1 = subtle bounce)
    double epsilon = 0.25;  // settle position threshold
    bool initialized = false;

    void snap(double v) {
        value = target = v;
        velocity = 0.0;
        initialized = true;
    }

    void setTarget(double t) {
        if (!initialized) {
            snap(t);
            return;
        }
        target = t;
    }

    bool active() const {
        return initialized && (std::abs(target - value) > epsilon || std::abs(velocity) > epsilon * 2.0);
    }

    bool step(double dt) {
        if (!initialized) return false;
        if (!active()) {
            value = target;
            velocity = 0.0;
            return false;
        }
        const double x0 = value - target;
        const double v0 = velocity;
        const double w = omega;
        const double z = damping;
        if (z >= 0.999) {
            const double e = std::exp(-w * dt);
            const double c2 = v0 + w * x0;
            value = target + e * (x0 + c2 * dt);
            velocity = e * (v0 - w * c2 * dt);
        } else {
            const double wd = w * std::sqrt(1.0 - z * z);
            const double e = std::exp(-z * w * dt);
            const double c1 = x0;
            const double c2 = (v0 + z * w * x0) / wd;
            const double s = std::sin(wd * dt);
            const double c = std::cos(wd * dt);
            value = target + e * (c1 * c + c2 * s);
            velocity = e * ((c2 * wd - c1 * z * w) * c - (c1 * wd + c2 * z * w) * s);
        }
        if (std::abs(target - value) <= epsilon && std::abs(velocity) <= epsilon * 2.0) {
            value = target;
            velocity = 0.0;
            return false;
        }
        return true;
    }
};

// Frame-rate independent exponential smoothing for opacity / color / hover transitions.
inline bool approach(float& value, float target, float speed, double dt, float eps = 0.004f) {
    const float diff = target - value;
    if (std::abs(diff) <= eps) {
        value = target;
        return false;
    }
    const float factor = 1.f - std::exp(-speed * float(dt));
    value += diff * factor;
    if (std::abs(target - value) <= eps) {
        value = target;
        return false;
    }
    return true;
}

inline bool approach(double& value, double target, double speed, double dt, double eps = 0.002) {
    const double diff = target - value;
    if (std::abs(diff) <= eps) {
        value = target;
        return false;
    }
    const double factor = 1.0 - std::exp(-speed * dt);
    value += diff * factor;
    if (std::abs(target - value) <= eps) {
        value = target;
        return false;
    }
    return true;
}

// Fast 32-bit top-down DIB subpixel anti-aliased renderer.
// Works directly on any top-down 32bpp DIB selected into an HDC (including offscreen self-tests),
// blending seamlessly with GDI ClearType text and icons while preserving 120-240Hz frame budgets.
class Surface {
    HDC dc_{};
    uint32_t* bits_{};
    int width_{};
    int height_{};
    int stride_{};
    RECT clip_{};

    static inline uint32_t packBGR(COLORREF c) {
        return (uint32_t(GetRValue(c)) << 16) | (uint32_t(GetGValue(c)) << 8) | uint32_t(GetBValue(c));
    }

    static inline uint32_t blendPixel(uint32_t dst, int sr, int sg, int sb, int alpha256) {
        if (alpha256 <= 0) return dst;
        if (alpha256 >= 256) return (uint32_t(sr) << 16) | (uint32_t(sg) << 8) | uint32_t(sb);
        const int inv = 256 - alpha256;
        const int dr = (dst >> 16) & 0xFF;
        const int dg = (dst >> 8) & 0xFF;
        const int db = dst & 0xFF;
        const int r = (sr * alpha256 + dr * inv) >> 8;
        const int g = (sg * alpha256 + dg * inv) >> 8;
        const int b = (sb * alpha256 + db * inv) >> 8;
        return (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b);
    }

    // Signed distance to axis-aligned rounded box centered at (cx, cy) with half-extents (hx, hy) and corner radius r.
    static inline float sdRoundBox(float px, float py, float cx, float cy, float hx, float hy, float r) {
        const float qx = std::abs(px - cx) - (hx - r);
        const float qy = std::abs(py - cy) - (hy - r);
        const float ox = std::max(qx, 0.f);
        const float oy = std::max(qy, 0.f);
        return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.f) - r;
    }

  public:
    explicit Surface(HDC dc) : dc_(dc) {
        if (!dc) return;
        HBITMAP bmp = static_cast<HBITMAP>(GetCurrentObject(dc, OBJ_BITMAP));
        if (!bmp) return;
        DIBSECTION ds{};
        if (GetObjectW(bmp, sizeof(ds), &ds) != sizeof(ds)) return;
        if (!ds.dsBm.bmBits || ds.dsBmih.biBitCount != 32 || ds.dsBmih.biHeight >= 0) return;
        GdiFlush();
        bits_ = static_cast<uint32_t*>(ds.dsBm.bmBits);
        width_ = ds.dsBm.bmWidth;
        height_ = -ds.dsBmih.biHeight;
        stride_ = ds.dsBm.bmWidthBytes / 4;
        clip_ = {0, 0, width_, height_};
        RECT cb{};
        if (GetClipBox(dc, &cb) != ERROR) {
            clip_.left = std::max<LONG>(0, cb.left);
            clip_.top = std::max<LONG>(0, cb.top);
            clip_.right = std::min<LONG>(width_, cb.right);
            clip_.bottom = std::min<LONG>(height_, cb.bottom);
        }
    }

    bool valid() const { return bits_ != nullptr && clip_.right > clip_.left && clip_.bottom > clip_.top; }

    void refreshClip() {
        if (!bits_) return;
        GdiFlush();
        clip_ = {0, 0, width_, height_};
        RECT cb{};
        if (GetClipBox(dc_, &cb) != ERROR) {
            clip_.left = std::max<LONG>(0, cb.left);
            clip_.top = std::max<LONG>(0, cb.top);
            clip_.right = std::min<LONG>(width_, cb.right);
            clip_.bottom = std::min<LONG>(height_, cb.bottom);
        }
    }

    void fillRectAlpha(RECT r, COLORREF color, float alpha) const {
        if (alpha <= 0.002f) return;
        if (!valid()) {
            if (alpha >= 0.5f && r.right > r.left && r.bottom > r.top) {
                SetDCBrushColor(dc_, color);
                FillRect(dc_, &r, HBRUSH(GetStockObject(DC_BRUSH)));
            }
            return;
        }
        const int x0 = std::max<int>(r.left, clip_.left);
        const int y0 = std::max<int>(r.top, clip_.top);
        const int x1 = std::min<int>(r.right, clip_.right);
        const int y1 = std::min<int>(r.bottom, clip_.bottom);
        if (x1 <= x0 || y1 <= y0) return;
        const int a256 = std::clamp(int(std::lround(alpha * 256.f)), 0, 256);
        if (a256 <= 0) return;
        if (a256 >= 256) {
            const uint32_t packed = packBGR(color);
            for (int y = y0; y < y1; ++y) {
                uint32_t* row = bits_ + y * stride_ + x0;
                std::fill_n(row, x1 - x0, packed);
            }
            return;
        }
        const int sr = GetRValue(color), sg = GetGValue(color), sb = GetBValue(color);
        for (int y = y0; y < y1; ++y) {
            uint32_t* row = bits_ + y * stride_;
            for (int x = x0; x < x1; ++x) row[x] = blendPixel(row[x], sr, sg, sb, a256);
        }
    }

    // Subpixel anti-aliased rounded rectangle with fast interior scanline path.
    void fillRoundRect(float x, float y, float w, float h, float radius, COLORREF color, float alpha = 1.f) const {
        if (w <= 0.f || h <= 0.f || alpha <= 0.002f) return;
        if (!valid()) {
            RECT r{int(std::floor(x)), int(std::floor(y)), int(std::ceil(x + w)), int(std::ceil(y + h))};
            SetDCBrushColor(dc_, color);
            if (radius > 0.5f) {
                auto b = SelectObject(dc_, GetStockObject(DC_BRUSH));
                auto p = SelectObject(dc_, GetStockObject(NULL_PEN));
                int d = int(std::lround(radius * 2.f));
                RoundRect(dc_, r.left, r.top, r.right + 1, r.bottom + 1, d, d);
                SelectObject(dc_, p);
                SelectObject(dc_, b);
            } else {
                FillRect(dc_, &r, HBRUSH(GetStockObject(DC_BRUSH)));
            }
            return;
        }
        const float r = std::clamp(radius, 0.f, std::min(w, h) * 0.5f);
        const int x0 = std::max<int>(int(std::floor(x)), clip_.left);
        const int y0 = std::max<int>(int(std::floor(y)), clip_.top);
        const int x1 = std::min<int>(int(std::ceil(x + w)), clip_.right);
        const int y1 = std::min<int>(int(std::ceil(y + h)), clip_.bottom);
        if (x1 <= x0 || y1 <= y0) return;

        const float cx = x + w * 0.5f;
        const float cy = y + h * 0.5f;
        const float hx = w * 0.5f;
        const float hy = h * 0.5f;
        const int sr = GetRValue(color), sg = GetGValue(color), sb = GetBValue(color);
        const uint32_t packed = packBGR(color);
        const int fullAlpha = std::clamp(int(std::lround(alpha * 256.f)), 0, 256);

        // Interior band guaranteed to have coverage == 1.0 (no corner AA needed).
        const int innerY0 = int(std::ceil(y + r + 1.f));
        const int innerY1 = int(std::floor(y + h - r - 1.f));
        const int innerX0 = std::max(x0, int(std::ceil(x + 1.f)));
        const int innerX1 = std::min(x1, int(std::floor(x + w - 1.f)));
        const int cornerX0 = std::max(x0, int(std::ceil(x + r + 1.f)));
        const int cornerX1 = std::min(x1, int(std::floor(x + w - r - 1.f)));

        for (int py = y0; py < y1; ++py) {
            uint32_t* row = bits_ + py * stride_;
            const float fy = float(py) + 0.5f;
            const bool middleY = (py >= innerY0 && py < innerY1);
            const int fastLeft = middleY ? innerX0 : cornerX0;
            const int fastRight = middleY ? innerX1 : cornerX1;
            const bool hasFast = fastRight > fastLeft && (middleY || (fy >= y + 1.f && fy <= y + h - 1.f));

            auto evalSpan = [&](int sx0, int sx1) {
                for (int px = sx0; px < sx1; ++px) {
                    const float d = sdRoundBox(float(px) + 0.5f, fy, cx, cy, hx, hy, r);
                    const float cov = std::clamp(0.5f - d, 0.f, 1.f);
                    if (cov <= 0.f) continue;
                    const int a256 = int(std::lround(cov * alpha * 256.f));
                    if (a256 >= 256)
                        row[px] = packed;
                    else if (a256 > 0)
                        row[px] = blendPixel(row[px], sr, sg, sb, a256);
                }
            };

            if (hasFast) {
                evalSpan(x0, fastLeft);
                if (fullAlpha >= 256) {
                    std::fill_n(row + fastLeft, fastRight - fastLeft, packed);
                } else {
                    for (int px = fastLeft; px < fastRight; ++px)
                        row[px] = blendPixel(row[px], sr, sg, sb, fullAlpha);
                }
                evalSpan(fastRight, x1);
            } else {
                evalSpan(x0, x1);
            }
        }
    }

    // Subpixel anti-aliased rounded rectangle border stroke (drawn inside [x, x+w] x [y, y+h]).
    void strokeRoundRect(float x, float y, float w, float h, float radius, float thickness, COLORREF color,
                         float alpha = 1.f) const {
        if (w <= 0.f || h <= 0.f || thickness <= 0.f || alpha <= 0.002f || !valid()) return;
        const float r = std::clamp(radius, 0.f, std::min(w, h) * 0.5f);
        const int x0 = std::max<int>(int(std::floor(x)), clip_.left);
        const int y0 = std::max<int>(int(std::floor(y)), clip_.top);
        const int x1 = std::min<int>(int(std::ceil(x + w)), clip_.right);
        const int y1 = std::min<int>(int(std::ceil(y + h)), clip_.bottom);
        if (x1 <= x0 || y1 <= y0) return;

        const float cx = x + w * 0.5f;
        const float cy = y + h * 0.5f;
        const float hx = w * 0.5f;
        const float hy = h * 0.5f;
        const int sr = GetRValue(color), sg = GetGValue(color), sb = GetBValue(color);

        const int skipX0 = std::max(x0, int(std::ceil(x + r + thickness + 1.f)));
        const int skipX1 = std::min(x1, int(std::floor(x + w - r - thickness - 1.f)));
        const int skipY0 = int(std::ceil(y + thickness + 1.f));
        const int skipY1 = int(std::floor(y + h - thickness - 1.f));

        for (int py = y0; py < y1; ++py) {
            uint32_t* row = bits_ + py * stride_;
            const float fy = float(py) + 0.5f;
            const bool canSkipMiddle = (py >= skipY0 && py < skipY1 && skipX1 > skipX0);
            auto evalSpan = [&](int sx0, int sx1) {
                for (int px = sx0; px < sx1; ++px) {
                    const float d = sdRoundBox(float(px) + 0.5f, fy, cx, cy, hx, hy, r);
                    // Inside [ -thickness, 0 ] with 1px smooth anti-aliasing on both outer & inner edges.
                    const float outer = std::clamp(0.5f - d, 0.f, 1.f);
                    const float inner = std::clamp(0.5f + (d + thickness), 0.f, 1.f);
                    const float cov = outer * inner;
                    if (cov <= 0.f) continue;
                    const int a256 = int(std::lround(cov * alpha * 256.f));
                    if (a256 > 0) row[px] = blendPixel(row[px], sr, sg, sb, a256);
                }
            };
            if (canSkipMiddle) {
                evalSpan(x0, skipX0);
                evalSpan(skipX1, x1);
            } else {
                evalSpan(x0, x1);
            }
        }
    }

    // Horizontal linear gradient inside a rounded pill (great for Memory composition / accent bars).
    void fillHorizontalGradientRoundRect(float x, float y, float w, float h, float radius, COLORREF c0, COLORREF c1,
                                         float alpha = 1.f) const {
        if (w <= 0.f || h <= 0.f || alpha <= 0.002f || !valid()) return;
        const float r = std::clamp(radius, 0.f, std::min(w, h) * 0.5f);
        const int x0 = std::max<int>(int(std::floor(x)), clip_.left);
        const int y0 = std::max<int>(int(std::floor(y)), clip_.top);
        const int x1 = std::min<int>(int(std::ceil(x + w)), clip_.right);
        const int y1 = std::min<int>(int(std::ceil(y + h)), clip_.bottom);
        if (x1 <= x0 || y1 <= y0) return;
        const float cx = x + w * 0.5f;
        const float cy = y + h * 0.5f;
        const float hx = w * 0.5f;
        const float hy = h * 0.5f;
        const float invW = 1.f / std::max(1.f, w);
        const int r0 = GetRValue(c0), g0 = GetGValue(c0), b0 = GetBValue(c0);
        const int r1 = GetRValue(c1), g1 = GetGValue(c1), b1 = GetBValue(c1);
        for (int py = y0; py < y1; ++py) {
            uint32_t* row = bits_ + py * stride_;
            const float fy = float(py) + 0.5f;
            for (int px = x0; px < x1; ++px) {
                const float fx = float(px) + 0.5f;
                const float d = sdRoundBox(fx, fy, cx, cy, hx, hy, r);
                const float cov = std::clamp(0.5f - d, 0.f, 1.f);
                if (cov <= 0.f) continue;
                const float t = clamp01((fx - x) * invW);
                const int sr = int(r0 + (r1 - r0) * t);
                const int sg = int(g0 + (g1 - g0) * t);
                const int sb = int(b0 + (b1 - b0) * t);
                const int a256 = int(std::lround(cov * alpha * 256.f));
                if (a256 > 0) row[px] = blendPixel(row[px], sr, sg, sb, a256);
            }
        }
    }

    // Soft vertical fade overlay (used for subtle top/bottom edge feathering or smooth page cross-fade).
    void fillVerticalGradient(RECT r, COLORREF topColor, float topAlpha, COLORREF bottomColor, float bottomAlpha) const {
        if (!valid()) return;
        const int x0 = std::max<int>(r.left, clip_.left);
        const int y0 = std::max<int>(r.top, clip_.top);
        const int x1 = std::min<int>(r.right, clip_.right);
        const int y1 = std::min<int>(r.bottom, clip_.bottom);
        if (x1 <= x0 || y1 <= y0) return;
        const float span = float(std::max<int>(1, r.bottom - r.top));
        const int r0 = GetRValue(topColor), g0 = GetGValue(topColor), b0 = GetBValue(topColor);
        const int r1 = GetRValue(bottomColor), g1 = GetGValue(bottomColor), b1 = GetBValue(bottomColor);
        for (int y = y0; y < y1; ++y) {
            const float t = clamp01((float(y - r.top) + 0.5f) / span);
            const float a = topAlpha + (bottomAlpha - topAlpha) * t;
            const int a256 = std::clamp(int(std::lround(a * 256.f)), 0, 256);
            if (a256 <= 0) continue;
            const int sr = int(r0 + (r1 - r0) * t);
            const int sg = int(g0 + (g1 - g0) * t);
            const int sb = int(b0 + (b1 - b0) * t);
            uint32_t* row = bits_ + y * stride_;
            for (int x = x0; x < x1; ++x) row[x] = blendPixel(row[x], sr, sg, sb, a256);
        }
    }
};

} // namespace tmgr
