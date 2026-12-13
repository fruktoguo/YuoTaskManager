#include "window.h"
#include <bit>
#include <stdexcept>
#include <iostream>
#include <psapi.h>
#include <cmath>

namespace tmgr {
namespace {
void require(bool ok, const char* test) {
    if (!ok) throw std::runtime_error(test);
}
struct Child {
    PROCESS_INFORMATION pi{};
    Child() {
        wchar_t path[32768];
        require(bool(GetModuleFileNameW(nullptr, path, 32768)), "test path");
        Str args = L"\"" + Str(path) + L"\" --test-child";
        STARTUPINFOW info{sizeof(info)};
        require(!!CreateProcessW(path, args.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &info, &pi),
                "test child");
    }
    ~Child() {
        if (WaitForSingleObject(pi.hProcess, 0) == WAIT_TIMEOUT) TerminateProcess(pi.hProcess, 0);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
};
void dataChecks() {
    auto s = std::make_shared<Snapshot>();
    Process a;
    a.pid = 1001;
    a.created = 10;
    a.name = L"Sample";
    a.path = L"C:\\a.exe";
    a.exe = L"a.exe";
    a.company = L"Example";
    a.cpu = 4;
    auto b = a;
    b.pid = 2002;
    b.parent = 1001;
    b.created = 11;
    b.cpu = 12;
    auto c = b;
    c.pid = 3003;
    c.parent = 2002;
    c.created = 12;
    c.path = L"C:\\c.exe";
    c.cpu = 8;
    s->processes = {c, b, a};
    Table table;
    table.frame.snapshot = s;
    table.rebuild();
    auto tree = descendants(*s, a);
    require(tree.size() == 2 && tree[0].pid == 3003 && tree[1].pid == 2002, "tree ordering");
    table.order(CPU);
    require(table.rows.size() == 2 && table.rows[0].cpu == 16 && table.rows[0].count == 2, "group and sort");
    table.percentages = {true, true, true};
    s->totalMemory = 100;
    s->processes[1].privateWorkingSet = 25;
    s->processes[1].disk = 20;
    s->processes[0].disk = 60;
    table.rebuild();
    require(table.rows[0].cell(Memory) == L"25.0%" && table.rows[0].cell(Disk) == L"25.0%" &&
                table.rows[0].cell(Network) == L"—",
            "percentages");
    table.expandAll(true);
    require(table.rows.size() == 4, "expand");
    table.filter = L"2002";
    table.rebuild();
    require(table.rows.size() == 1 && table.rows.front().process->pid == 2002, "pid search");
    table.filter = L"exAMPle";
    table.rebuild();
    require(table.rows.size() == 3, "publisher search");
    table.select(0);
    s->processes[1].created += 50;
    table.rebuild();
    require(!table.selected(), "pid reuse selection");
}
// Exercise the exact table projection and drawing path without desktop input or
// writing images containing local process information.
void renderChecks(const Frame& frame) {
    Window win;
    win.table.frame = frame;
    win.appIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(101));
    win.fonts(true);
    HDC display = GetDC(nullptr);
    HDC dc = CreateCompatibleDC(display);
    HBITMAP bits = canvasBitmap(display, 1440, 960);
    ReleaseDC(nullptr, display);
    require(dc && bits, "offscreen surface");
    auto old = SelectObject(dc, bits);
    auto draw = [&](Page page, int w, int h) {
        win.width = w;
        win.height = h;
        win.titleH = win.toolbarH = win.px(48);
        win.collapsed = w < win.px(995);
        win.side = win.px(win.collapsed ? 50 : 218);
        win.table.page = page;
        win.table.rebuild();
        win.hits.clear();
        int save = SaveDC(dc);
        SetBkMode(dc, TRANSPARENT);
        win.drawPage(dc);
        RestoreDC(dc, save);
        GdiFlush();
        require(win.hits.size() >= PageCount, "navigation");
        require(win.at({win.px(22), win.px(108)}).cmd == Navigate, "process hit target");
        if (page == Processes) {
            require(win.rowAt({win.side + 100, win.rowTop + win.rowH + 5}) == 1, "list hit target");
            require(win.bands.back().x + win.bands.back().width >= win.right, "column widths");
        }
        if (page == Settings) {
            bool hasInstallAction = false, hasAutostart = false, hasReplace = false;
            for (const auto& h : win.hits) {
                if (h.cmd == QuickInstall || h.cmd == UninstallApp) hasInstallAction = true;
                if (h.cmd == ToggleAutostart) hasAutostart = true;
                if (h.cmd == ToggleReplaceTaskMgr) hasReplace = true;
            }
            require(hasInstallAction && hasAutostart && hasReplace, "settings integration controls");
            require(win.settingsContentH >= win.px(750), "settings dynamic height");
        }
    };
    for (int mode : {1, 2}) {
        win.options.theme = mode;
        win.style();
        win.dpi = mode == 1 ? 96 : 144;
        win.fonts(true);
        for (int i = 0; i < PageCount; ++i)
            draw(Page(i), mode == 1 ? 1224 : 1110, mode == 1 ? 818 : 720);
        for (int i = 0; i < int(frame.hardware->devices.size()); ++i) {
            win.perf.selected = i;
            win.perf.logical = win.perf.kernel = true;
            draw(Performance, 1280, 820);
        }
    }
    win.dpi = 96;
    win.fonts(true);
    win.options.theme = 1;
    win.style();
    std::vector<double> elapsed;
    for (int n = 0; n < 35; ++n) {
        auto begin = std::chrono::steady_clock::now();
        draw(Processes, 1224, 818);
        auto end = std::chrono::steady_clock::now();
        if (n >= 5) elapsed.push_back(std::chrono::duration<double, std::milli>(end - begin).count());
    }
    std::sort(elapsed.begin(), elapsed.end());
    std::cout << "Offscreen list (1224x818, 30 frames), median_ms=" << elapsed[15] << " p95_ms=" << elapsed[28]
              << "\n";
    win.fonts(false);
    SelectObject(dc, old);
    DeleteObject(bits);
    DeleteDC(dc);
}
void dividerDragChecks(const Frame& frame) {
    auto runCase = [&](UINT testDpi, int winW, int colVisIdx, int startScrollX, int grabOffset,
                       std::initializer_list<int> deltas, const char* label) {
        Window win;
        win.table.frame = frame;
        win.table.page = Processes;
        win.table.rebuild();
        win.dpi = testDpi;
        win.width = winW;
        win.height = 820;
        win.titleH = win.toolbarH = win.px(48);
        win.collapsed = false;
        win.side = win.px(218);
        win.geometry();
        if (startScrollX > 0) {
            // Make sure the table overflows horizontally before testing scrolled column shrink.
            win.table.layout().columns[0].width = 900;
            win.geometry();
            win.table.layout().x = std::min(startScrollX, win.xMax);
            win.geometry();
            require(win.table.layout().x > 0, label);
        }
        require(colVisIdx >= 0 && colVisIdx < int(win.bands.size()), label);
        const int colIdx = win.bands[colVisIdx].index;
        const int initialEdge = win.bands[colVisIdx].x + win.bands[colVisIdx].width;
        const int initialLeft = win.bands[colVisIdx].x;
        const POINT pressPt{initialEdge + grabOffset, win.headerTop + win.px(12)};
        win.beginColumnDrag(colIdx, pressPt);
        win.geometry();
        // Pressing without moving must never jump the divider.
        require(win.bands[colVisIdx].x + win.bands[colVisIdx].width == initialEdge, label);
        int lastExpectedEdge = initialEdge;
        for (int dx : deltas) {
            win.updateColumnDrag({pressPt.x + dx, pressPt.y});
            win.geometry();
            const int actualEdge = win.bands[colVisIdx].x + win.bands[colVisIdx].width;
            const int expectedEdge = initialEdge + dx;
            require(win.bands[colVisIdx].x == initialLeft, label);
            require(actualEdge == expectedEdge, label);
            require(win.bands.back().x + win.bands.back().width >= win.right || win.table.layout().x > 0, label);
            lastExpectedEdge = actualEdge;
        }
        win.endColumnDrag();
        win.geometry();
        if (startScrollX == 0) {
            const int settledEdge = win.bands[colVisIdx].x + win.bands[colVisIdx].width;
            require(std::abs(settledEdge - lastExpectedEdge) <= 2, label);
            require(win.bands.back().x + win.bands.back().width >= win.right, label);
        }
    };

    // Case 1: Wide window (spare > 0), drag column 0 right by 1px, +80px, -60px with off-center grab
    runCase(96, 1600, 0, 0, 3, {1, 80, -60, 25}, "drag wide spare col 0");
    // Case 2: Wide window (spare > 0), drag middle column (col 2)
    runCase(96, 1600, 2, 0, -2, {1, 55, -20}, "drag wide spare middle col");
    // Case 3: Horizontally scrolled table (l.x > 0), shrink column smoothly without scroll clamp fighting mouse
    runCase(96, 1100, 1, 150, 1, {-1, -25, -40, 30}, "drag scrolled col shrink");
    // Case 4: High-DPI (144 DPI = 150%), no MulDiv rounding drift
    runCase(144, 1800, 1, 0, 2, {1, 7, 33, -15}, "drag high dpi col");

    // Case 5: Performance split-pane divider drag tracks cursor 1:1
    PerformanceView perf;
    RECT area{219, 96, 1400, 820};
    const int d0 = perf.dividerX(area, 96);
    require(perf.beginDividerDrag({d0 + 2, 300}, area, 96, false), "perf divider grab");
    perf.updateDividerDrag({d0 + 2 + 45, 300}, area, 96);
    require(perf.dividerX(area, 96) == d0 + 45, "perf divider right");
    perf.updateDividerDrag({d0 + 2 - 25, 300}, area, 96);
    require(perf.dividerX(area, 96) == d0 - 25, "perf divider left");
    perf.endDividerDrag();
}
void integrationChecks() {
    const Str cur = currentExePath();
    const Str dir = defaultInstallDir();
    const Str exe = defaultInstalledExe();
    require(!cur.empty() && !dir.empty() && !exe.empty(), "integration paths");
    require(pathsEqual(exe, exe), "paths equal");
    require(stripQuotes(quotePath(exe)) == exe, "quote roundtrip");
    require(isSafeInstallTarget(exe), "safe install target accepts installed exe");
    require(!isSafeInstallTarget(dir + L"\\..\\evil.exe"), "safe install target blocks traversal");
    require(!isSafeInstallTarget(L"C:\\Windows\\System32\\Taskmgr.exe"), "safe install target blocks system");
    const auto st = queryIntegrationStatus();
    require(pathsEqual(st.currentExe, cur) && pathsEqual(st.installedExe, exe), "query integration status");
}
void firewallAndRegistryChecks(const Frame& frame) {
    // Firewall pure checks + read-only query
    require(normalizeExePath(L"\"C:\\Tools\\App.EXE\"") == L"c:\\tools\\app.exe", "normalize exe path");
    require(isProtectedNetworkExe(L"C:\\Windows\\System32\\svchost.exe"), "protect svchost");
    require(isProtectedNetworkExe(L"C:\\Windows\\explorer.exe"), "protect explorer");
    require(isProtectedNetworkExe(currentExePath()), "protect self");
    require(!isProtectedNetworkExe(L"C:\\Apps\\CustomApp.exe"), "allow normal app");
    (void)queryBlockedExeSet();

    // Verify column hit-test identifies the Network column accurately for context menu
    Window win;
    win.table.frame = frame;
    win.table.page = Processes;
    win.table.rebuild();
    win.dpi = 96;
    win.width = 1224;
    win.height = 818;
    win.titleH = win.toolbarH = win.px(48);
    win.collapsed = false;
    win.side = win.px(218);
    win.geometry();
    bool foundNetBand = false;
    for (const auto& b : win.bands) {
        if (win.table.layout().columns[b.index].id == Network) {
            require(win.fieldAt({b.x + b.width / 2, win.rowTop + 5}) == Network, "network column hit test");
            foundNetBand = true;
            break;
        }
    }
    require(foundNetBand, "network band present");

    // Registry path parser, high-risk guard, formatting & export serialization checks
    HKEY root{};
    Str sub;
    require(parseRegistryPath(L"HKCU\\Software\\Microsoft", root, sub) && root == HKEY_CURRENT_USER &&
                sub == L"Software\\Microsoft",
            "parse HKCU");
    require(parseRegistryPath(L"计算机\\HKEY_LOCAL_MACHINE\\SOFTWARE\\Test\\", root, sub) &&
                root == HKEY_LOCAL_MACHINE && sub == L"SOFTWARE\\Test",
            "parse Chinese computer prefix");
    require(parseRegistryPath(L"[HKCR/Directory/Background]", root, sub) && root == HKEY_CLASSES_ROOT &&
                sub == L"Directory\\Background",
            "parse bracket slash path");
    require(!parseRegistryPath(L"INVALID_HIVE\\Foo", root, sub), "reject invalid hive");
    require(isHighRiskRegistryPath(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet"), "high risk SYSTEM");
    require(!isHighRiskRegistryPath(HKEY_CURRENT_USER, L"Software\\YuoTaskManager"), "safe user key");

    DWORD dw = 42;
    std::vector<BYTE> dwBytes(4);
    memcpy(dwBytes.data(), &dw, 4);
    require(formatRegData(REG_DWORD, dwBytes, true) == L"0x0000002a (42)", "format REG_DWORD");
    require(formatRegData(REG_SZ, {}, false) == L"(数值未设置)", "format unset default");
    RegValueItem sampleVal;
    sampleVal.name = L"Rate";
    sampleVal.type = REG_DWORD;
    sampleVal.data = dwBytes;
    sampleVal.isSet = true;
    const Str exported = serializeRegKeyPreview(HKEY_CURRENT_USER, L"Software\\YuoTaskManager", {sampleVal});
    require(exported.find(L"Windows Registry Editor Version 5.00") != Str::npos &&
                exported.find(L"\"Rate\"=dword:0000002a") != Str::npos,
            "reg export serialization");

    RegistryView reg;
    require(reg.navigateTo(L"HKCU\\Software"), "registry navigate HKCU\\Software");
    require(reg.currentFullPath() == L"HKEY_CURRENT_USER\\Software", "registry current path");

    // Performance saved state restoration check (logical cores, kernel, divider, saved device key)
    PerformanceView p;
    p.logical = true;
    p.kernel = true;
    p.setDividerWidthDip(268);
    require(p.dividerWidthDip() == 268, "perf divider dip roundtrip");
    if (frame.hardware && frame.hardware->devices.size() >= 2) {
        p.savedDeviceKey = frame.hardware->devices[1].key;
        p.applySavedDevice(*frame.hardware);
        require(p.selected == 1 && p.selectedDeviceKey(frame.hardware.get()) == frame.hardware->devices[1].key,
                "perf saved device restore");
        // Regression test for UAF when previous shared_ptr<Hardware> is replaced by a fresh sample.
        auto firstSample = std::make_shared<Hardware>(*frame.hardware);
        p.onNewHardware(firstSample);
        firstSample.reset(); // Release external ref; PerformanceView must still hold it safely.
        auto secondSample = std::make_shared<Hardware>(*frame.hardware);
        p.onNewHardware(secondSample);
        secondSample.reset();
    }
}
} // namespace
int selfTest() {
    try {
        dataChecks();
        auto source = makeProcessSource();
        auto hardware = makeHardwareSource();
        Child child;
        auto first = source->sample();
        require(first.error.empty() && !first.processes.empty() && first.cpu < 0, "initial sample");
        auto initial = hardware->sample(first);
        Sleep(600);
        auto snapshot = std::make_shared<Snapshot>(source->sample());
        auto& s = *snapshot;
        auto hw = std::make_shared<Hardware>(hardware->sample(s));
        require(s.error.empty() && s.totalMemory > 0 && s.memory >= 0 && s.memory <= 100 && s.cpu >= 0 &&
                    s.cpu <= 100,
                "system load");
        require(hw->devices.size() >= 2 && !hw->devices[0].charts.empty(), "hardware charts");
        auto childIt = std::find_if(s.processes.begin(), s.processes.end(),
                                    [&](auto& p) { return p.pid == child.pi.dwProcessId; });
        require(childIt != s.processes.end(), "child missing");
        Process proc = *childIt;
        FILETIME birth, exit, kernel, user;
        require(GetProcessTimes(child.pi.hProcess, &birth, &exit, &kernel, &user) &&
                    std::bit_cast<U64>(birth) == proc.created,
                "creation time");
        auto wrong = proc;
        wrong.created++;
        require(processAction(Action::End, wrong).error != 0 &&
                    WaitForSingleObject(child.pi.hProcess, 0) == WAIT_TIMEOUT,
                "reject stale PID");
        DWORD_PTR current{}, available{};
        if (getAffinity(proc, current, available) == 0) {
            DWORD_PTR mask = current & (~current + 1);
            require(processAction(Action::Affinity, proc, {}, mask).error == 0, "affinity");
            DWORD_PTR actual{}, allowed{};
            require(GetProcessAffinityMask(child.pi.hProcess, &actual, &allowed) && actual == mask,
                    "applied affinity");
        }
        require(!processAction(Action::Priority, proc, {}, BELOW_NORMAL_PRIORITY_CLASS).error &&
                    GetPriorityClass(child.pi.hProcess) == BELOW_NORMAL_PRIORITY_CLASS,
                "priority");
        require(!processAction(Action::Efficiency, proc, {}, 1).error, "eco on");
        require(!processAction(Action::Efficiency, proc, {}, 0).error, "eco off");
        require(!processAction(Action::End, proc).error &&
                    WaitForSingleObject(child.pi.hProcess, 500) == WAIT_OBJECT_0,
                "end child");
        auto catalog = std::make_shared<Catalog>(readCatalog(true, true, true));
        require(!catalog->services.empty() && !catalog->sessions.empty(), "catalog");
        UsageTracker history;
        history.record(first);
        history.record(s);
        Table table;
        table.frame = {snapshot, hw, catalog, history.get(), history.since};
        for (int i = 0; i < Settings; i++) {
            table.page = Page(i);
            table.rebuild();
            if (i == Processes || i == Details || i == Services || i == Users)
                require(!table.rows.empty(), "empty page");
            for (auto& row : table.rows)
                for (auto& field : table.layout().columns)
                    row.cell(field.id);
        }
        renderChecks(table.frame);
        dividerDragChecks(table.frame);
        integrationChecks();
        firewallAndRegistryChecks(table.frame);
        std::cout << "PASS process=" << s.processes.size() << " devices=" << hw->devices.size() << " cpu=" << s.cpu
                  << " memory=" << s.memory << " services=" << catalog->services.size()
                  << " startup=" << catalog->startup.size() << " users=" << catalog->sessions.size()
                  << " history=" << table.frame.usage->size() << "\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL " << e.what() << "\n";
        return 1;
    }
}
} // namespace tmgr
