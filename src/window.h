#pragma once
#include "table.h"
#include "performance.h"
#include "motion.h"
#include "install.h"
#include "firewall.h"
#include "registry.h"
#include <windowsx.h>
#include <shellapi.h>
#include <winsvc.h>

namespace tmgr {
enum Command {
    Nothing,
    Menu,
    Minimize,
    Maximize,
    Close,
    SearchBox,
    ClearSearch,
    More,
    RunNew,
    EndTask,
    EndTree,
    Eco,
    DetailsOf,
    SwitchTo,
    RestoreApp,
    MinApp,
    MaxApp,
    RestartShell,
    SetAffinity,
    Location,
    Properties,
    SearchWeb,
    Copy,
    CopyPid,
    Grouping,
    Expand,
    Collapse,
    Toggle,
    Enable,
    StartupOptions,
    Start,
    Stop,
    Restart,
    PauseService,
    ResumeService,
    OpenServices,
    ServicesOf,
    Disconnect,
    Logoff,
    AccountSettings,
    ClearUsage,
    AllHistory,
    Resmon,
    Summary,
    Refresh,
    Topmost,
    HideOnMinimize,
    MinimizeOnUse,
    PromptEco,
    ThemeSelect,
    SpeedSelect,
    DefaultSelect,
    Admin,
    RestoreDefaults,
    WaitChain,
    Overall,
    Logical,
    KernelTime,
    HorizBar,
    VertBar,
    PerfDivider,
    PerfBar,
    DefaultColumns,
    QuickInstall,
    UninstallApp,
    OpenInstallDir,
    ToggleAutostart,
    TogglePreferAdmin,
    ToggleReplaceTaskMgr,
    ToggleNetBlock,
    ManageNetBlocks,
    RegNewKey,
    RegRenameKey,
    RegDeleteKey,
    RegNewSz,
    RegNewExpandSz,
    RegNewDword,
    RegNewQword,
    RegNewMultiSz,
    RegNewBinary,
    RegEditVal,
    RegRenameVal,
    RegDeleteVal,
    RegCopyPath,
    RegCopyVal,
    RegExport,
    RegOpenRegedit,
    RegLocateStartup,
    RegDrag,
    Exit,
    WindowsManager,
    UnitSelect = 80,
    Navigate = 100,
    Speed = 120,
    Theme = 130,
    DefaultPage = 140,
    PriorityCmd = 150,
    Header = 200,
    ResizeCol = 300,
    ColumnCmd = 400,
    SelectDevice = 500,
    RegBookmark = 560
};
struct Options {
    int theme = 0, rate = 1, initial = 0, width = 1224, height = 818;
    bool narrow = false, top = false, hide = false, minOnUse = true, promptEco = true, preferAdmin = false;
    void read(Table& table, PerformanceView& perf, RegistryView& reg);
    void save(Table& table, const PerformanceView& perf, const RegistryView& reg) const;
};
struct Colors {
    COLORREF bg, panel, fg, muted, dim, line, hover, selected, nav, blue, accent, edit, scroll, heat, green;
};
struct Hit {
    RECT rect;
    int cmd;
    bool enabled;
};
struct Band {
    int index, x, width;
};
struct ColumnDrag {
    bool active = false;
    int colIndex = -1;
    int visIndex = -1;
    int edgeOffset = 0;
    int colLeftX = 0;
    int frozenScrollX = 0;
    int viewportWidth = 0;
    std::vector<int> visCols;
    std::vector<int> startWidths;
    std::vector<int> baseWidths;
    std::vector<int> curWidths;
};
struct RowFade {
    int row = -1;
    float alpha = 0.f;
};
struct AnimState {
    bool running = false;
    HANDLE frameTimer = nullptr;
    LARGE_INTEGER qpcFreq{};
    LARGE_INTEGER lastTick{};
    double framePeriod = 1.0 / 120.0;

    Spring sideDip{218.0, 218.0, 0.0, 24.0, 1.0, 0.15, false};
    float navTextAlpha = 1.f;

    Spring navPillY{0.0, 0.0, 0.0, 28.0, 0.84, 0.2, false};
    Spring navPillH{16.0, 16.0, 0.0, 28.0, 0.88, 0.15, false};
    float navPillAlpha = 1.f;
    bool navPillReady = false;
    int lastNavPage = -1;

    float pageProgress = 1.f;
    bool pageAnimating = false;

    Spring scrollY{0.0, 0.0, 0.0, 22.0, 1.0, 0.35, false};
    Spring scrollX{0.0, 0.0, 0.0, 22.0, 1.0, 0.35, false};
    Spring settingsY{0.0, 0.0, 0.0, 22.0, 1.0, 0.35, false};
    double wheelFracY = 0.0;
    double wheelFracX = 0.0;

    float vBarExpand = 0.f;
    float hBarExpand = 0.f;
    double vBarActivity = 0.0;
    double hBarActivity = 0.0;

    float searchFocus = 0.f;

    Spring rowSelY{0.0, 0.0, 0.0, 30.0, 0.86, 0.2, false};
    float rowSelAlpha = 0.f;
    bool rowSelReady = false;
    std::vector<RowFade> rowFades;

