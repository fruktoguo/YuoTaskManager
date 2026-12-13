#include "window.h"
#include <dwmapi.h>
#include <objbase.h>
#include <objidl.h>
#include <shlwapi.h>
namespace Gdiplus {
using std::max;
using std::min;
} // namespace Gdiplus
#include <gdiplus.h>

namespace tmgr {
using std::to_wstring;
namespace {
constexpr wchar_t settingsKey[] = L"Software\\YuoTaskManager";
constexpr wchar_t legacySettingsKey[] = L"Software\\Vibe\\TaskManager";
constexpr wchar_t searchPrompt[] = L"输入名称、发布者或 PID 进行搜索";
constexpr int searchId = 801;
constexpr int regPathId = 802;
constexpr UINT_PTR fallbackTimerId = 1;
constexpr UINT_PTR modalAnimTimerId = 2;

const wchar_t* activeReadKey() {
    HKEY h = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, settingsKey, 0, KEY_QUERY_VALUE, &h) == ERROR_SUCCESS) {
        RegCloseKey(h);
        return settingsKey;
    }
    return legacySettingsKey;
}
int readOption(const Str& key, int def, int min = 0, int max = 1, const wchar_t* regRoot = settingsKey) {
    DWORD n = 0, sz = sizeof(n);
    return RegGetValueW(HKEY_CURRENT_USER, regRoot, key.c_str(), RRF_RT_REG_DWORD, nullptr, &n, &sz) ==
                       ERROR_SUCCESS &&
                   n >= DWORD(min) && n <= DWORD(max)
               ? int(n)
               : def;
}
Str readOptionStr(const Str& key, const wchar_t* regRoot = settingsKey) {
    DWORD sz = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, regRoot, key.c_str(), RRF_RT_REG_SZ, nullptr, nullptr, &sz) != ERROR_SUCCESS ||
        sz < sizeof(wchar_t))
        return {};
    Str buf(sz / sizeof(wchar_t) + 1, L'\0');
    if (RegGetValueW(HKEY_CURRENT_USER, regRoot, key.c_str(), RRF_RT_REG_SZ, nullptr, buf.data(), &sz) !=
        ERROR_SUCCESS)
        return {};
    buf.resize(wcsnlen(buf.c_str(), buf.size()));
    return buf;
}
void writeOption(const Str& key, int v) {
    RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, key.c_str(), REG_DWORD, &v, sizeof(v));
}
void writeOptionStr(const Str& key, const Str& v) {
    RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, key.c_str(), REG_SZ, v.c_str(),
                    DWORD((v.size() + 1) * sizeof(wchar_t)));
}
Str columnKey(int page, Field f) {
    return L"Column." + to_wstring(page) + L"." + to_wstring(f);
}
bool held(int vk) {
    return GetKeyState(vk) < 0;
}
uint64_t hashHeatKeyLocal(const Str& rowKey, int field) {
    uint64_t h = 14695981039346656037ULL;
    for (wchar_t ch : rowKey) {
        h ^= uint64_t(ch);
        h *= 1099511628211ULL;
    }
    h ^= uint64_t(field) * 0x9e3779b97f4a7c15ULL;
    return h;
}
Colors lerpPalette(const Colors& a, const Colors& b, double t) {
    return {mixColor(a.bg, b.bg, t),           mixColor(a.panel, b.panel, t),
            mixColor(a.fg, b.fg, t),           mixColor(a.muted, b.muted, t),
            mixColor(a.dim, b.dim, t),         mixColor(a.line, b.line, t),
            mixColor(a.hover, b.hover, t),     mixColor(a.selected, b.selected, t),
            mixColor(a.nav, b.nav, t),         mixColor(a.blue, b.blue, t),
            mixColor(a.accent, b.accent, t),   mixColor(a.edit, b.edit, t),
            mixColor(a.scroll, b.scroll, t),   mixColor(a.heat, b.heat, t),
            mixColor(a.green, b.green, t)};
}
LRESULT CALLBACK editProc(HWND edit, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR ref) {
    auto w = reinterpret_cast<Window*>(ref);
    if (msg == WM_KEYDOWN) {
        if (wp == VK_ESCAPE || wp == VK_DOWN || wp == VK_RETURN || wp == VK_TAB) {
            if (wp == VK_ESCAPE) SetWindowTextW(edit, L"");
            SetFocus(w->hwnd);
            if (wp == VK_DOWN || wp == VK_RETURN) {
                w->table.select(-1);
                w->key(VK_DOWN);
            }
            return 0;
        }
        if (wp == 'A' && held(VK_CONTROL)) {
            SendMessageW(edit, EM_SETSEL, 0, -1);
            return 0;
        }
    }
    if (msg == WM_CHAR && (wp == VK_ESCAPE || wp == VK_RETURN || wp == VK_TAB)) return 0;
    return DefSubclassProc(edit, msg, wp, lp);
}
LRESULT CALLBACK regPathEditProc(HWND edit, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR ref) {
    auto w = reinterpret_cast<Window*>(ref);
    if (msg == WM_KEYDOWN) {
        if (wp == VK_RETURN) {
            Str path(GetWindowTextLengthW(edit) + 1, L'\0');
            path.resize(GetWindowTextW(edit, path.data(), int(path.size())));
            w->reg.navigateTo(path);
            w->syncRegPathBox();
            w->saveOptions();
            SetFocus(w->hwnd);
            w->kickAnimation();
            w->repaint();
            return 0;
        }
        if (wp == VK_ESCAPE) {
            w->lastRegPathText.clear();
            w->syncRegPathBox();
            SetFocus(w->hwnd);
            return 0;
        }
        if (wp == 'A' && held(VK_CONTROL)) {
            SendMessageW(edit, EM_SETSEL, 0, -1);
            return 0;
        }
    }
    if (msg == WM_CHAR && (wp == VK_RETURN || wp == VK_ESCAPE)) return 0;
    return DefSubclassProc(edit, msg, wp, lp);
}
} // namespace

void Options::read(Table& table, PerformanceView& perf, RegistryView& reg) {
    const wchar_t* root = activeReadKey();
    for (int i = 0; i < 3; ++i)
        table.percentages[i] = readOption(L"Percent." + to_wstring(i), 0, 0, 1, root) != 0;
    initial = readOption(L"Initial", 0, 0, Registry, root);
    theme = readOption(L"Theme", 0, 0, 2, root);
    rate = readOption(L"Rate", 1, 0, 3, root);
    width = readOption(L"Width", width, 720, 7680, root);
    height = readOption(L"Height", height, 470, 4320, root);
    narrow = readOption(L"Narrow", 0, 0, 1, root) != 0;
    hide = readOption(L"Tray", 0, 0, 1, root) != 0;
    top = readOption(L"Top", 0, 0, 1, root) != 0;
    minOnUse = readOption(L"MinOnUse", 1, 0, 1, root) != 0;
    promptEco = readOption(L"PromptEco", 1, 0, 1, root) != 0;
    preferAdmin = readOption(L"PreferAdmin", 0, 0, 1, root) != 0;
    table.grouped = readOption(L"Group", 1, 0, 1, root) != 0;
    table.allHistory = readOption(L"History", 0, 0, 1, root) != 0;
    for (int i = 0; i < Settings; ++i) {
        auto& l = table.layouts[i];
        auto order = readOption(L"Order." + to_wstring(i), Name, 0, FieldCount - 1, root);
        for (auto& col : l.columns) {
            int val = readOption(columnKey(i, col.id), col.width * 2 + col.visible, 90, 4001, root);
            col.width = val / 2;
            col.visible = col.id == Name || (val % 2 != 0);
            if (col.id == order && col.visible) l.sort = col.id;
        }
        l.descending = readOption(L"Desc." + to_wstring(i), 0, 0, 1, root) != 0;
    }
    perf.logical = readOption(L"Perf.Logical", 0, 0, 1, root) != 0;
    perf.kernel = readOption(L"Perf.Kernel", 0, 0, 1, root) != 0;
    perf.summary = readOption(L"Perf.Summary", 0, 0, 1, root) != 0;
    perf.setDividerWidthDip(readOption(L"Perf.Divider", 214, 156, 380, root));
    perf.savedDeviceKey = readOptionStr(L"Perf.Device", root);
    reg.setSavedLayout(readOption(L"Reg.Split", 290, 165, 640, root), readOption(L"Reg.Col0", 220, 90, 900, root),
                       readOption(L"Reg.Col1", 124, 80, 480, root), readOptionStr(L"Reg.Path", root));
}
void Options::save(Table& table, const PerformanceView& perf, const RegistryView& reg) const {
    for (int i = 0; i < 3; ++i)
        writeOption(L"Percent." + to_wstring(i), table.percentages[i]);
    writeOption(L"Theme", theme);
    writeOption(L"Rate", rate);
    writeOption(L"Initial", initial);
    writeOption(L"Width", width);
    writeOption(L"Height", height);
    writeOption(L"Narrow", narrow);
    writeOption(L"Tray", hide);
    writeOption(L"Top", top);
    writeOption(L"MinOnUse", minOnUse);
    writeOption(L"PromptEco", promptEco);
    writeOption(L"PreferAdmin", preferAdmin ? 1 : 0);
    writeOption(L"Group", table.grouped);
    writeOption(L"History", table.allHistory);
    for (int i = 0; i < Settings; ++i) {
        auto& l = table.layouts[i];
        writeOption(L"Order." + to_wstring(i), l.sort);
        writeOption(L"Desc." + to_wstring(i), l.descending);
        for (auto& col : l.columns)
            writeOption(columnKey(i, col.id), col.width * 2 + col.visible);
    }
    writeOption(L"Perf.Logical", perf.logical ? 1 : 0);
    writeOption(L"Perf.Kernel", perf.kernel ? 1 : 0);
    writeOption(L"Perf.Summary", perf.summary ? 1 : 0);
    writeOption(L"Perf.Divider", perf.dividerWidthDip());
    const Str devKey = perf.selectedDeviceKey(table.frame.hardware.get());
    if (!devKey.empty()) writeOptionStr(L"Perf.Device", devKey);
    writeOption(L"Reg.Split", reg.splitWidthDip());
    writeOption(L"Reg.Col0", reg.col0WidthDip());
    writeOption(L"Reg.Col1", reg.col1WidthDip());
    const Str rPath = reg.currentNode() ? reg.currentFullPath() : reg.savedPath;
    if (!rPath.empty()) writeOptionStr(L"Reg.Path", rPath);
}

