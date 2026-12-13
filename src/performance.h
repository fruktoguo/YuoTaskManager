#pragma once
#include "model.h"
#include "motion.h"
#include <unordered_map>

namespace tmgr {
struct PerformanceView {
    int selected = 0;
    bool summary = false;
    bool logical = false;
    bool kernel = false;
    Str savedDeviceKey;

    void draw(HDC dc, RECT area, UINT dpi, bool dark, const Hardware& hw, POINT mouse, bool animate = true);
    bool click(POINT pt, const Hardware& hw);
    void wheel(double steps, const Hardware& hw);
    void select(int index, const Hardware& hw);
    int dividerWidthDip() const { return int(std::lround(dividerDip)); }
    void setDividerWidthDip(int d);
    Str selectedDeviceKey(const Hardware* hw) const;
    void applySavedDevice(const Hardware& hw);

    // Split-pane divider & device-list scrollbar interaction
    int dividerX(RECT area, UINT dpi) const;
    bool overDivider(POINT pt, RECT area, UINT dpi) const;
    bool beginDividerDrag(POINT pt, RECT area, UINT dpi, bool twice);
    void updateDividerDrag(POINT pt, RECT area, UINT dpi);
    void endDividerDrag();
    bool isDividerDragging() const { return dividerDragging; }

    bool overBar(POINT pt, const Hardware& hw) const;
    bool beginBarDrag(POINT pt, const Hardware& hw);
    void updateBarDrag(POINT pt, const Hardware& hw);
    void endBarDrag();
    bool isBarDragging() const { return barDragging; }

    void onNewHardware(const std::shared_ptr<const Hardware>& hw);
    void onThemeOrPageEnter();
    bool step(double dt, const Hardware* hw, POINT mouse, RECT area, UINT dpi);

  private:
    RECT list{};
    int itemHeight = 0, scroll = 0, gutter = 0, lastSelection = -1;
    double dividerDip = 214.0;
    Spring dividerSpring{214.0, 214.0, 0.0, 24.0, 1.0, 0.25, true};
    bool dividerDragging = false;
    int dividerDragOffset = 0;
    float dividerHoverT = 0.f;

    Spring scrollSpring{0.0, 0.0, 0.0, 22.0, 1.0, 0.3, true};
    bool barDragging = false;
    int barDragStartY = 0, barDragStartScroll = 0, barDragRange = 0;
    float barExpandT = 0.f;
    double barActivity = 0.0;

    Spring pillY{0.0, 0.0, 0.0, 28.0, 0.84, 0.2, false};
    float detailProgress = 1.f;
    double sampleBlend = 1.0;
    std::shared_ptr<const Hardware> lastHardware;
    double memSmooth = -1.0;
    std::unordered_map<int, float> cardHover;
    std::unordered_map<Str, std::vector<double>> prevValues;
    std::unordered_map<Str, std::vector<double>> prevSecondary;
    std::unordered_map<Str, double> prevCeilings;

    int limit(const Hardware& hw) const;
    RECT thumb(const Hardware& hw) const;
    int clampDividerDip(double dipVal, RECT area, UINT dpi) const;
};
} // namespace tmgr
