#include "window.h"
#include <shlobj.h>
#include <objbase.h>

namespace tmgr {
using std::to_wstring;
Result waitChain(const Process& p, const Snapshot& snap);
namespace {
struct MenuItems {
    HMENU menu = CreatePopupMenu();
    void add(int id, const Str& label, bool enabled = true, bool checked = false) {
        AppendMenuW(menu, MF_STRING | (enabled ? 0 : MF_GRAYED) | (checked ? MF_CHECKED : 0), id, label.c_str());
    }
    void line() { AppendMenuW(menu, MF_SEPARATOR, 0, nullptr); }
    void sub(const Str& label, MenuItems child) {
        AppendMenuW(menu, MF_POPUP, UINT_PTR(child.menu), label.c_str());
    }
};
void copyText(HWND hwnd, const Str& s) {
    if (s.empty() || !OpenClipboard(hwnd)) return;
    SIZE_T size = (s.size() + 1) * sizeof(wchar_t);
    if (auto mem = GlobalAlloc(GMEM_MOVEABLE, size)) {
        if (void* ptr = GlobalLock(mem)) {
            memcpy(ptr, s.c_str(), size);
            GlobalUnlock(mem);
            if (EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, mem)) mem = nullptr;
        }
        if (mem) GlobalFree(mem);
    }
    CloseClipboard();
}
void shell(HWND hwnd, const Str& path, bool admin = false, const Str& params = {}) {
    SHELLEXECUTEINFOW exec{sizeof(exec)};
    exec.fMask = SEE_MASK_FLAG_NO_UI;
    exec.hwnd = hwnd;
    exec.lpVerb = admin ? L"runas" : L"open";
    exec.lpFile = path.c_str();
    exec.lpParameters = params.empty() ? nullptr : params.c_str();
    exec.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&exec)) {
        DWORD error = GetLastError();
        if (error != ERROR_CANCELLED) showError(hwnd, L"无法打开。", error);
    }
}
void systemFile(HWND hwnd, const Str& file) {
    wchar_t dir[MAX_PATH];
    if (GetSystemDirectoryW(dir, MAX_PATH)) shell(hwnd, Str(dir) + L"\\" + file);
}
bool isShell(const Process* p) {
    DWORD id = 0;
    GetWindowThreadProcessId(GetShellWindow(), &id);
    return p && p->pid == id;
}
} // namespace
void Window::quickInstallFlow() {
    refreshIntegration();
    const bool updating = integration.installed;

    TASKDIALOG_BUTTON freshBtns[] = {
        {201, L"一键完全安装（推荐）\n安装到本机 + 开机静默自启 + 替换 Ctrl+Shift+Esc 系统任务管理器（需管理员授权）"},
        {202, L"快速安装并开机自启\n安装到本机 + 开始菜单快捷方式 + 开机静默常驻托盘（免管理员权限）"},
        {203, L"仅快速安装到本机\n复制到用户程序目录并添加开始菜单与系统卸载项（免管理员权限）"},
    };
    TASKDIALOG_BUTTON updateBtns[] = {
        {204, L"更新已安装版本\n使用当前程序覆盖安装目录中的旧版本，保留现有自启与快捷键设置"},
        {201, L"更新并一键启用完整集成\n更新程序，同时开启开机静默自启与替换 Ctrl+Shift+Esc 系统任务管理器"},
    };

    TASKDIALOGCONFIG cfg{sizeof(cfg)};
    cfg.hwndParent = hwnd;
    cfg.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW | TDF_USE_COMMAND_LINKS |
                  TDF_SIZE_TO_CONTENT;
    cfg.pszWindowTitle = L"YuoTaskManager · 快速安装";
    cfg.pszMainInstruction = updating ? L"更新本机已安装的 YuoTaskManager" : L"快速安装 YuoTaskManager 到本机";
    Str desc = L"安装位置：" + integration.installDir + L"\n随时可在「设置」或 Windows「已安装的应用」中一键完整卸载。";
    cfg.pszContent = desc.c_str();
    cfg.pszMainIcon = TD_INFORMATION_ICON;
    cfg.cButtons = updating ? _countof(updateBtns) : _countof(freshBtns);
    cfg.pButtons = updating ? updateBtns : freshBtns;
    cfg.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    cfg.pszVerificationText = L"同时在桌面创建快捷方式";

    int choice = 0;
    BOOL desktopShortcut = FALSE;
    if (FAILED(TaskDialogIndirect(&cfg, &choice, nullptr, &desktopShortcut)) || choice == IDCANCEL || choice == 0)
        return;

    const bool wantAutostart = (choice == 201 || choice == 202);
    const bool wantReplace = (choice == 201);

    auto r = installApp(desktopShortcut != FALSE, wantAutostart);
    if (r.error) {
        showError(hwnd, r.detail, r.error);
        return;
    }

    bool replaceCancelled = false;
    if (wantReplace) {
        auto rep = setReplaceSystemTaskMgr(hwnd, true, defaultInstalledExe());
        if (rep.error) {
            if (rep.error == ERROR_CANCELLED)
                replaceCancelled = true;
            else
                showError(hwnd, rep.detail, rep.error);
        }
    }

    refreshIntegration();
    kickAnimation();
    repaint();

    Str summary = L"已安装至：" + integration.installedExe;
    if (integration.autostart) summary += L"\n• 已开启开机静默自启（驻留系统托盘）";
    if (integration.replacedTaskMgr)
        summary += L"\n• 已替换系统任务管理器（Ctrl+Shift+Esc 立即生效）";
    else if (replaceCancelled)
        summary += L"\n• 已跳过系统快捷键替换（随时可在设置中开启）";

    if (!integration.runningInstalled) {
        TASKDIALOG_BUTTON doneBtn{301, L"立即切换到已安装版本"};
        TASKDIALOGCONFIG done{sizeof(done)};
        done.hwndParent = hwnd;
        done.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW | TDF_SIZE_TO_CONTENT;
        done.pszWindowTitle = L"YuoTaskManager";
        done.pszMainInstruction = updating ? L"更新完成" : L"快速安装完成";
        done.pszContent = summary.c_str();
        done.pszMainIcon = TD_INFORMATION_ICON;
        done.cButtons = 1;
        done.pButtons = &doneBtn;
        done.dwCommonButtons = TDCBF_CLOSE_BUTTON;
        done.nDefaultButton = 301;
        int next = 0;
        if (SUCCEEDED(TaskDialogIndirect(&done, &next, nullptr, nullptr)) && next == 301) {
            saveOptions();
            shell(hwnd, integration.installedExe, elevated, L"--replace-instance");
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
        }
    } else {
        TaskDialog(hwnd, nullptr, L"YuoTaskManager", updating ? L"更新完成" : L"快速安装完成", summary.c_str(),
                   TDCBF_OK_BUTTON, TD_INFORMATION_ICON, nullptr);
    }
}