void Window::initAnimationTimer() {
    QueryPerformanceFrequency(&anim.qpcFreq);
    QueryPerformanceCounter(&anim.lastTick);
    updateRefreshPeriod();
    if (!anim.frameTimer) {
        anim.frameTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                                 TIMER_ALL_ACCESS);
    }
}

void Window::shutdownAnimationTimer() {
    stopAnimation();
    if (anim.frameTimer) {
        CloseHandle(anim.frameTimer);
        anim.frameTimer = nullptr;
    }
}

void Window::updateRefreshPeriod() {
    DWM_TIMING_INFO ti{};
    ti.cbSize = sizeof(ti);
    if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &ti)) && ti.rateRefresh.uiNumerator &&
        ti.rateRefresh.uiDenominator) {
        double hz = double(ti.rateRefresh.uiNumerator) / double(ti.rateRefresh.uiDenominator);
        hz = std::clamp(hz, 60.0, 240.0);
        anim.framePeriod = 1.0 / hz;
    } else {
        anim.framePeriod = 1.0 / 60.0;
    }
}

void Window::armFrameTimer() {
    if (!anim.frameTimer) return;
    LARGE_INTEGER due{};
    const LONGLONG ticks100ns = std::max<LONGLONG>(10000, LONGLONG(std::llround(anim.framePeriod * 1e7)));
    due.QuadPart = -ticks100ns;
    SetWaitableTimer(anim.frameTimer, &due, 0, nullptr, nullptr, FALSE);
}

void Window::kickAnimation() {
    if (!hwnd || IsIconic(hwnd)) return;
    if (!anim.running) {
        anim.running = true;
        QueryPerformanceCounter(&anim.lastTick);
        if (anim.frameTimer)
            armFrameTimer();
        else
            SetTimer(hwnd, fallbackTimerId, std::max(4u, UINT(std::lround(anim.framePeriod * 1000.0))), nullptr);
    }
}

void Window::stopAnimation() {
    if (!anim.running) return;
    anim.running = false;
    if (anim.frameTimer) CancelWaitableTimer(anim.frameTimer);
    if (hwnd) {
        KillTimer(hwnd, fallbackTimerId);
        KillTimer(hwnd, modalAnimTimerId);
    }
}

void Window::syncScrollSpringsToLayout() {
    if (page() == Settings) {
        anim.settingsY.snap(double(settingsScroll));
    } else if (grid()) {
        auto& l = table.layout();
        anim.scrollY.snap(double(l.scroll));
        anim.scrollX.snap(double(l.x));
    }
}

void Window::beginColumnDrag(int colIndex, POINT pt) {
    auto& l = table.layout();
    if (colIndex < 0 || colIndex >= int(l.columns.size())) return;
    geometry();
    int visIdx = -1;
    for (int i = 0; i < int(bands.size()); ++i) {
        if (bands[i].index == colIndex) {
            visIdx = i;
            break;
        }
    }
    if (visIdx < 0) return;

    anim.colAnimIndex = -1;
    anim.colAnimPage = -1;

    colDrag = {};
    colDrag.active = true;
    colDrag.colIndex = colIndex;
    colDrag.visIndex = visIdx;
    colDrag.frozenScrollX = l.x;
    colDrag.viewportWidth = std::max(0, right - side);
    colDrag.colLeftX = bands[visIdx].x;
    const int edgeX = bands[visIdx].x + bands[visIdx].width;
    colDrag.edgeOffset = pt.x - edgeX;
    for (const auto& b : bands) {
        colDrag.visCols.push_back(b.index);
        colDrag.startWidths.push_back(b.width);
        colDrag.baseWidths.push_back(px(l.columns[b.index].width));
        colDrag.curWidths.push_back(b.width);
    }
    anim.scrollX.snap(double(colDrag.frozenScrollX));
    drag = ResizeCol + colIndex;
    if (hwnd) SetCapture(hwnd);
}

void Window::updateColumnDrag(POINT pt) {
    if (!colDrag.active) return;
    const int k = colDrag.visIndex;
    const int m = int(colDrag.curWidths.size());
    if (k < 0 || k >= m) return;

    const int minW = px(45), maxW = px(2000);
    const int desiredEdge = pt.x - colDrag.edgeOffset;
    int newW = std::clamp(desiredEdge - colDrag.colLeftX, minW, maxW);

    int leftSum = 0;
    for (int i = 0; i < k; ++i) {
        colDrag.curWidths[i] = colDrag.startWidths[i];
        leftSum += colDrag.curWidths[i];
    }

    if (k == m - 1) {
        const int floorW = colDrag.frozenScrollX == 0 ? std::max(minW, colDrag.viewportWidth - leftSum) : minW;
        colDrag.curWidths[k] = std::clamp(std::max(newW, floorW), minW, maxW);
        return;
    }

    colDrag.curWidths[k] = newW;
    const int delta = newW - colDrag.startWidths[k];

    // Start right-side columns at their initial widths, then absorb/distribute spare smoothly
    // so column k's right edge remains strictly 1:1 locked to the pointer.
    int rightExtraTotal = 0;
    int rightStartTotal = 0;
    for (int i = k + 1; i < m; ++i) {
        colDrag.curWidths[i] = colDrag.startWidths[i];
        rightStartTotal += colDrag.startWidths[i];
        rightExtraTotal += std::max(0, colDrag.startWidths[i] - colDrag.baseWidths[i]);
    }

    if (delta > 0 && rightExtraTotal > 0) {
        // First reclaim excess spare width previously distributed to columns on the right.
        const int take = std::min(delta, rightExtraTotal);
        int prefixExtra = 0;
        for (int i = k + 1; i < m; ++i) {
            const int ex = std::max(0, colDrag.startWidths[i] - colDrag.baseWidths[i]);
            if (ex <= 0) continue;
            const int cut = MulDiv(take, prefixExtra + ex, rightExtraTotal) - MulDiv(take, prefixExtra, rightExtraTotal);
            colDrag.curWidths[i] -= cut;
            prefixExtra += ex;
        }
    } else if (delta < 0) {
        // If shrinking column k would leave a gap at the right edge of the viewport,
        // expand only columns to the right of k so columns 0..k stay rock-solid.
        const int sumAll = leftSum + newW + rightStartTotal;
        const int gap = colDrag.viewportWidth - sumAll;
        if (gap > 0 && rightStartTotal > 0) {
            int prefixW = 0;
            for (int i = k + 1; i < m; ++i) {
                const int sw = colDrag.startWidths[i];
                const int add = MulDiv(gap, prefixW + sw, rightStartTotal) - MulDiv(gap, prefixW, rightStartTotal);
                colDrag.curWidths[i] += add;
                prefixW += sw;
            }
        }
    }
}

void Window::endColumnDrag() {
    if (!colDrag.active) return;
    auto& l = table.layout();
    int prevTotal = 0;
    for (size_t j = 0; j < colDrag.visCols.size(); ++j) {
        prevTotal += colDrag.curWidths[j];
        const int idx = colDrag.visCols[j];
        if (idx >= 0 && idx < int(l.columns.size())) {
            l.columns[idx].width = std::clamp(dip(colDrag.curWidths[j]), 45, 2000);
        }
    }
    // Compensate sub-dip rounding at non-100% DPI so releasing the divider never introduces a 1px spare jump.
    if (!colDrag.visCols.empty() && prevTotal >= colDrag.viewportWidth) {
        int newTotal = 0;
        for (int idx : colDrag.visCols)
            if (idx >= 0 && idx < int(l.columns.size())) newTotal += px(l.columns[idx].width);
        if (newTotal < colDrag.viewportWidth) {
            const int lastIdx = colDrag.visCols.back();
            const int deficitDip = std::max(1, dip(colDrag.viewportWidth - newTotal + int(dpi / 96)));
            l.columns[lastIdx].width = std::clamp(l.columns[lastIdx].width + deficitDip, 45, 2000);
        }
    }
    const int prevScrollX = colDrag.frozenScrollX;
    colDrag.active = false;
    colDrag.visCols.clear();
    colDrag.startWidths.clear();
    colDrag.baseWidths.clear();
    colDrag.curWidths.clear();

    geometry();
    if (prevScrollX > xMax) {
        anim.scrollX.snap(double(prevScrollX));
        anim.scrollX.setTarget(double(xMax));
        l.x = std::clamp(prevScrollX, 0, std::max(prevScrollX, xMax));
        kickAnimation();
    } else {
        anim.scrollX.snap(double(l.x));
    }
    saveOptions();
}