    std::unordered_map<int, float> hoverMap;
    std::unordered_map<int, float> pressMap;
    std::unordered_map<int, float> checkMap;

    Colors fromColors{}, targetColors{};
    float themeProgress = 1.f;
    bool themeInitialized = false;

    int colAnimPage = -1;
    int colAnimIndex = -1;
    Spring colAnimWidth{0.0, 0.0, 0.0, 26.0, 1.0, 0.25, false};

    std::unordered_map<uint64_t, float> heatCache;
};
struct Window {
    HWND hwnd{}, search{}, regPathEdit{};
    HICON appIcon{};
    HBRUSH searchBrush{};
    HFONT regular{}, captionFont{}, bold{}, heading{}, symbol{}, tinySymbol{}, large{};
    HDC buffer{};
    HBITMAP pixels{}, oldBitmap{};
    SIZE bitmapSize{};
    UINT dpi = 96;
    Options options;
    bool dark{}, elevated{}, tray{}, tracking{}, defer{}, busy{}, collapsed{}, sortingFrozen{}, startHidden{};
    int width{}, height{}, side{}, titleH{}, toolbarH{}, headerTop{}, rowTop{}, rowH{}, right{}, bottom{},
        scrollMax{}, xMax{}, settingsScroll{}, settingsMax{}, settingsContentH = 920;
    int pressed{}, drag{}, dragStart{}, dragValue{}, dragRange{}, wheelDelta{}, modal{}, hoverRow = -1,
        regContextPane = 0;
    Field contextField = FieldCount;
    POINT mouse{-1, -1};
    RECT searchBox{};
    RECT lastSearchMove{}, lastRegPathMove{};
    Str lastRegPathText;
    Colors c{};
    std::vector<Hit> hits;
    std::vector<Band> bands;
    ColumnDrag colDrag;
    AnimState anim;
    IntegrationStatus integration;
    std::unordered_set<Str> blockedExes;
    Table table;
    PerformanceView perf;
    RegistryView reg;
    Monitor monitor;
    std::thread job;
    Result result;
    int px(int n) const { return MulDiv(n, int(dpi), 96); }
    int dip(int n) const { return MulDiv(n, 96, int(dpi)); }
    Page page() const { return table.page; }
    void repaint() {
        if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
    }
    bool grid() const { return page() != Settings && page() != Performance && page() != Registry; }
    bool over(RECT r) const { return PtInRect(&r, mouse); }
    void hit(RECT r, int cmd, bool enabled = true) { hits.push_back({r, cmd, enabled}); }
    Hit at(POINT p) const;
    int rowAt(POINT p) const;
    Field fieldAt(POINT p) const;
    bool isBlockedPath(const Str& path) const;
    void refreshBlockedApps();
    void syncRegPathBox();
    RECT perfBounds() const { return {side + 1, titleH + toolbarH, width, height}; }
    void style();
    void fonts(bool create);
    void releaseBuffer();
    void layout();
    void geometry();
    void paint();
    void drawPage(HDC dc);
    void chrome(HDC dc);
    void toolbar(HDC dc);
    void settings(HDC dc);
    void list(HDC dc);
    void fill(HDC dc, RECT r, COLORREF color, int radius = 0);
    void text(HDC dc, RECT r, const Str& str, HFONT font, COLORREF color, UINT align = DT_LEFT);
    void glyph(HDC dc, RECT r, wchar_t code, COLORREF color, bool tiny = false);
    void select(int index, bool ensure = true);
    void changePage(Page target);
    void doCommand(int cmd);
    void click(POINT point, bool twice);
    void move(POINT point);
    void wheel(int delta, bool horizontal);
    void key(int key);
    void popup(int type, POINT client);
    void update();
    void perform(std::function<Result()> task);
    bool confirm(const Str& title, const Str& body, const Str& label);
    void setTray(bool show);
    void configure();
    void readSearch();
    void saveOptions();
    void refreshIntegration();
    void restoreFromTray();
    void quickInstallFlow();
    void uninstallFlow();

    // Column drag & animation lifecycle
    void beginColumnDrag(int colIndex, POINT pt);
    void updateColumnDrag(POINT pt);
    void endColumnDrag();
    void initAnimationTimer();
    void shutdownAnimationTimer();
    void updateRefreshPeriod();
    void kickAnimation();
    void stopAnimation();
    void armFrameTimer();
    bool stepAnimation(double dt);
    void tickAnimation();
    float hoverOf(int cmd) const;
    float pressOf(int cmd) const;
    void syncScrollSpringsToLayout();

    LRESULT message(UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK proc(HWND, UINT, WPARAM, LPARAM);
    int run(HINSTANCE inst, int show, bool startInTray = false);
};
inline constexpr const wchar_t* themes[] = {L"使用系统设置", L"浅色", L"深色"};
inline constexpr UINT TrayMessage = WM_APP + 3;
LRESULT accessibleWindow(Window& window, WPARAM wp, LPARAM lp);
void accessibleClosed(Window& window);
HBITMAP canvasBitmap(HDC target, int width, int height);
int selfTest();
} // namespace tmgr