void Window::uninstallFlow() {
    refreshIntegration();
    const auto blocked = listBlockedApps();
    Str body = L"将移除安装目录（" + integration.installDir +
               L"）、开始菜单与桌面快捷方式、开机自启项以及系统卸载记录。";
    if (integration.replacedTaskMgr) body += L"\n\n同时会自动还原 Windows 系统默认的 Ctrl+Shift+Esc 任务管理器。";
    if (!blocked.empty())
        body += L"\n同时会自动清除本程序创建的 " + to_wstring(blocked.size()) + L" 条程序禁网防火墙规则并恢复联网。";
    if (!confirm(L"卸载 YuoTaskManager？", body, L"确认卸载")) return;
    if (!blocked.empty()) {
        auto cr = clearAllBlockedApps(hwnd);
        if (cr.error && cr.error != ERROR_CANCELLED) showError(hwnd, cr.detail, cr.error);
        refreshBlockedApps();
    }
    bool needExit = false;
    auto r = uninstallApp(hwnd, needExit);
    if (r.error) {
        if (r.error != ERROR_CANCELLED) showError(hwnd, r.detail, r.error);
        refreshIntegration();
        repaint();
        return;
    }
    refreshIntegration();
    kickAnimation();
    repaint();
    if (needExit) {
        TaskDialog(hwnd, nullptr, L"YuoTaskManager", L"卸载完成",
                   L"系统默认任务管理器与所有集成项已恢复，本窗口将在关闭后自动清理程序文件。", TDCBF_OK_BUTTON,
                   TD_INFORMATION_ICON, nullptr);
        DestroyWindow(hwnd);
    } else {
        TaskDialog(hwnd, nullptr, L"YuoTaskManager", L"卸载完成",
                   L"已清理本机安装目录、快捷方式、自启项并还原系统默认任务管理器。", TDCBF_OK_BUTTON,
                   TD_INFORMATION_ICON, nullptr);
    }
}