bool Window::stepAnimation(double dt) {
    bool active = false;

    // 1. Theme color cross-fade
    if (anim.themeProgress < 1.f) {
        anim.themeProgress = std::min(1.f, anim.themeProgress + float(dt / 0.26));
        c = lerpPalette(anim.fromColors, anim.targetColors, easeOutCubic(anim.themeProgress));
        if (hwnd) {
            if (searchBrush) DeleteObject(searchBrush);
            searchBrush = CreateSolidBrush(c.edit);
            InvalidateRect(search, nullptr, TRUE);
            if (regPathEdit) InvalidateRect(regPathEdit, nullptr, TRUE);
        }
        if (anim.themeProgress < 1.f) active = true;
    }

    // 2. Sidebar expand/collapse spring
    if (anim.sideDip.initialized) {
        if (anim.sideDip.step(dt)) active = true;
        side = int(std::lround(anim.sideDip.value * double(dpi) / 96.0));
        anim.navTextAlpha = clamp01(float((anim.sideDip.value - 92.0) / 86.0));
        if (page() == Registry && regPathEdit && IsWindowVisible(regPathEdit)) {
            RECT rEdit = reg.pathEditRect(perfBounds(), dpi);
            if (!EqualRect(&rEdit, &lastRegPathMove)) {
                MoveWindow(regPathEdit, rEdit.left, rEdit.top, rEdit.right - rEdit.left, rEdit.bottom - rEdit.top, TRUE);
                lastRegPathMove = rEdit;
            }
        }
    }

    // 3. Navigation active pill indicator spring
    {
        const int cur = page();
        const double targetCenter =
            double((cur == Settings ? height - px(45) : titleH + px(43 + 37 * cur)) + px(17));
        const double targetH = double(px(16));
        if (!anim.navPillReady) {
            anim.navPillY.snap(targetCenter);
            anim.navPillH.snap(targetH);
            anim.navPillAlpha = 1.f;
            anim.navPillReady = true;
            anim.lastNavPage = cur;
        } else if (anim.lastNavPage != cur) {
            const bool jumpSettings = (anim.lastNavPage == Settings || cur == Settings);
            if (jumpSettings) {
                anim.navPillY.snap(targetCenter);
                anim.navPillH.snap(double(px(4)));
                anim.navPillH.setTarget(targetH);
                anim.navPillAlpha = 0.15f;
            } else {
                anim.navPillY.setTarget(targetCenter);
                anim.navPillH.setTarget(targetH);
            }
            anim.lastNavPage = cur;
        } else if (cur == Settings && std::abs(anim.navPillY.target - targetCenter) > 0.5) {
            anim.navPillY.snap(targetCenter);
        }
        if (anim.navPillY.step(dt)) active = true;
        if (anim.navPillH.step(dt)) active = true;
        if (approach(anim.navPillAlpha, 1.f, 16.f, dt)) active = true;
    }

    // 4. Fluent page entrance reveal
    if (anim.pageAnimating) {
        anim.pageProgress = std::min(1.f, anim.pageProgress + float(dt / 0.18));
        if (anim.pageProgress < 1.f)
            active = true;
        else
            anim.pageAnimating = false;
    }

    // 5. Double-click column auto-fit width animation
    if (anim.colAnimIndex >= 0 && anim.colAnimPage == page() && !colDrag.active) {
        auto& cols = table.layout().columns;
        if (anim.colAnimIndex < int(cols.size())) {
            const bool moving = anim.colAnimWidth.step(dt);
            cols[anim.colAnimIndex].width = std::clamp(int(std::lround(anim.colAnimWidth.value)), 45, 2000);
            if (moving)
                active = true;
            else {
                anim.colAnimIndex = -1;
                saveOptions();
            }
        } else {
            anim.colAnimIndex = -1;
        }
    }

    geometry();

    // 6. Smooth scroll springs (table Y/X & settings Y)
    if (page() == Settings) {
        if (drag != VertBar) {
            if (!anim.settingsY.initialized) anim.settingsY.snap(double(settingsScroll));
            anim.settingsY.target = std::clamp(anim.settingsY.target, 0.0, double(settingsMax));
            if (anim.settingsY.step(dt)) {
                settingsScroll = std::clamp(int(std::lround(anim.settingsY.value)), 0, settingsMax);
                active = true;
            } else {
                settingsScroll = std::clamp(int(std::lround(anim.settingsY.target)), 0, settingsMax);
            }
        }
    } else if (grid()) {
        auto& l = table.layout();
        if (drag != VertBar) {
            if (!anim.scrollY.initialized) anim.scrollY.snap(double(l.scroll));
            anim.scrollY.target = std::clamp(anim.scrollY.target, 0.0, double(scrollMax));
            if (anim.scrollY.step(dt)) {
                l.scroll = std::clamp(int(std::lround(anim.scrollY.value)), 0, scrollMax);
                active = true;
            } else {
                l.scroll = std::clamp(int(std::lround(anim.scrollY.target)), 0, scrollMax);
            }
        }
        if (drag != HorizBar && !colDrag.active) {
            if (!anim.scrollX.initialized) anim.scrollX.snap(double(l.x));
            anim.scrollX.target = std::clamp(anim.scrollX.target, 0.0, double(xMax));
            if (anim.scrollX.step(dt)) {
                l.x = std::clamp(int(std::lround(anim.scrollX.value)), 0, xMax);
                active = true;
            } else {
                l.x = std::clamp(int(std::lround(anim.scrollX.target)), 0, xMax);
            }
        }
    }

    // 7. Fluent scrollbar breathing (expand on hover / scroll / drag, slim down after idle)
    {
        if (anim.vBarActivity > 0.0) {
            anim.vBarActivity = std::max(0.0, anim.vBarActivity - dt);
            if (anim.vBarActivity > 0.0) active = true;
        }
        if (anim.hBarActivity > 0.0) {
            anim.hBarActivity = std::max(0.0, anim.hBarActivity - dt);
            if (anim.hBarActivity > 0.0) active = true;
        }
        const bool vHot = (drag == VertBar) || (mouse.x >= right - px(4) && mouse.x >= 0 && mouse.y >= titleH) ||
                          anim.vBarActivity > 0.0;
        const bool hHot =
            (drag == HorizBar) || (xMax > 0 && mouse.y >= bottom - px(4) && mouse.y >= 0 && mouse.x >= side) ||
            anim.hBarActivity > 0.0;
        if (approach(anim.vBarExpand, vHot ? 1.f : 0.f, vHot ? 18.f : 10.f, dt)) active = true;
        if (approach(anim.hBarExpand, hHot ? 1.f : 0.f, hHot ? 18.f : 10.f, dt)) active = true;
    }

    // 8. Search box center-out focus bar
    {
        const float focusTarget = (GetFocus() == search && (grid() || page() == Registry) && IsWindowVisible(search)) ? 1.f : 0.f;
        if (approach(anim.searchFocus, focusTarget, focusTarget > 0.5f ? 16.f : 14.f, dt)) active = true;
    }

    // 9. Table selection pill spring (in content coordinates so scrolling stays 100% locked) & hover row trail
    if (grid()) {
        const int sel = table.index();
        if (sel >= 0) {
            const double targetContentY = double(sel * rowH + px(4));
            if (!anim.rowSelReady || std::abs(anim.rowSelY.value - targetContentY) > double(rowH * 10)) {
                anim.rowSelY.snap(targetContentY);
                if (!anim.rowSelReady) anim.rowSelAlpha = 0.25f;
                anim.rowSelReady = true;
            } else {
                anim.rowSelY.setTarget(targetContentY);
            }
            if (anim.rowSelY.step(dt)) active = true;
            if (approach(anim.rowSelAlpha, 1.f, 18.f, dt)) active = true;
        } else {
            anim.rowSelReady = false;
            anim.rowSelAlpha = 0.f;
        }

        const int curHover = (!drag && mouse.x >= 0) ? rowAt(mouse) : -1;
        if (curHover >= 0) {
            bool found = false;
            for (auto& rf : anim.rowFades) {
                if (rf.row == curHover) {
                    found = true;
                    break;
                }
            }
            if (!found) anim.rowFades.push_back({curHover, 0.f});
        }
        const int rowCount = int(table.rows.size());
        for (size_t i = 0; i < anim.rowFades.size();) {
            auto& rf = anim.rowFades[i];
            if (rf.row < 0 || rf.row >= rowCount) {
                anim.rowFades.erase(anim.rowFades.begin() + i);
                continue;
            }
            const float target = (rf.row == curHover) ? 1.f : 0.f;
            if (approach(rf.alpha, target, target > 0.5f ? 26.f : 14.f, dt, 0.008f)) active = true;
            if (target == 0.f && rf.alpha <= 0.008f) {
                anim.rowFades.erase(anim.rowFades.begin() + i);
            } else {
                ++i;
            }
        }
    } else {
        anim.rowFades.clear();
        anim.rowSelReady = false;
    }

    // 10. All interactive control hover & press smooth transitions
    {
        const Hit h = (!drag && mouse.x >= 0) ? at(mouse) : Hit{};
        const int curHoverCmd = (h.cmd && h.enabled) ? h.cmd : 0;
        if (curHoverCmd) anim.hoverMap.try_emplace(curHoverCmd, 0.f);
        for (auto it = anim.hoverMap.begin(); it != anim.hoverMap.end();) {
            const float target = (it->first == curHoverCmd) ? 1.f : 0.f;
            if (approach(it->second, target, target > 0.5f ? 22.f : 13.f, dt, 0.006f)) active = true;
            if (target == 0.f && it->second <= 0.006f)
                it = anim.hoverMap.erase(it);
            else
                ++it;
        }
        if (pressed) anim.pressMap.try_emplace(pressed, 0.f);
        for (auto it = anim.pressMap.begin(); it != anim.pressMap.end();) {
            const float target = (it->first == pressed) ? 1.f : 0.f;
            if (approach(it->second, target, target > 0.5f ? 32.f : 18.f, dt, 0.006f)) active = true;
            if (target == 0.f && it->second <= 0.006f)
                it = anim.pressMap.erase(it);
            else
                ++it;
        }
    }

    // 11. Settings checkbox & Fluent toggle switch smooth animations
    if (page() == Settings) {
        const std::pair<int, bool> boxes[] = {
            {ToggleAutostart, integration.autostart}, {TogglePreferAdmin, options.preferAdmin},
            {ToggleReplaceTaskMgr, integration.replacedTaskMgr},
            {Topmost, options.top},                   {MinimizeOnUse, options.minOnUse},
            {HideOnMinimize, options.hide},           {PromptEco, options.promptEco},
            {Grouping, table.grouped},                {AllHistory, table.allHistory}};
        for (auto [cmd, on] : boxes) {
            const float target = on ? 1.f : 0.f;
            auto [it, inserted] = anim.checkMap.emplace(cmd, target);
            if (!inserted && approach(it->second, target, 20.f, dt, 0.006f)) active = true;
        }
    }

    // 12. Smooth heatmap transitions for visible resource cells
    if (hasResources(page()) && table.frame.snapshot && rowH > 0) {
        const auto& l = table.layout();
        const auto& snap = *table.frame.snapshot;
        const int first = std::max(0, l.scroll / rowH);
        const int last = std::min(int(table.rows.size()), (bottom - rowTop + l.scroll + rowH - 1) / rowH);
        if (anim.heatCache.size() > 600) anim.heatCache.clear();
        for (const auto& band : bands) {
            const Field f = l.columns[band.index].id;
            if (!resource(f)) continue;
            for (int i = first; i < last; ++i) {
                const auto& r = table.rows[i];
                if (r.kind == Section) continue;
                double v = r.value(f);
                if (f == Memory) v = snap.totalMemory ? 100.0 * v / snap.totalMemory : 0.0;
                if (f == Disk) v = v * 100.0 / (100.0 * 1048576.0);
                if (f == Network) v = v / 125000.0;
                if (v < 0) continue;
                const float targetRatio = float((dark ? .14 : .105) + .57 * std::sqrt(std::min(1.0, v / 50.0)));
                const uint64_t hk = hashHeatKeyLocal(r.key, int(f));
                auto [it, inserted] = anim.heatCache.emplace(hk, targetRatio);
                if (!inserted && approach(it->second, targetRatio, 9.f, dt, 0.004f)) active = true;
            }
        }
    }

    // 13. Performance & Registry view sub-animations
    if (page() == Performance) {
        if (perf.step(dt, table.frame.hardware.get(), mouse, perfBounds(), dpi)) active = true;
    } else if (page() == Registry) {
        if (reg.step(dt, mouse, perfBounds(), dpi)) active = true;
    }

    return active;
}