bool Window::confirm(const Str& title, const Str& body, const Str& label) {
    TASKDIALOG_BUTTON action{111, label.c_str()};
    TASKDIALOGCONFIG config{sizeof(config)};
    config.hwndParent = hwnd;
    config.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW | TDF_SIZE_TO_CONTENT;
    config.pszWindowTitle = L"YuoTaskManager";
    config.pszMainInstruction = title.c_str();
    config.pszContent = body.c_str();
    config.pszMainIcon = TD_WARNING_ICON;
    config.cButtons = 1;
    config.pButtons = &action;
    config.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    config.nDefaultButton = IDCANCEL;
    int choice = 0;
    return SUCCEEDED(TaskDialogIndirect(&config, &choice, nullptr, nullptr)) && choice == 111;
}
void Window::perform(std::function<Result()> task) {
    if (busy) return;
    busy = true;
    repaint();
    job = std::thread([this, task = std::move(task)] {
        HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        result = task();
        if (SUCCEEDED(co)) CoUninitialize();
        PostMessageW(hwnd, JobDone, 0, 0);
    });
}
void Window::popup(int type, POINT client) {
    MenuItems m;
    auto* row = table.selected();
    auto p = row ? row->process : nullptr;
    auto speed = [&](MenuItems& target) {
        for (int i = 0; i < 4; ++i)
            target.add(Speed + i, ratesText[i], true, options.rate == i);
    };
    auto columns = [&](MenuItems& target) {
        auto& cols = table.layout().columns;
        for (int i = 0; i < int(cols.size()); ++i)
            target.add(ColumnCmd + i, cols[i].label, i > 0, cols[i].visible);
        target.line();
        target.add(DefaultColumns, L"重置列");
    };
    auto units = [&] {
        MenuItems menu;
        constexpr const wchar_t* fields[] = {L"内存", L"磁盘", L"网络"};
        for (int i = 0; i < 3; ++i) {
            MenuItems choice;
            choice.add(UnitSelect + 2 * i, L"值", true, !table.percentages[i]);
            choice.add(UnitSelect + 2 * i + 1, L"百分比", true, table.percentages[i]);
            menu.sub(fields[i], choice);
        }
        m.sub(L"资源值", menu);
    };
    if (type == Header)
        columns(m);
    else if (type == SpeedSelect)
        speed(m);
    else if (type == ThemeSelect)
        for (int i = 0; i < 3; ++i)
            m.add(Theme + i, themes[i], true, options.theme == i);
    else if (type == DefaultSelect)
        for (int i = 0; i < Settings; ++i)
            m.add(DefaultPage + i, titles[i], true, options.initial == i);
    else if (type == RegBookmark) {
        const auto& bms = RegistryView::bookmarks();
        for (int i = 0; i < int(bms.size()); ++i) m.add(RegBookmark + i, bms[i].label);
    } else if (type == Exit) {
        m.add(RestoreApp, L"打开任务管理器");
        m.line();
        m.add(Exit, L"退出");
    } else if (page() == Registry && type == 0 && regContextPane > 0) {
        auto addNewSub = [&] {
            MenuItems sub;
            sub.add(RegNewKey, L"项 (子键)");
            sub.line();
            sub.add(RegNewSz, L"字符串值 (REG_SZ)");
            sub.add(RegNewExpandSz, L"可扩充字符串值 (REG_EXPAND_SZ)");
            sub.add(RegNewDword, L"DWORD (32 位) 值");
            sub.add(RegNewQword, L"QWORD (64 位) 值");
            sub.add(RegNewMultiSz, L"多字符串值 (REG_MULTI_SZ)");
            sub.add(RegNewBinary, L"二进制值 (REG_BINARY)");
            m.sub(L"新建", sub);
        };
        const bool hasNode = reg.currentNode() != nullptr;
        const bool canEditKey = hasNode && reg.currentNode()->parent != nullptr;
        if (regContextPane == 1) {
            addNewSub();
            m.line();
            m.add(RegRenameKey, L"重命名子项", canEditKey);
            m.add(RegDeleteKey, L"删除子项\tDelete", canEditKey);
            m.line();
            m.add(RegCopyPath, L"复制完整键路径", hasNode);
            m.add(RegExport, L"导出此项 (.reg)...", hasNode);
            m.add(RegOpenRegedit, L"在系统注册表编辑器中打开", hasNode);
            m.line();
            m.add(Refresh, L"刷新\tF5");
        } else {
            const auto* val = reg.currentValue();
            if (val) {
                m.add(RegEditVal, L"修改数值...\tEnter");
                m.add(RegRenameVal, L"重命名数值", !val->isDefault);
                m.add(RegDeleteVal, L"删除数值\tDelete", !val->isDefault || val->isSet);
                m.line();
                m.add(RegCopyVal, L"复制数值数据");
                m.add(RegCopyPath, L"复制键路径");
                m.line();
            }
            addNewSub();
            m.line();
            m.add(Refresh, L"刷新\tF5");
        }
    } else if (type == More || !row || !grid()) {
        if (type == More) {
            refreshIntegration();
            refreshBlockedApps();
        }
        if (page() == Processes || page() == Users) {
            units();
            if (page() == Processes) m.add(Grouping, L"按类型分组", true, table.grouped);
            m.add(Expand, L"全部展开");
            m.add(Collapse, L"全部折叠");
            m.line();
        }
        if (page() == History) m.add(AllHistory, L"显示所有进程的历史记录", true, table.allHistory);
        if (page() == Startups) m.add(StartupOptions, L"打开启动应用设置");
        if (page() == Services) m.add(OpenServices, L"打开服务");
        if (page() == Users) m.add(AccountSettings, L"管理用户帐户");
        if (page() == Performance) {
            if (perf.selected == 0) {
                auto hw = table.frame.hardware;
                const bool ready = hw && !hw->devices.empty() && hw->devices.front().charts.size() > 1;
                const bool cores = ready && hw->devices.front().charts.size() > 2;
                const bool kernel = ready && !hw->devices.front().charts[1].secondary.empty();
                MenuItems charts;
                charts.add(Overall, L"总利用率", true, !cores || !perf.logical);
                charts.add(Logical, L"逻辑处理器", cores, cores && perf.logical);
                m.sub(L"更改图形为", charts);
                m.add(KernelTime, L"显示内核时间", kernel, kernel && perf.kernel);
            }
            m.add(Summary, L"图形摘要视图", true, perf.summary);
            if (auto hw = table.frame.hardware) {
                MenuItems devices;
                for (int i = 0; i < int(hw->devices.size()); ++i)
                    devices.add(SelectDevice + i, hw->devices[i].name, true, perf.selected == i);
                m.sub(L"查看", devices);
            }
            m.add(Copy, L"复制\tCtrl+C");
            m.line();
        }
        if (grid()) {
            MenuItems cols;
            columns(cols);
            m.sub(L"选择列", cols);
        }
        m.add(Refresh, L"立即刷新\tF5");
        MenuItems speeds;
        speed(speeds);
        m.sub(L"实时更新速度", speeds);
        m.add(Topmost, L"置于顶层", true, options.top);
        m.line();
        m.add(Resmon, L"资源监视器");
        m.add(WindowsManager, L"打开系统任务管理器");
        m.add(ManageNetBlocks,
              blockedExes.empty() ? L"已禁网程序管理..."
                                  : (L"已禁网程序管理 (" + to_wstring(blockedExes.size()) + L")..."));
        if (!integration.installed) {
            m.line();
            m.add(QuickInstall, L"快速安装到本机...");
        } else if (integration.updateAvailable) {
            m.line();
            m.add(QuickInstall, L"更新已安装版本...");
        }
        if (!elevated) m.add(Admin, L"以管理员身份运行");
    } else {
        const Str rowPath = row->path();
        const bool canNetControl = !rowPath.empty() && !isProtectedNetworkExe(rowPath) && !busy;
        const bool isNetBlocked = !rowPath.empty() && isBlockedPath(rowPath);
        const bool clickedNetCol = (contextField == Network || contextField == NetTotal);
        if (clickedNetCol && !rowPath.empty()) {
            m.add(ToggleNetBlock,
                  isNetBlocked ? L"恢复联网（解除防火墙拦截）" : L"禁止联网（关闭网络访问权限）",
                  canNetControl || isNetBlocked, isNetBlocked);
            m.add(ManageNetBlocks,
                  blockedExes.empty() ? L"管理已禁网程序..."
                                      : (L"管理已禁网程序 (" + to_wstring(blockedExes.size()) + L")..."));
            m.line();
        }
        if (row->count) m.add(Toggle, row->expanded ? L"折叠" : L"展开");
        if (p) {
            bool allowed = p->pid != GetCurrentProcessId() && !p->critical && !busy;
            if (p->window) {
                m.add(SwitchTo, L"切换至", allowed);
                m.add(RestoreApp, L"还原", allowed);
                m.add(MinApp, L"最小化", allowed);
                m.add(MaxApp, L"最大化", allowed);
                m.line();
            }
            if (isShell(p)) m.add(RestartShell, L"重新启动", allowed);
            m.add(EndTask, L"结束任务\tDelete", allowed);
            if (!row->count) m.add(EndTree, L"结束进程树", allowed);
            m.add(Eco, L"效率模式", allowed && !row->count, p->eco);
            if (!clickedNetCol && !rowPath.empty()) {
                m.add(ToggleNetBlock, isNetBlocked ? L"恢复联网（已禁止）" : L"禁止联网",
                      canNetControl || isNetBlocked, isNetBlocked);
            }
            m.line();
            if (!row->count) {
                MenuItems pr;
                for (int i = 0; i < 6; ++i)
                    pr.add(PriorityCmd + i, priorityName(priorities[i]), allowed, p->priority == priorities[i]);
                m.sub(L"设置优先级", pr);
                m.add(SetAffinity, L"设置相关性", allowed);
                m.add(WaitChain, L"分析等待链", !busy);
                m.line();
            }
            if (hasResources(page())) units();
            if (page() != Details) m.add(DetailsOf, L"转到详细信息");
            m.add(ServicesOf, L"转到服务");
        } else if (auto service = row->service) {
            bool stop = (service->controls & SERVICE_ACCEPT_STOP) && !busy;
            m.add(Start, L"启动", service->state == SERVICE_STOPPED && !busy);
            m.add(Stop, L"停止", stop);
            m.add(Restart, L"重新启动", stop);
            if (service->controls & SERVICE_ACCEPT_PAUSE_CONTINUE)
                m.add(service->state == SERVICE_PAUSED ? ResumeService : PauseService,
                      service->state == SERVICE_PAUSED ? L"继续" : L"暂停", !busy);
            m.line();
            m.add(OpenServices, L"打开服务");
            m.add(DetailsOf, L"转到详细信息", service->pid != 0);
        } else if (auto startup = row->startup) {
            m.add(Enable, startup->enabled ? L"禁用" : L"启用", startup->canChange && !busy);
            if (startup->key.starts_with(L"CU.Run") || startup->key.starts_with(L"LM.Run"))
                m.add(RegLocateStartup, L"在注册表中定位");
            m.add(StartupOptions, L"打开启动应用设置");
        } else if (auto session = row->session) {
            DWORD own = 0;
            ProcessIdToSessionId(GetCurrentProcessId(), &own);
            bool available = session->id != own && !busy;
            m.add(Disconnect, L"断开连接", available);
            m.add(Logoff, L"注销", available);
            m.add(AccountSettings, L"管理用户帐户");
        }
        m.line();
        if (!row->session) {
            if (!row->service) m.add(Location, L"打开文件所在的位置", !row->path().empty());
            m.add(SearchWeb, L"联机搜索");
            if (!row->service) m.add(Properties, L"属性\tAlt+Enter", !row->path().empty());
        }
        if (p) m.add(CopyPid, L"复制 PID");
        m.add(Copy, L"复制\tCtrl+C");
    }
    ClientToScreen(hwnd, &client);
    ++modal;
    int cmd = TrackPopupMenuEx(m.menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | (type == More ? TPM_RIGHTALIGN : 0),
                               client.x, client.y, hwnd, nullptr);
    DestroyMenu(m.menu);
    if (cmd) {
        if (type == Exit && cmd == RestoreApp) {
            restoreFromTray();
        } else
            doCommand(cmd);
    }
    --modal;
    if (!modal && defer) update();
}
void Window::doCommand(int cmd) {
    auto& l = table.layout();
    if (cmd >= UnitSelect && cmd < UnitSelect + 6) {
        table.percentages[(cmd - UnitSelect) / 2] = (cmd - UnitSelect) % 2 != 0;
        table.rebuild();
        saveOptions();
        repaint();
        return;
    }
    if (cmd >= Navigate && cmd < Navigate + PageCount) {
        changePage(Page(cmd - Navigate));
        return;
    }
    if (cmd >= Header && cmd < Header + int(l.columns.size())) {
        const int prevScroll = l.scroll;
        table.order(l.columns[cmd - Header].id);
        if (hwnd && prevScroll > 0) {
            anim.scrollY.snap(double(prevScroll));
            anim.scrollY.setTarget(0.0);
            l.scroll = prevScroll;
            anim.vBarActivity = 0.55;
        } else {
            anim.scrollY.snap(0.0);
        }
        saveOptions();
        kickAnimation();
        repaint();
        return;
    }
    if (cmd >= ColumnCmd && cmd < ColumnCmd + int(l.columns.size())) {
        auto& col = l.columns[cmd - ColumnCmd];
        if (col.id != Name) col.visible = !col.visible;
        if (!col.visible && l.sort == col.id) table.order(Name);
        anim.colAnimIndex = -1;
        layout();
        syncScrollSpringsToLayout();
        saveOptions();
        return;
    }
    if (cmd >= RegBookmark && cmd < RegBookmark + int(RegistryView::bookmarks().size())) {
        reg.navigateTo(RegistryView::bookmarks()[cmd - RegBookmark].path);
        syncRegPathBox();
        saveOptions();
        kickAnimation();
        repaint();
        return;
    }
    if (cmd >= SelectDevice && table.frame.hardware) {
        perf.select(cmd - SelectDevice, *table.frame.hardware);
        saveOptions();
        kickAnimation();
        repaint();
        return;
    }
    if (cmd >= Speed && cmd < Speed + 4) {
        options.rate = cmd - Speed;
        configure();
        saveOptions();
        repaint();
        return;
    }
    if (cmd >= Theme && cmd < Theme + 3) {
        options.theme = cmd - Theme;
        style();
        saveOptions();
        return;
    }
    if (cmd >= DefaultPage && cmd < DefaultPage + Settings) {
        options.initial = cmd - DefaultPage;
        saveOptions();
        repaint();
        return;
    }
    if (cmd == More || cmd == SpeedSelect || cmd == ThemeSelect || cmd == DefaultSelect) {
        for (auto h : hits)
            if (h.cmd == cmd) {
                popup(cmd, {h.rect.right - (cmd == More ? 0 : px(224)), h.rect.bottom});
                break;
            }
        return;
    }
    ++modal;
    auto execute = [&] {
        if (cmd == Menu) {
            options.narrow = !options.narrow;
            layout();
            saveOptions();
            return;
        }
        if (cmd == Minimize) {
            ShowWindow(hwnd, SW_MINIMIZE);
            return;
        }
        if (cmd == Maximize) {
            ShowWindow(hwnd, IsZoomed(hwnd) ? SW_RESTORE : SW_MAXIMIZE);
            return;
        }
        if (cmd == Close || cmd == Exit) {
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
            return;
        }
        if (cmd == SearchBox && (grid() || page() == Registry)) {
            SetFocus(search);
            SendMessageW(search, EM_SETSEL, 0, -1);
            return;
        }
        if (cmd == ClearSearch) {
            SetWindowTextW(search, L"");
            SetFocus(search);
            return;
        }
        if (cmd == Refresh) {
            if (page() == Registry) {
                reg.refreshCurrent();
                syncRegPathBox();
            } else {
                refreshBlockedApps();
                monitor.refresh();
            }
            return;
        }
        if (cmd == DefaultColumns) {
            anim.colAnimIndex = -1;
            l = Table().layouts[page()];
            table.rebuild();
            syncScrollSpringsToLayout();
            saveOptions();
            return;
        }
        if (cmd == Overall || cmd == Logical) {
            perf.logical = cmd == Logical;
            perf.summary = false;
            perf.onThemeOrPageEnter();
            saveOptions();
            kickAnimation();
            return;
        }
        if (cmd == KernelTime) {
            perf.kernel = !perf.kernel;
            saveOptions();
            kickAnimation();
            return;
        }
        if (cmd == Summary) {
            perf.summary = !perf.summary;
            perf.onThemeOrPageEnter();
            saveOptions();
            kickAnimation();
            return;
        }
        if (cmd == Topmost) {
            options.top = !options.top;
            SetWindowPos(hwnd, options.top ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            saveOptions();
            kickAnimation();
            return;
        }
        if (cmd == MinimizeOnUse) {
            options.minOnUse = !options.minOnUse;
            saveOptions();
            kickAnimation();
            return;
        }
        if (cmd == HideOnMinimize) {
            options.hide = !options.hide;
            saveOptions();
            kickAnimation();
            return;
        }
        if (cmd == PromptEco) {
            options.promptEco = !options.promptEco;
            saveOptions();
            kickAnimation();
            return;
        }
        if (cmd == Grouping) {
            table.grouped = !table.grouped;
            table.rebuild();
            saveOptions();
            kickAnimation();
            return;
        }
        if (cmd == AllHistory) {
            table.allHistory = !table.allHistory;
            table.rebuild();
            saveOptions();
            kickAnimation();
            return;
        }
        if (cmd == ClearUsage) {
            if (confirm(L"删除使用历史记录？", L"这将清除应用的资源使用记录。", L"删除")) monitor.refresh(true);
            return;
        }
        if (cmd == Expand || cmd == Collapse) {
            table.expandAll(cmd == Expand);
            return;
        }
        if (cmd == RunNew) {
            runDialog(hwnd);
            monitor.refresh();
            return;
        }
        if (cmd == OpenServices) {
            systemFile(hwnd, L"services.msc");
            return;
        }
        if (cmd == StartupOptions) {
            shell(hwnd, L"ms-settings:startupapps");
            return;
        }
        if (cmd == AccountSettings) {
            shell(hwnd, L"ms-settings:otherusers");
            return;
        }
        if (cmd == WindowsManager) {
            auto r = launchSystemTaskMgr(hwnd);
            if (r.error && r.error != ERROR_CANCELLED) showError(hwnd, r.detail, r.error);
            return;
        }
        if (cmd == Resmon) {
            systemFile(hwnd, L"resmon.exe");
            return;
        }
        if (cmd == QuickInstall) {
            quickInstallFlow();
            return;
        }
        if (cmd == UninstallApp) {
            uninstallFlow();
            return;
        }
        if (cmd == OpenInstallDir) {
            openInstallFolder();
            return;
        }
        if (cmd == ToggleAutostart) {
            refreshIntegration();
            const bool next = !integration.autostart;
            const Str target = integration.installed ? integration.installedExe : integration.currentExe;
            auto r = setAutostart(next, target, options.preferAdmin, hwnd);
            if (r.error && r.error != ERROR_CANCELLED) showError(hwnd, r.detail, r.error);
            refreshIntegration();
            kickAnimation();
            return;
        }
        if (cmd == TogglePreferAdmin) {
            const bool next = !options.preferAdmin;
            options.preferAdmin = next;
            saveOptions();
            if (next) {
                if (!elevated) {
                    wchar_t path[32768];
                    if (GetModuleFileNameW(nullptr, path, 32768)) {
                        SHELLEXECUTEINFOW exec{sizeof(exec)};
                        exec.fMask = SEE_MASK_FLAG_NO_UI;
                        exec.hwnd = hwnd;
                        exec.lpVerb = L"runas";
                        exec.lpFile = path;
                        exec.lpParameters = L"--elevated-upgrade --no-auto-elevate";
                        exec.nShow = SW_SHOWNORMAL;
                        if (!ShellExecuteExW(&exec)) {
                            const DWORD err = GetLastError();
                            if (err == ERROR_CANCELLED) {
                                options.preferAdmin = false;
                                saveOptions();
                            } else {
                                showError(hwnd, L"无法切换至管理员模式。", err);
                            }
                        }
                    }
                } else {
                    auto r = syncAutostartElevation(hwnd, true);
                    if (r.error && r.error != ERROR_CANCELLED) showError(hwnd, r.detail, r.error);
                    refreshIntegration();
                }
            } else {
                auto r = syncAutostartElevation(hwnd, false);
                if (r.error && r.error != ERROR_CANCELLED) showError(hwnd, r.detail, r.error);
                refreshIntegration();
            }
            kickAnimation();
            return;
        }
        if (cmd == ToggleReplaceTaskMgr) {
            refreshIntegration();
            if (integration.replacedTaskMgr) {
                auto r = setReplaceSystemTaskMgr(hwnd, false);
                if (r.error && r.error != ERROR_CANCELLED) showError(hwnd, r.detail, r.error);
                refreshIntegration();
                kickAnimation();
                return;
            }
            if (!integration.externalDebugger.empty()) {
                Str msg = L"系统任务管理器当前已被以下程序接管：\n" + integration.externalDebugger +
                          L"\n\n是否切换为当前任务管理器？";
                if (!confirm(L"覆盖现有任务管理器替换项？", msg, L"确认替换")) return;
            }
            Str targetExe = integration.installed ? integration.installedExe : integration.currentExe;
            if (!integration.installed) {
                TASKDIALOG_BUTTON btns[] = {
                    {301, L"快速安装并替换系统任务管理器（推荐）\n先复制到固定用户程序目录再接管 Ctrl+Shift+Esc，防止移动或删除当前文件后快捷键失效"},
                    {302, L"仅使用当前文件位置替换\n直接以当前路径接管 Ctrl+Shift+Esc（之后请勿删除或移动本文件）"},
                };
                TASKDIALOGCONFIG cfg{sizeof(cfg)};
                cfg.hwndParent = hwnd;
                cfg.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW |
                              TDF_USE_COMMAND_LINKS | TDF_SIZE_TO_CONTENT;
                cfg.pszWindowTitle = L"替换系统任务管理器";
                cfg.pszMainInstruction = L"建议先快速安装到固定目录";
                cfg.pszContent =
                    L"当前程序正以便携模式运行。若后续移动或删除了便携文件，直接替换可能导致 Ctrl+Shift+Esc 无法打开。";
                cfg.pszMainIcon = TD_INFORMATION_ICON;
                cfg.cButtons = _countof(btns);
                cfg.pButtons = btns;
                cfg.dwCommonButtons = TDCBF_CANCEL_BUTTON;
                int choice = 0;
                if (FAILED(TaskDialogIndirect(&cfg, &choice, nullptr, nullptr)) || (choice != 301 && choice != 302))
                    return;
                if (choice == 301) {
                    auto ir = installApp(false, integration.autostart);
                    if (ir.error) {
                        showError(hwnd, ir.detail, ir.error);
                        return;
                    }
                    targetExe = defaultInstalledExe();
                }
            }
            auto r = setReplaceSystemTaskMgr(hwnd, true, targetExe);
            if (r.error && r.error != ERROR_CANCELLED) showError(hwnd, r.detail, r.error);
            refreshIntegration();
            kickAnimation();
            return;
        }
        if (cmd == Admin && !elevated) {
            options.preferAdmin = true;
            saveOptions();
            wchar_t path[32768];
            if (GetModuleFileNameW(nullptr, path, 32768)) {
                SHELLEXECUTEINFOW exec{sizeof(exec)};
                exec.fMask = SEE_MASK_FLAG_NO_UI;
                exec.hwnd = hwnd;
                exec.lpVerb = L"runas";
                exec.lpFile = path;
                exec.lpParameters = L"--elevated-upgrade --no-auto-elevate";
                exec.nShow = SW_SHOWNORMAL;
                if (!ShellExecuteExW(&exec)) {
                    const DWORD err = GetLastError();
                    if (err == ERROR_CANCELLED) {
                        options.preferAdmin = false;
                        saveOptions();
                    } else {
                        showError(hwnd, L"无法以管理员身份运行。", err);
                    }
                }
            }
            return;
        }
        if (cmd == RestoreDefaults) {
            if (confirm(L"重置所有设置？", L"YuoTaskManager 设置将还原为默认值。", L"重置")) {
                options = {};
                table.layouts = Table().layouts;
                table.grouped = true;
                table.allHistory = false;
                table.percentages = {};
                table.expanded.clear();
                perf = PerformanceView{};
                reg.setSavedLayout(290, 220, 124, L"HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run");
                SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                style();
                layout();
                configure();
                saveOptions();
            }
            return;
        }
        if (cmd == ManageNetBlocks) {
            blockedAppsDialog(hwnd);
            refreshBlockedApps();
            return;
        }
        if (cmd == RegNewKey || cmd == RegRenameKey || cmd == RegDeleteKey || cmd == RegNewSz ||
            cmd == RegNewExpandSz || cmd == RegNewDword || cmd == RegNewQword || cmd == RegNewMultiSz ||
            cmd == RegNewBinary || cmd == RegEditVal || cmd == RegRenameVal || cmd == RegDeleteVal ||
            cmd == RegCopyPath || cmd == RegCopyVal || cmd == RegExport || cmd == RegOpenRegedit) {
            Result r{};
            if (cmd == RegNewKey)
                r = reg.createSubKeyInteractive(hwnd);
            else if (cmd == RegRenameKey)
                r = reg.renameSubKeyInteractive(hwnd);
            else if (cmd == RegDeleteKey)
                r = reg.deleteSubKeyInteractive(hwnd);
            else if (cmd == RegNewSz)
                r = reg.createValueInteractive(hwnd, REG_SZ);
            else if (cmd == RegNewExpandSz)
                r = reg.createValueInteractive(hwnd, REG_EXPAND_SZ);
            else if (cmd == RegNewDword)
                r = reg.createValueInteractive(hwnd, REG_DWORD);
            else if (cmd == RegNewQword)
                r = reg.createValueInteractive(hwnd, REG_QWORD);
            else if (cmd == RegNewMultiSz)
                r = reg.createValueInteractive(hwnd, REG_MULTI_SZ);
            else if (cmd == RegNewBinary)
                r = reg.createValueInteractive(hwnd, REG_BINARY);
            else if (cmd == RegEditVal)
                r = reg.editSelectedValueInteractive(hwnd);
            else if (cmd == RegRenameVal)
                r = reg.renameSelectedValueInteractive(hwnd);
            else if (cmd == RegDeleteVal)
                r = reg.deleteSelectedValueInteractive(hwnd);
            else if (cmd == RegCopyPath)
                copyText(hwnd, reg.currentFullPath());
            else if (cmd == RegCopyVal) {
                if (const auto* val = reg.currentValue()) copyText(hwnd, val->displayData);
            } else if (cmd == RegExport)
                r = reg.exportCurrentKey(hwnd);
            else if (cmd == RegOpenRegedit)
                r = reg.openInSystemRegedit(hwnd);

            if (r.error) showError(hwnd, r.detail, r.error);
            syncRegPathBox();
            kickAnimation();
            return;
        }
        if (cmd == Copy && page() == Registry) {
            if (!reg.treeFocused && reg.currentValue()) {
                const auto* v = reg.currentValue();
                copyText(hwnd, (v->isDefault ? Str(L"(默认)") : v->name) + L"\t" + v->typeLabel + L"\t" +
                                   v->displayData);
            } else {
                copyText(hwnd, reg.currentFullPath());
            }
            return;
        }
        if (cmd == Copy && page() == Performance) {
            auto h = table.frame.hardware;
            if (h && perf.selected >= 0 && perf.selected < int(h->devices.size())) {
                auto& device = h->devices[perf.selected];
                Str s = device.name + L"\t" + device.model + L"\r\n";
                for (auto list : {&device.stats, &device.details})
                    for (auto& [k, v] : *list)
                        s += k + L"\t" + v + L"\r\n";
                copyText(hwnd, s);
            }
            return;
        }
        auto row = table.selected();
        if (!row) return;
        auto p = row->process;
        if (cmd == ToggleNetBlock) {
            const Str targetPath = row->path();
            if (targetPath.empty()) return;
            const bool blocked = isBlockedPath(targetPath);
            if (!blocked) {
                if (isProtectedNetworkExe(targetPath)) {
                    showError(hwnd, L"为防止破坏系统核心网络功能，不允许禁止该系统关键进程联网。",
                              ERROR_ACCESS_DENIED);
                    return;
                }
                const Str norm = normalizeExePath(targetPath);
                if (norm.find(L"\\windows\\") != Str::npos) {
                    if (!confirm(L"禁止系统目录下的程序联网？",
                                 L"目标路径：\n" + targetPath +
                                     L"\n\n该程序位于 Windows 目录，禁用其网络访问可能影响部分系统功能。",
                                 L"仍然禁止联网"))
                        return;
                }
            }
            auto r = setAppNetworkBlocked(hwnd, targetPath, !blocked);
            if (r.error && r.error != ERROR_CANCELLED) showError(hwnd, r.detail, r.error);
            refreshBlockedApps();
            return;
        }
        if (cmd == RegLocateStartup && row->startup) {
            Str regPath;
            if (row->startup->key.starts_with(L"CU.Run"))
                regPath = L"HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run";
            else if (row->startup->key.starts_with(L"LM.Run32"))
                regPath = L"HKEY_LOCAL_MACHINE\\SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Run";
            else if (row->startup->key.starts_with(L"LM.Run"))
                regPath = L"HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run";
            if (!regPath.empty()) {
                changePage(Registry);
                reg.navigateTo(regPath);
                syncRegPathBox();
                saveOptions();
                kickAnimation();
            }
            return;
        }
        if (cmd == Toggle && row->count) {
            table.toggle(row->key);
            return;
        }
        if (cmd == Location) {
            fileLocation(row->path());
            return;
        }
        if (cmd == Properties) {
            if (!row->path().empty()) fileProperties(row->path());
            return;
        }
        if (cmd == SearchWeb) {
            searchWeb(p ? p->exe : row->name);
            return;
        }
        if (cmd == CopyPid && p) {
            copyText(hwnd, to_wstring(p->pid));
            return;
        }
        if (cmd == Copy) {
            Str data;
            for (auto& col : l.columns)
                if (col.visible) {
                    if (!data.empty()) data += L"\t";
                    data += row->cell(col.id);
                }
            copyText(hwnd, data);
            return;
        }
        if (cmd == DetailsOf) {
            DWORD id = p ? p->pid : row->service ? row->service->pid : 0;
            U64 created = p ? p->created : 0;
            if (id) {
                changePage(Details);
                for (int i = 0; i < int(table.rows.size()); ++i) {
                    auto item = table.rows[i].process;
                    if (item && item->pid == id && (!created || item->created == created)) {
                        select(i);
                        return;
                    }
                }
            }
            showError(hwnd, L"找不到该进程。", ERROR_NOT_FOUND);
            return;
        }
        if (cmd == ServicesOf && p) {
            auto id = L"PID: " + to_wstring(p->pid);
            changePage(Services);
            SetWindowTextW(search, id.c_str());
            return;
        }
        if (busy) return;
        if (cmd == Enable && row->startup && row->startup->canChange) {
            auto item = *row->startup;
            perform([item] { return Result{changeStartup(item, !item.enabled), L"无法更改启动应用的状态。"}; });
            return;
        }
        if (cmd >= Start && cmd <= ResumeService && row->service) {
            Service s = *row->service;
            const wchar_t* labels[] = {L"启动", L"停止", L"重新启动", L"暂停", L"继续"};
            Str action = labels[cmd - Start];
            if ((cmd == Stop || cmd == Restart || cmd == PauseService) &&
                !confirm(action + L"“" + s.name + L"”？", L"依赖此服务的应用可能会受到影响。", action))
                return;
            perform([s, action, cmd] {
                return Result{controlService(s, ServiceAction(cmd - Start)),
                              L"无法" + action + L"服务“" + s.name + L"”。"};
            });
            return;
        }
        if ((cmd == Disconnect || cmd == Logoff) && row->session) {
            Session session = *row->session;
            bool out = cmd == Logoff;
            if (confirm((out ? L"注销“" : L"断开“") + session.user + L"”？",
                        out ? L"此用户未保存的数据将会丢失。" : L"此用户的应用将继续运行。",
                        out ? L"注销" : L"断开连接"))
                perform([session, out] {
                    return Result{disconnectUser(session, out), L"无法更改用户会话状态。"};
                });
            return;
        }
        if (!p) return;
        if (cmd == WaitChain) {
            perform([item = *p, s = table.frame.snapshot] { return waitChain(item, *s); });
            return;
        }
        if (p->critical || p->pid == GetCurrentProcessId()) return;
        if (cmd == SetAffinity) {
            affinityDialog(hwnd, *p);
            return;
        }
        if (cmd == SwitchTo || cmd == RestoreApp || cmd == MinApp || cmd == MaxApp) {
            Action op = cmd == SwitchTo ? Action::Switch
                        : cmd == MinApp ? Action::Minimize
                        : cmd == MaxApp ? Action::Maximize
                                        : Action::Restore;
            auto reply = processAction(op, *p);
            if (reply.error)
                showError(hwnd, reply.detail, reply.error);
            else if (cmd == SwitchTo && options.minOnUse)
                ShowWindow(hwnd, SW_MINIMIZE);
            return;
        }
        Action op;
        DWORD_PTR arg = 0;
        std::vector<Target> children;
        if (cmd == EndTask || cmd == EndTree) {
            if (cmd == EndTask && isShell(p)) {
                doCommand(RestartShell);
                return;
            }
            if (cmd == EndTree)
                children = descendants(*table.frame.snapshot, *p);
            else if (row->count) {
                // Only include the matching instances displayed under this row.
                auto tree = descendants(*table.frame.snapshot, *p);
                for (auto t : tree)
                    for (auto q : row->members)
                        if (q->pid == t.pid && q->created == t.created) children.push_back(t);
            }
            op = children.empty() ? Action::End : Action::EndTree;
            Str label = cmd == EndTree ? L"结束进程树" : L"结束任务";
            Str message = L"如果结束此进程，你将丢失所有未保存的数据。";
            if (!children.empty()) message += L"\n将结束 " + to_wstring(children.size() + 1) + L" 个进程。";
            if (!confirm(L"是否要结束“" + p->name + L"”(PID " + to_wstring(p->pid) + L")？", message, label))
                return;
        } else if (cmd == RestartShell) {
            if (!confirm(L"重新启动 Windows 资源管理器？", L"桌面和任务栏将暂时消失。", L"重新启动")) return;
            op = Action::RestartExplorer;
        } else if (cmd == Eco) {
            if (row->count) return;
            op = Action::Efficiency;
            arg = !p->eco;
            if (arg && options.promptEco &&
                !confirm(L"为“" + p->name + L"”打开效率模式？",
                         L"效率模式将降低进程优先级，可能影响应用的稳定性。", L"打开效率模式"))
                return;
        } else if (cmd >= PriorityCmd && cmd < PriorityCmd + 6) {
            op = Action::Priority;
            arg = priorities[cmd - PriorityCmd];
            if (!confirm(L"要更改“" + p->exe + L"”的优先级吗？", L"更改某些进程的优先级可能导致系统不稳定。",
                         L"更改优先级"))
                return;
        } else
            return;
        perform([op, item = *p, children = std::move(children), arg] {
            return processAction(op, item, children, arg);
        });
    };
    execute();
    --modal;
    if (!modal && defer) update();
    repaint();
}
} // namespace tmgr