void Window::tickAnimation() {
    if (!hwnd || IsIconic(hwnd)) {
        stopAnimation();
        return;
    }
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    double dt = anim.qpcFreq.QuadPart ? double(now.QuadPart - anim.lastTick.QuadPart) / double(anim.qpcFreq.QuadPart)
                                      : anim.framePeriod;
    anim.lastTick = now;
    dt = std::clamp(dt, 0.001, 0.05);

    const bool keepRunning = stepAnimation(dt);
    repaint();
    if (!keepRunning) stopAnimation();
}

Hit Window::at(POINT point) const {
    for (auto i = hits.rbegin(); i != hits.rend(); ++i)
        if (PtInRect(&i->rect, point)) return *i;
    return {};
}
int Window::rowAt(POINT point) const {
    if (!grid() || point.x <= side || point.y < rowTop || point.x >= right || point.y >= bottom || !rowH)
        return -1;
    int i = (point.y - rowTop + table.layouts[page()].scroll) / rowH;
    return i >= 0 && i < int(table.rows.size()) && table.rows[i].kind != Section ? i : -1;
}
Field Window::fieldAt(POINT point) const {
    if (!grid() || point.x <= side || point.x >= right) return FieldCount;
    const auto& cols = table.layouts[page()].columns;
    for (const auto& b : bands) {
        if (point.x >= b.x && point.x < b.x + b.width && b.index >= 0 && b.index < int(cols.size()))
            return cols[b.index].id;
    }
    return FieldCount;
}
bool Window::isBlockedPath(const Str& path) const {
    if (path.empty() || blockedExes.empty()) return false;
    return blockedExes.contains(normalizeExePath(path));
}
void Window::refreshBlockedApps() {
    blockedExes = queryBlockedExeSet();
}
void Window::syncRegPathBox() {
    if (!regPathEdit || page() != Registry) return;
    const Str path = reg.currentFullPath();
    if (path != lastRegPathText) {
        lastRegPathText = path;
        SetWindowTextW(regPathEdit, path.c_str());
    }
}
void Window::select(int i, bool ensure) {
    table.select(i);
    if (i >= 0 && i < int(table.rows.size()))
        NotifyWinEvent(EVENT_OBJECT_SELECTIONWITHIN, hwnd, OBJID_CLIENT, CHILDID_SELF);
    if (ensure && i >= 0) {
        auto& pos = table.layout().scroll;
        int target = pos;
        if (i * rowH < target) target = i * rowH;
        if ((i + 1) * rowH > target + bottom - rowTop) target = (i + 1) * rowH - (bottom - rowTop);
        target = std::clamp(target, 0, scrollMax);
        if (hwnd) {
            if (!anim.scrollY.initialized) anim.scrollY.snap(double(pos));
            anim.scrollY.setTarget(double(target));
            if (target != pos) anim.vBarActivity = 0.55;
            kickAnimation();
        } else {
            pos = target;
        }
    }
    if (hwnd) kickAnimation();
    repaint();
}
void Window::readSearch() {
    wchar_t buf[257];
    GetWindowTextW(search, buf, 257);
    table.filter = buf;
    if (page() == Registry) {
        reg.setFilter(table.filter);
        repaint();
        return;
    }
    table.layout().scroll = 0;
    table.layout().x = 0;
    anim.scrollY.snap(0.0);
    anim.scrollX.snap(0.0);
    table.rebuild();
    repaint();
}
void Window::configure() {
    monitor.configure(page(), options.rate, !hwnd || IsIconic(hwnd) != FALSE || !IsWindowVisible(hwnd));
}
void Window::saveOptions() {
    if (hwnd) options.save(table, perf, reg);
}
void Window::refreshIntegration() {
    integration = queryIntegrationStatus();
}
void Window::restoreFromTray() {
    if (!hwnd) return;
    if (!IsWindowVisible(hwnd)) ShowWindow(hwnd, SW_SHOW);
    if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
    setTray(false);
    SetForegroundWindow(hwnd);
    configure();
    monitor.refresh();
    anim.pageProgress = 0.25f;
    anim.pageAnimating = true;
    kickAnimation();
    repaint();
}
void Window::changePage(Page target) {
    if (page() == target) return;
    if (colDrag.active) endColumnDrag();
    if (perf.isDividerDragging()) perf.endDividerDrag();
    if (perf.isBarDragging()) perf.endBarDrag();
    if (reg.isDragging()) reg.endDrag();
    if (drag || pressed) {
        drag = pressed = 0;
        if (GetCapture() == hwnd) ReleaseCapture();
    }
    SetFocus(hwnd);
    if (!table.filter.empty()) SetWindowTextW(search, L"");
    table.page = target;
    if (target == Settings) refreshIntegration();
    if (target == Registry) {
        reg.ensureInitialized();
        reg.setFilter(L"");
        lastRegPathText.clear();
    }
    table.rebuild();
    anim.colAnimIndex = -1;
    anim.rowFades.clear();
    anim.rowSelReady = false;
    anim.heatCache.clear();
    anim.pageProgress = 0.f;
    anim.pageAnimating = hwnd != nullptr;
    if (target == Performance) perf.onThemeOrPageEnter();
    configure();
    layout();
    syncScrollSpringsToLayout();
    kickAnimation();
    NotifyWinEvent(EVENT_OBJECT_REORDER, hwnd, OBJID_CLIENT, CHILDID_SELF);
}
void Window::update() {
    if (modal || drag || pressed || sortingFrozen) {
        defer = true;
        return;
    }
    defer = false;
    Frame next = monitor.take();
    bool changed = next.catalog != table.frame.catalog || next.snapshot != table.frame.snapshot;
    const bool hwChanged = next.hardware != table.frame.hardware;
    if (!changed && !hwChanged && next.usage == table.frame.usage) return;
    if ((page() == Services || page() == Startups) && next.catalog == table.frame.catalog) {
        table.frame = std::move(next);
        return;
    }
    table.frame = std::move(next);
    if (hwChanged && table.frame.hardware) perf.onNewHardware(table.frame.hardware);
    table.rebuild();
    if (!IsIconic(hwnd) && page() != Settings) {
        if (hasResources(page()) || (page() == Performance && hwChanged)) kickAnimation();
        repaint();
    }
}
void Window::click(POINT pt, bool twice) {
    auto h = at(pt);
    SetFocus(hwnd);
    if (h.cmd && !h.enabled) return;
    if (h.cmd == HorizBar || h.cmd == VertBar) {
        drag = h.cmd;
        SetCapture(hwnd);
        auto& l = table.layout();
        if (drag == HorizBar) {
            dragStart = pt.x;
            dragRange = right - side - px(8) - (h.rect.right - h.rect.left);
            dragValue = l.x;
            anim.scrollX.snap(double(l.x));
            anim.hBarActivity = 0.55;
        } else {
            dragStart = pt.y;
            dragRange = (page() == Settings ? height - titleH - toolbarH - px(10) : bottom - rowTop - px(8)) -
                        (h.rect.bottom - h.rect.top);
            dragValue = page() == Settings ? settingsScroll : l.scroll;
            if (page() == Settings)
                anim.settingsY.snap(double(settingsScroll));
            else
                anim.scrollY.snap(double(l.scroll));
            anim.vBarActivity = 0.55;
        }
        kickAnimation();
    } else if (h.cmd >= ResizeCol && h.cmd < ColumnCmd) {
        int index = h.cmd - ResizeCol;
        auto& cols = table.layout().columns;
        if (index >= int(cols.size())) return;
        if (twice) {
            int w = 0;
            HDC dc = GetDC(hwnd);
            auto font = SelectObject(dc, regular);
            SIZE headSize{};
            const Str headLabel = cols[index].label;
            GetTextExtentPoint32W(dc, headLabel.c_str(), int(headLabel.size()), &headSize);
            w = std::max(w, dip(headSize.cx) + (hasResources(page()) && resource(cols[index].id) ? 28 : 24));
            for (auto& row : table.rows) {
                auto s = row.cell(cols[index].id);
                SIZE size{};
                GetTextExtentPoint32W(dc, s.c_str(), int(s.size()), &size);
                int pad = 24;
                if (cols[index].id == Name) {
                    pad = 16 + (hasResources(page()) ? 20 + row.indent * 19 : 0) + (page() != Services ? 23 : 0) + 12;
                }
                w = std::max(w, dip(size.cx) + pad);
            }
            SelectObject(dc, font);
            ReleaseDC(hwnd, dc);
            const int targetDip = std::clamp(w, 75, 960);
            int curDip = cols[index].width;
            for (const auto& b : bands) {
                if (b.index == index) {
                    curDip = dip(b.width);
                    break;
                }
            }
            // Freeze current visible widths so auto-fitting one column doesn't jump sibling columns.
            for (const auto& b : bands)
                if (b.index >= 0 && b.index < int(cols.size())) cols[b.index].width = std::clamp(dip(b.width), 45, 2000);
            if (hwnd) {
                anim.colAnimPage = page();
                anim.colAnimIndex = index;
                anim.colAnimWidth.snap(double(curDip));
                anim.colAnimWidth.setTarget(double(targetDip));
                kickAnimation();
            } else {
                cols[index].width = targetDip;
            }
            repaint();
            return;
        }
        beginColumnDrag(index, pt);
        kickAnimation();
    } else if (h.cmd) {
        pressed = h.cmd;
        SetCapture(hwnd);
        kickAnimation();
    } else if (page() == Performance && table.frame.hardware && pt.x > side && pt.y >= headerTop) {
        RECT pb = perfBounds();
        if (perf.beginDividerDrag(pt, pb, dpi, twice)) {
            if (perf.isDividerDragging()) {
                drag = PerfDivider;
                SetCapture(hwnd);
            } else {
                saveOptions();
            }
            kickAnimation();
            repaint();
            return;
        }
        if (perf.beginBarDrag(pt, *table.frame.hardware)) {
            drag = PerfBar;
            SetCapture(hwnd);
            kickAnimation();
            repaint();
            return;
        }
        if (!perf.click(pt, *table.frame.hardware) && twice)
            doCommand(Summary);
        else {
            saveOptions();
            kickAnimation();
        }
    } else if (page() == Registry && pt.x > side && pt.y >= titleH + toolbarH) {
        bool startedDrag = false, wantBookmarks = false, wantJumpPath = false, wantRefresh = false;
        if (reg.click(hwnd, pt, perfBounds(), dpi, twice, startedDrag, wantBookmarks, wantJumpPath, wantRefresh)) {
            if (startedDrag) {
                drag = RegDrag;
                SetCapture(hwnd);
            }
            if (wantBookmarks) {
                popup(RegBookmark, pt);
            } else if (wantJumpPath && regPathEdit) {
                Str path(GetWindowTextLengthW(regPathEdit) + 1, L'\0');
                path.resize(GetWindowTextW(regPathEdit, path.data(), int(path.size())));
                reg.navigateTo(path);
            }
            syncRegPathBox();
            if (!startedDrag) saveOptions();
            kickAnimation();
            repaint();
            return;
        }
    } else if (grid()) {
        if (pt.x >= right && pt.y >= rowTop) {
            auto& l = table.layout();
            const int delta = (pt.y < height / 2 ? -1 : 1) * (bottom - rowTop);
            if (hwnd) {
                if (!anim.scrollY.initialized) anim.scrollY.snap(double(l.scroll));
                anim.scrollY.setTarget(std::clamp(anim.scrollY.target + delta, 0.0, double(scrollMax)));
                anim.vBarActivity = 0.6;
                kickAnimation();
            } else {
                l.scroll += delta;
            }
            repaint();
            return;
        }
        if (pt.y >= bottom) {
            auto& l = table.layout();
            const int delta = (pt.x < (width + side) / 2 ? -1 : 1) * px(210);
            if (hwnd) {
                if (!anim.scrollX.initialized) anim.scrollX.snap(double(l.x));
                anim.scrollX.setTarget(std::clamp(anim.scrollX.target + delta, 0.0, double(xMax)));
                anim.hBarActivity = 0.6;
                kickAnimation();
            } else {
                l.x += delta;
            }
            repaint();
            return;
        }
        auto i = rowAt(pt);
        select(i, false);
        if (i >= 0) {
            auto& r = table.rows[i];
            if (r.count && (twice || pt.x - side + table.layout().x < px(32)))
                doCommand(Toggle);
            else if (twice && r.process && r.process->window)
                doCommand(SwitchTo);
            else if (twice && r.service && r.service->pid)
                doCommand(DetailsOf);
            else if (twice && !r.path().empty())
                doCommand(Properties);
        }
    }
    repaint();
}
void Window::move(POINT point) {
    const auto was = mouse;
    mouse = point;
    if (!tracking) {
        TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, hwnd};
        TrackMouseEvent(&t);
        tracking = true;
    }
    auto& l = table.layout();
    if (drag == VertBar) {
        auto shift =
            MulDiv(point.y - dragStart, page() == Settings ? settingsMax : scrollMax, std::max(1, dragRange));
        if (page() == Settings) {
            settingsScroll = std::clamp(dragValue + shift, 0, settingsMax);
            anim.settingsY.snap(double(settingsScroll));
        } else {
            l.scroll = std::clamp(dragValue + shift, 0, scrollMax);
            anim.scrollY.snap(double(l.scroll));
        }
        anim.vBarActivity = 0.55;
        repaint();
        return;
    }
    if (drag == HorizBar) {
        l.x = std::clamp(dragValue + MulDiv(point.x - dragStart, xMax, std::max(1, dragRange)), 0, xMax);
        anim.scrollX.snap(double(l.x));
        anim.hBarActivity = 0.55;
        repaint();
        return;
    }
    if (colDrag.active) {
        updateColumnDrag(point);
        repaint();
        return;
    }
    if (drag == PerfDivider && perf.isDividerDragging()) {
        perf.updateDividerDrag(point, perfBounds(), dpi);
        repaint();
        return;
    }
    if (drag == PerfBar && perf.isBarDragging() && table.frame.hardware) {
        perf.updateBarDrag(point, *table.frame.hardware);
        repaint();
        return;
    }
    if (drag == RegDrag && reg.isDragging()) {
        reg.dragMove(point, perfBounds(), dpi);
        repaint();
        return;
    }

    const int oldCmd = at(was).cmd, newCmd = at(mouse).cmd;
    const bool edgeChanged = ((was.x >= right - px(4)) != (point.x >= right - px(4))) ||
                             ((was.y >= bottom - px(4)) != (point.y >= bottom - px(4)));
    if (oldCmd != newCmd || edgeChanged) {
        kickAnimation();
        repaint();
        return;
    }
    if (grid()) {
        const int old = rowAt(was), now = rowAt(point);
        if (old != now) {
            kickAnimation();
            repaint();
        }
        return;
    }
    if (page() == Performance) {
        const RECT pb = perfBounds();
        const int divX = perf.dividerX(pb, dpi);
        if (point.x <= divX + px(14) || was.x <= divX + px(14)) {
            kickAnimation();
            repaint();
        }
        return;
    }
    if (page() == Registry) {
        kickAnimation();
        repaint();
        return;
    }
    if (page() == Settings && (std::abs(point.x - was.x) >= px(2) || std::abs(point.y - was.y) >= px(2))) {
        kickAnimation();
        repaint();
    }
}
void Window::wheel(int delta, bool horizontal) {
    // Support both discrete mouse wheel detents (120) and smooth precision touchpads (fractional delta).
    const double steps = double(delta) / double(WHEEL_DELTA);
    if (std::abs(steps) < 1e-4) return;
    auto& l = table.layout();
    geometry();
    if (page() == Settings) {
        if (!anim.settingsY.initialized) anim.settingsY.snap(double(settingsScroll));
        anim.settingsY.setTarget(std::clamp(anim.settingsY.target - steps * double(px(92)), 0.0, double(settingsMax)));
        anim.vBarActivity = 0.65;
        kickAnimation();
    } else if (page() == Performance) {
        if (table.frame.hardware) {
            perf.wheel(steps, *table.frame.hardware);
            kickAnimation();
        }
    } else if (page() == Registry) {
        reg.wheel(mouse, steps, perfBounds(), dpi);
        kickAnimation();
    } else if (horizontal || held(VK_SHIFT)) {
        if (!anim.scrollX.initialized) anim.scrollX.snap(double(l.x));
        anim.scrollX.setTarget(std::clamp(anim.scrollX.target - steps * double(px(120)), 0.0, double(xMax)));
        anim.hBarActivity = 0.65;
        kickAnimation();
    } else {
        if (!anim.scrollY.initialized) anim.scrollY.snap(double(l.scroll));
        anim.scrollY.setTarget(std::clamp(anim.scrollY.target - steps * double(rowH * 3), 0.0, double(scrollMax)));
        anim.vBarActivity = 0.65;
        kickAnimation();
    }
    repaint();
}
void Window::key(int key) {
    const bool ctrl = held(VK_CONTROL), alt = held(VK_MENU);
    if (key == VK_CONTROL) {
        sortingFrozen = true;
        return;
    }
    if (key == VK_F5) {
        doCommand(Refresh);
        return;
    }
    if ((key == 'F' && ctrl) || key == VK_F3) {
        doCommand(SearchBox);
        return;
    }
    if (key == 'N' && (ctrl || alt)) {
        doCommand(RunNew);
        return;
    }
    if (key == 'C' && ctrl) {
        doCommand(Copy);
        return;
    }
    if (key == VK_TAB && ctrl) {
        changePage(Page((page() + (held(VK_SHIFT) ? PageCount - 1 : 1)) % PageCount));
        return;
    }
    if (key >= '1' && key <= '0' + PageCount && (alt || ctrl)) {
        changePage(Page(key - '1'));
        return;
    }
    if (key == VK_ESCAPE) {
        if (colDrag.active) {
            colDrag.curWidths = colDrag.startWidths;
            endColumnDrag();
            drag = 0;
            if (GetCapture() == hwnd) ReleaseCapture();
            repaint();
            return;
        }
        if (!table.filter.empty())
            SetWindowTextW(search, L"");
        else if (page() == Performance && perf.summary)
            doCommand(Summary);
        else
            select(-1);
        return;
    }
    if (page() == Performance) {
        if (table.frame.hardware && (key == VK_UP || key == VK_DOWN)) {
            perf.select(perf.selected + (key == VK_UP ? -1 : 1), *table.frame.hardware);
            saveOptions();
            kickAnimation();
        }
        if (key == VK_RETURN) doCommand(Summary);
        repaint();
        return;
    }
    if (page() == Settings) {
        if (key == VK_DOWN || key == VK_UP) wheel(key == VK_DOWN ? -120 : 120, false);
        return;
    }
    if (page() == Registry) {
        if (key == VK_TAB && regPathEdit) {
            SetFocus(regPathEdit);
            SendMessageW(regPathEdit, EM_SETSEL, 0, -1);
            return;
        }
        if (reg.key(hwnd, key)) {
            syncRegPathBox();
            kickAnimation();
            repaint();
        }
        return;
    }
    if (key == VK_TAB) {
        doCommand(SearchBox);
        return;
    }
    int count = int(table.rows.size());
    if (!count) return;
    int i = table.index();
    auto row = table.selected();
    if (key == VK_UP || key == VK_DOWN || key == VK_HOME || key == VK_END || key == VK_PRIOR || key == VK_NEXT) {
        int direction = key == VK_DOWN || key == VK_HOME || key == VK_NEXT ? 1 : -1;
        int stride = (key == VK_NEXT || key == VK_PRIOR) ? std::max(1, (bottom - rowTop) / rowH) : 1;
        if (key == VK_HOME)
            i = 0;
        else if (key == VK_END)
            i = count - 1;
        else
            i = std::clamp(i + direction * stride, 0, count - 1);
        while (i >= 0 && i < count && table.rows[i].kind == Section)
            i += direction;
        if (i >= 0 && i < count) select(i);
    } else if (row) {
        if (key == VK_DELETE)
            doCommand(EndTask);
        else if (key == VK_RETURN && alt)
            doCommand(Properties);
        else if (key == VK_RETURN)
            doCommand(row->count                             ? Toggle
                      : row->service                         ? DetailsOf
                      : row->process && row->process->window ? SwitchTo
                                                             : Properties);
        else if (key == VK_LEFT || key == VK_RIGHT) {
            if (row->count && row->expanded == (key == VK_LEFT))
                doCommand(Toggle);
            else {
                auto& l = table.layout();
                const int shift = px(key == VK_LEFT ? -90 : 90);
                if (!anim.scrollX.initialized) anim.scrollX.snap(double(l.x));
                anim.scrollX.setTarget(std::clamp(anim.scrollX.target + shift, 0.0, double(xMax)));
                anim.hBarActivity = 0.55;
                kickAnimation();
                repaint();
            }
        }
    }
}
void Window::setTray(bool show) {
    if (tray == show) return;
    NOTIFYICONDATAW icon{sizeof(icon)};
    icon.hWnd = hwnd;
    icon.uID = 1;
    icon.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    icon.uCallbackMessage = TrayMessage;
    icon.hIcon = appIcon;
    wcscpy_s(icon.szTip, L"YuoTaskManager");
    if (Shell_NotifyIconW(show ? NIM_ADD : NIM_DELETE, &icon) || !show) tray = show;
}
LRESULT Window::message(UINT msg, WPARAM wp, LPARAM lp) {
    static UINT taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    if (msg == taskbarCreated && tray) {
        tray = false;
        setTray(true);
        if (!tray) ShowWindow(hwnd, SW_RESTORE);
        return 0;
    }
    switch (msg) {
    case WM_APP + 4:
        if (!modal && !drag && !pressed && wp < PageCount && !lp && IsWindowEnabled(hwnd)) changePage(Page(wp));
        return 0;
    case ActivateMessage:
        restoreFromTray();
        return 0;
    case CloseForUpgradeMessage:
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
        return 0;
    case WM_GETOBJECT:
        if (LONG(lp) == OBJID_CLIENT && search) return accessibleWindow(*this, wp, lp);
        break;
    case WM_CREATE: {
        ChangeWindowMessageFilterEx(hwnd, ActivateMessage, MSGFLT_ALLOW, nullptr);
        ChangeWindowMessageFilterEx(hwnd, CloseForUpgradeMessage, MSGFLT_ALLOW, nullptr);
        dpi = GetDpiForWindow(hwnd);
        search = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_TABSTOP | ES_AUTOHSCROLL, 0, 0, 0, 0, hwnd,
                                 HMENU(INT_PTR(searchId)), GetModuleHandleW(nullptr), nullptr);
        if (!search) return -1;
        SendMessageW(search, EM_SETLIMITTEXT, 256, 0);
        SendMessageW(search, EM_SETCUEBANNER, TRUE, LPARAM(searchPrompt));
        SetWindowSubclass(search, editProc, 1, DWORD_PTR(this));
        regPathEdit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_TABSTOP | ES_AUTOHSCROLL, 0, 0, 0, 0, hwnd,
                                      HMENU(INT_PTR(regPathId)), GetModuleHandleW(nullptr), nullptr);
        if (regPathEdit) {
            SendMessageW(regPathEdit, EM_SETLIMITTEXT, 2048, 0);
            SendMessageW(regPathEdit, EM_SETCUEBANNER, TRUE, LPARAM(L"输入注册表路径并回车跳转，例如 HKCU\\Software"));
            SetWindowSubclass(regPathEdit, regPathEditProc, 2, DWORD_PTR(this));
        }
        fonts(true);
        style();
        layout();
        MARGINS margins{0, 0, 1, 0};
        DwmExtendFrameIntoClientArea(hwnd, &margins);
        return 0;
    }
    case WM_NCCALCSIZE:
        if (wp) {
            if (IsZoomed(hwnd)) {
                auto info = reinterpret_cast<NCCALCSIZE_PARAMS*>(lp);
                MONITORINFO mon{sizeof(mon)};
                if (GetMonitorInfoW(MonitorFromRect(&info->rgrc[0], MONITOR_DEFAULTTONEAREST), &mon))
                    info->rgrc[0] = mon.rcWork;
            }
            return 0;
        }
        break;
    case WM_GETMINMAXINFO: {
        auto m = reinterpret_cast<MINMAXINFO*>(lp);
        m->ptMinTrackSize = {px(730), px(475)};
        return 0;
    }
    case WM_NCHITTEST: {
        POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        ScreenToClient(hwnd, &pt);
        if (!IsZoomed(hwnd)) {
            int edge = px(4);
            bool left = pt.x < edge, rightEdge = pt.x >= width - edge, top = pt.y < edge,
                 bottomEdge = pt.y >= height - edge;
            if (top) return left ? HTTOPLEFT : rightEdge ? HTTOPRIGHT : HTTOP;
            if (bottomEdge) return left ? HTBOTTOMLEFT : rightEdge ? HTBOTTOMRIGHT : HTBOTTOM;
            if (left) return HTLEFT;
            if (rightEdge) return HTRIGHT;
        }
        if (pt.y < titleH && pt.x < width - px(138) && (!(grid() || page() == Registry) || !PtInRect(&searchBox, pt)))
            return pt.x < px(39) ? HTSYSMENU : HTCAPTION;
        return HTCLIENT;
    }
    case WM_SIZE:
        if (wp == SIZE_MINIMIZED) {
            stopAnimation();
            if (options.hide) {
                setTray(true);
                if (tray) ShowWindow(hwnd, SW_HIDE);
            }
            releaseBuffer();
        } else if (search) {
            setTray(false);
            layout();
            if (wp == SIZE_RESTORED && width >= px(700)) {
                options.width = dip(width);
                options.height = dip(height);
            }
        }
        configure();
        return 0;
    case WM_ENTERSIZEMOVE:
        if (anim.running) SetTimer(hwnd, modalAnimTimerId, 12, nullptr);
        return 0;
    case WM_EXITSIZEMOVE:
        KillTimer(hwnd, modalAnimTimerId);
        updateRefreshPeriod();
        saveOptions();
        return 0;
    case WM_DISPLAYCHANGE:
        updateRefreshPeriod();
        break;
    case WM_DPICHANGED: {
        dpi = HIWORD(wp);
        updateRefreshPeriod();
        anim.navPillReady = false;
        anim.rowSelReady = false;
        fonts(true);
        auto r = reinterpret_cast<RECT*>(lp);
        SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        lastSearchMove = {};
        lastRegPathMove = {};
        layout();
        return 0;
    }
    case WM_SETTINGCHANGE:
        if (search) style();
        break;
    case WM_CTLCOLOREDIT:
        if (HWND(lp) == search || (regPathEdit && HWND(lp) == regPathEdit)) {
            SetTextColor(HDC(wp), c.fg);
            SetBkColor(HDC(wp), c.edit);
            return LRESULT(searchBrush);
        }
        break;
    case WM_COMMAND:
        if (LOWORD(wp) == searchId) {
            if (HIWORD(wp) == EN_CHANGE) readSearch();
            if (HIWORD(wp) == EN_SETFOCUS || HIWORD(wp) == EN_KILLFOCUS) {
                kickAnimation();
                repaint();
            }
        }
        return 0;
    case WM_TIMER:
        if (wp == fallbackTimerId || wp == modalAnimTimerId) {
            tickAnimation();
            return 0;
        }
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        paint();
        return 0;
    case WM_MOUSEMOVE:
        move({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
        return 0;
    case WM_MOUSELEAVE:
        tracking = false;
        mouse = {-1, -1};
        kickAnimation();
        repaint();
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            auto cmd = drag ? drag : at(mouse).cmd;
            bool resizeCursor = (cmd >= ResizeCol && cmd < ColumnCmd) || cmd == PerfDivider;
            if (!resizeCursor && page() == Performance && !drag && perf.overDivider(mouse, perfBounds(), dpi))
                resizeCursor = true;
            if (!resizeCursor && page() == Registry && !drag && reg.overAnyDivider(mouse, perfBounds(), dpi))
                resizeCursor = true;
            SetCursor(LoadCursorW(nullptr, resizeCursor ? IDC_SIZEWE : busy ? IDC_APPSTARTING : IDC_ARROW));
            return TRUE;
        }
        break;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        click({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}, msg == WM_LBUTTONDBLCLK);
        return 0;
    case WM_LBUTTONUP: {
        int cmd = pressed;
        auto h = at({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
        if (colDrag.active) endColumnDrag();
        if (perf.isDividerDragging()) {
            perf.endDividerDrag();
            saveOptions();
        }
        if (perf.isBarDragging()) perf.endBarDrag();
        if (reg.isDragging()) {
            reg.endDrag();
            saveOptions();
        }
        pressed = drag = 0;
        ++modal;
        if (GetCapture() == hwnd) ReleaseCapture();
        if (cmd && cmd == h.cmd && h.enabled) doCommand(cmd);
        --modal;
        kickAnimation();
        repaint();
        if (!modal && defer) update();
        return 0;
    }
    case WM_CAPTURECHANGED:
        if (colDrag.active) endColumnDrag();
        if (perf.isDividerDragging()) {
            perf.endDividerDrag();
            saveOptions();
        }
        if (perf.isBarDragging()) perf.endBarDrag();
        if (reg.isDragging()) {
            reg.endDrag();
            saveOptions();
        }
        drag = pressed = 0;
        kickAnimation();
        repaint();
        if (!modal && defer) update();
        return 0;
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
        wheel(GET_WHEEL_DELTA_WPARAM(wp) * (msg == WM_MOUSEHWHEEL ? -1 : 1), msg == WM_MOUSEHWHEEL);
        return 0;
    case WM_CONTEXTMENU: {
        if (HWND(wp) == search || (regPathEdit && HWND(wp) == regPathEdit)) break;
        POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        contextField = FieldCount;
        regContextPane = 0;
        if (pt.x == -1 && pt.y == -1) {
            pt.x = side + px(90);
            pt.y = rowTop + px(16);
            if (table.index() >= 0) pt.y += table.index() * rowH - table.layout().scroll;
        } else {
            ScreenToClient(hwnd, &pt);
            if (grid() && pt.y >= rowTop) {
                contextField = fieldAt(pt);
                select(rowAt(pt), false);
            } else if (page() == Registry && pt.x >= side && pt.y >= titleH + toolbarH) {
                regContextPane = reg.contextPaneAt(pt, perfBounds(), dpi);
                syncRegPathBox();
                repaint();
            }
        }
        if (pt.x >= side && pt.y >= titleH)
            popup(grid() && pt.y >= headerTop && pt.y < rowTop ? Header : pt.y < headerTop ? More : 0, pt);
        return 0;
    }
    case WM_KEYDOWN:
        key(int(wp));
        return 0;
    case WM_SYSKEYDOWN:
        if ((wp >= '1' && wp <= '0' + PageCount) || wp == VK_RETURN || wp == 'N') {
            key(int(wp));
            return 0;
        }
        break;
    case WM_KEYUP:
        if (wp == VK_CONTROL) {
            sortingFrozen = false;
            if (defer) update();
        }
        break;
    case WM_KILLFOCUS:
        sortingFrozen = false;
        if (defer) update();
        break;
    case DataReady:
        update();
        return 0;
    case JobDone: {
        if (!busy || !job.joinable()) return 0;
        job.join();
        busy = false;
        monitor.refresh();
        repaint();
        ++modal;
        if (result.error)
            showError(hwnd, result.detail, result.error);
        else if (result.detail.starts_with(L"进程 "))
            TaskDialog(hwnd, nullptr, L"分析等待链", L"分析等待链", result.detail.c_str(), TDCBF_OK_BUTTON,
                       TD_INFORMATION_ICON, nullptr);
        --modal;
        if (defer) update();
        return 0;
    }
    case TrayMessage:
        if (lp == WM_LBUTTONUP || lp == WM_LBUTTONDBLCLK) {
            restoreFromTray();
        } else if (lp == WM_RBUTTONUP) {
            POINT point;
            GetCursorPos(&point);
            ScreenToClient(hwnd, &point);
            SetForegroundWindow(hwnd);
            popup(Exit, point);
        }
        return 0;
    case WM_CLOSE:
        if (colDrag.active) endColumnDrag();
        saveOptions();
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        shutdownAnimationTimer();
        monitor.stop();
        accessibleClosed(*this);
        search = nullptr;
        regPathEdit = nullptr;
        setTray(false);
        releaseBuffer();
        fonts(false);
        if (searchBrush) DeleteObject(searchBrush);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
LRESULT CALLBACK Window::proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto app = reinterpret_cast<Window*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (m == WM_NCCREATE) {
        app = static_cast<Window*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
        app->hwnd = h;
        SetWindowLongPtrW(h, GWLP_USERDATA, LONG_PTR(app));
    }
    return app ? app->message(m, w, l) : DefWindowProcW(h, m, w, l);
}
int Window::run(HINSTANCE inst, int show, bool startInTray) {
    startHidden = startInTray;
    options.read(table, perf, reg);
    refreshIntegration();
    refreshBlockedApps();
    table.page = Page(options.initial);
    dpi = GetDpiForSystem();
    {
        HANDLE token = nullptr;
        if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
            TOKEN_ELEVATION level{};
            DWORD bytes = 0;
            elevated =
                GetTokenInformation(token, TokenElevation, &level, sizeof(level), &bytes) && level.TokenIsElevated;
            CloseHandle(token);
        }
    }
    // If running elevated with remembered admin mode + autostart enabled, silently ensure elevated logon task.
    if (elevated && options.preferAdmin && integration.autostart && !hasElevatedAutostartTask()) {
        syncAutostartElevation(nullptr, true);
        refreshIntegration();
    }
    appIcon = LoadIconW(inst, MAKEINTRESOURCEW(101));
    WNDCLASSEXW wc{sizeof(wc)};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = proc;
    wc.hInstance = inst;
    wc.hIcon = appIcon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = AppWindowClass;
    wc.hIconSm = appIcon;
    if (!RegisterClassExW(&wc)) return 1;
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int w = std::min(px(options.width), int(work.right - work.left) - px(24)),
        h = std::min(px(options.height), int(work.bottom - work.top) - px(24));
    int x = work.left + (work.right - work.left - w) / 2, y = work.top + (work.bottom - work.top - h) / 2;
    if (!CreateWindowExW(options.top ? WS_EX_TOPMOST : 0, AppWindowClass, L"YuoTaskManager",
                         WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, x, y, w, h, nullptr, nullptr, inst, this))
        return 2;
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    initAnimationTimer();
    monitor.start(hwnd, page(), options.rate);
    if (startHidden) {
        setTray(true);
        ShowWindow(hwnd, SW_HIDE);
        configure();
    } else {
        ShowWindow(hwnd, show);
        UpdateWindow(hwnd);
    }

    auto dispatch = [&](MSG& msg) {
        if (msg.hwnd == search && msg.message == WM_KEYDOWN &&
            (msg.wParam == VK_F5 ||
             (held(VK_CONTROL) && (msg.wParam == VK_TAB || msg.wParam == 'N' || msg.wParam == 'F' ||
                                   (msg.wParam >= '1' && msg.wParam <= '0' + PageCount))))) {
            key(int(msg.wParam));
            return;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    };

    MSG msg{};
    for (;;) {
        if (anim.running && anim.frameTimer) {
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) goto quit;
                dispatch(msg);
            }
            if (!anim.running) continue;
            const DWORD wait = MsgWaitForMultipleObjects(1, &anim.frameTimer, FALSE, INFINITE, QS_ALLINPUT);
            if (wait == WAIT_OBJECT_0) {
                tickAnimation();
                if (anim.running) armFrameTimer();
            }
        } else {
            const BOOL ret = GetMessageW(&msg, nullptr, 0, 0);
            if (ret <= 0) break;
            dispatch(msg);
        }
    }
quit:
    shutdownAnimationTimer();
    if (job.joinable()) job.join();
    return int(msg.wParam);
}
} // namespace tmgr

int APIENTRY wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int show) {
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES | ICC_LISTVIEW_CLASSES};
    InitCommonControlsEx(&controls);
    auto co = OleInitialize(nullptr);
    ULONG_PTR gdiplusToken = 0;
    Gdiplus::GdiplusStartupInput gdiplusIn;
    const bool gdiplusOk = Gdiplus::GdiplusStartup(&gdiplusToken, &gdiplusIn, nullptr) == Gdiplus::Ok;

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    auto argIs = [&](int i, const wchar_t* flag) { return i < argc && _wcsicmp(argv[i], flag) == 0; };

    int code = 0;
    if (argIs(1, L"--test-child")) {
        Sleep(20000);
    } else if (argIs(1, L"--self-test")) {
        code = tmgr::selfTest();
    } else if (argIs(1, L"--apply-replace") && argc >= 3) {
        code = int(tmgr::applyIfeoDirect(argv[2]).error);
    } else if (argIs(1, L"--remove-replace")) {
        code = int(tmgr::removeIfeoDirect().error);
    } else if (argIs(1, L"--launch-system-taskmgr")) {
        code = int(tmgr::launchSystemTaskMgrDirect().error);
    } else if (argIs(1, L"--net-block") && argc >= 3) {
        code = int(tmgr::applyNetBlockDirect(argv[2], true).error);
    } else if (argIs(1, L"--net-unblock") && argc >= 3) {
        code = int(tmgr::applyNetBlockDirect(argv[2], false).error);
    } else if (argIs(1, L"--net-clear-all")) {
        code = int(tmgr::clearAllNetBlocksDirect().error);
    } else if (argIs(1, L"--autostart-task-on") && argc >= 3) {
        code = int(tmgr::applyElevatedAutostartDirect(argv[2], true).error);
    } else if (argIs(1, L"--autostart-task-off")) {
        code = int(tmgr::applyElevatedAutostartDirect({}, false).error);
    } else if (argIs(1, L"--install-quiet")) {
        code = int(tmgr::installApp(false, true).error);
    } else if (argIs(1, L"--uninstall")) {
        TASKDIALOG_BUTTON btn{101, L"卸载并还原系统设置"};
        TASKDIALOGCONFIG cfg{sizeof(cfg)};
        cfg.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_SIZE_TO_CONTENT;
        cfg.pszWindowTitle = L"YuoTaskManager";
        cfg.pszMainInstruction = L"确定要卸载 YuoTaskManager 吗？";
        cfg.pszContent =
            L"卸载将移除安装目录、快捷方式、开机自启与偏好设置，并自动还原系统默认的 Ctrl+Shift+Esc 任务管理器。";
        cfg.pszMainIcon = TD_WARNING_ICON;
        cfg.cButtons = 1;
        cfg.pButtons = &btn;
        cfg.dwCommonButtons = TDCBF_CANCEL_BUTTON;
        cfg.nDefaultButton = IDCANCEL;
        int choice = 0;
        if (SUCCEEDED(TaskDialogIndirect(&cfg, &choice, nullptr, nullptr)) && choice == 101) {
            bool needExit = false;
            auto r = tmgr::uninstallApp(nullptr, needExit);
            if (r.error) {
                if (r.error != ERROR_CANCELLED) tmgr::showError(nullptr, r.detail, r.error);
                code = int(r.error);
            } else {
                TaskDialog(nullptr, nullptr, L"YuoTaskManager", L"已完成卸载",
                           L"所有集成项已清理，Windows 默认任务管理器已恢复正常。", TDCBF_OK_BUTTON,
                           TD_INFORMATION_ICON, nullptr);
            }
        }
    } else if (argIs(1, L"--install")) {
        auto r = tmgr::installApp(false, true);
        if (r.error) {
            tmgr::showError(nullptr, r.detail, r.error);
            code = int(r.error);
        } else {
            const auto st = tmgr::queryIntegrationStatus();
            ShellExecuteW(nullptr, L"open", st.installedExe.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    } else {
        bool startInTray = false;
        bool elevatedUpgrade = false;
        bool replaceInstance = false;
        bool noAutoElevate = false;
        for (int i = 1; i < argc; ++i) {
            if (_wcsicmp(argv[i], L"--autostart") == 0) startInTray = true;
            if (_wcsicmp(argv[i], L"--elevated-upgrade") == 0) elevatedUpgrade = true;
            if (_wcsicmp(argv[i], L"--replace-instance") == 0) replaceInstance = true;
            if (_wcsicmp(argv[i], L"--no-auto-elevate") == 0) noAutoElevate = true;
        }
        bool selfElevated = false;
        if (HANDLE tok = nullptr; OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
            TOKEN_ELEVATION ev{};
            DWORD bytes = 0;
            if (GetTokenInformation(tok, TokenElevation, &ev, sizeof(ev), &bytes))
                selfElevated = ev.TokenIsElevated != 0;
            CloseHandle(tok);
        }
        // Check remembered admin mode preference before creating the window.
        bool preferAdmin = false;
        {
            DWORD v = 0, sz = sizeof(v);
            if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\YuoTaskManager", L"PreferAdmin", RRF_RT_REG_DWORD, nullptr,
                             &v, &sz) == ERROR_SUCCESS)
                preferAdmin = v != 0;
        }
        if (preferAdmin && !selfElevated && !startInTray && !noAutoElevate) {
            // If an existing window is already elevated, just wake it without prompting UAC.
            bool existingIsElevated = false;
            if (!replaceInstance) {
                if (HWND existing = FindWindowW(tmgr::AppWindowClass, nullptr)) {
                    DWORD pid = 0;
                    GetWindowThreadProcessId(existing, &pid);
                    if (pid) {
                        if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
                            HANDLE tok = nullptr;
                            if (OpenProcessToken(h, TOKEN_QUERY, &tok)) {
                                TOKEN_ELEVATION ev{};
                                DWORD bytes = 0;
                                if (GetTokenInformation(tok, TokenElevation, &ev, sizeof(ev), &bytes))
                                    existingIsElevated = ev.TokenIsElevated != 0;
                                CloseHandle(tok);
                            }
                            CloseHandle(h);
                        } else if (GetLastError() == ERROR_ACCESS_DENIED) {
                            // Standard process cannot open elevated process handle -> existing instance IS elevated.
                            existingIsElevated = true;
                        }
                    }
                }
            }
            if (existingIsElevated && tmgr::activateExistingInstance(false, false)) {
                code = 0;
                goto exit_main;
            }
            const tmgr::Str selfPath = tmgr::currentExePath();
            if (!selfPath.empty()) {
                SHELLEXECUTEINFOW sei{};
                sei.cbSize = sizeof(sei);
                sei.fMask = SEE_MASK_FLAG_NO_UI;
                sei.lpVerb = L"runas";
                sei.lpFile = selfPath.c_str();
                sei.lpParameters =
                    replaceInstance ? L"--replace-instance --no-auto-elevate" : L"--elevated-upgrade --no-auto-elevate";
                sei.nShow = SW_SHOWNORMAL;
                if (ShellExecuteExW(&sei)) {
                    code = 0;
                    goto exit_main;
                }
                // User cancelled UAC or elevation unavailable: gracefully continue in standard mode.
            }
        }
        // If already running, wake and focus the existing window instead of spawning duplicates.
        if (replaceInstance) {
            if (HWND existing = FindWindowW(tmgr::AppWindowClass, nullptr)) {
                PostMessageW(existing, tmgr::CloseForUpgradeMessage, 0, 0);
                for (int i = 0; i < 20 && IsWindow(existing); ++i) Sleep(50);
            }
            tmgr::Window app;
            code = app.run(inst, show, startInTray);
        } else if (startInTray && FindWindowW(tmgr::AppWindowClass, nullptr)) {
            code = 0;
        } else if (!startInTray && tmgr::activateExistingInstance(selfElevated, elevatedUpgrade)) {
            code = 0;
        } else {
            tmgr::Window app;
            code = app.run(inst, show, startInTray);
        }
    }
exit_main:
    if (argv) LocalFree(argv);
    if (gdiplusOk) Gdiplus::GdiplusShutdown(gdiplusToken);
    if (SUCCEEDED(co)) OleUninitialize();
    return code;
}
