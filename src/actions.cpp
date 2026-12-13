#include "model.h"
#include "action_ids.h"

#include <tlhelp32.h>
#include <restartmanager.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wrl/client.h>
#include <mutex>
#include <string_view>

#pragma comment(lib, "Advapi32.lib")
#pragma comment(lib, "Comctl32.lib")
#pragma comment(lib, "Ole32.lib")
#pragma comment(lib, "Rstrtmgr.lib")
#pragma comment(lib, "Shell32.lib")
#pragma comment(lib, "User32.lib")
#pragma comment(lib, "Uuid.lib")

namespace tmgr {
namespace {

struct CloseHandleDeleter {
    void operator()(HANDLE h) const { CloseHandle(h); }
};
using Handle = std::unique_ptr<void, CloseHandleDeleter>;

DWORD lastError() {
    const DWORD error = GetLastError();
    return error ? error : ERROR_GEN_FAILURE;
}

DWORD winError(HRESULT hr) {
    return HRESULT_FACILITY(hr) == FACILITY_WIN32 ? HRESULT_CODE(hr) : static_cast<DWORD>(hr);
}

U64 ticks(FILETIME time) {
    return (U64{time.dwHighDateTime} << 32) | time.dwLowDateTime;
}

Result checkLive(HANDLE h) {
    const DWORD status = WaitForSingleObject(h, 0);
    if (status == WAIT_OBJECT_0) return {ERROR_NOT_FOUND, L"进程已退出，请刷新列表。"};
    if (status != WAIT_TIMEOUT) return {lastError(), L"无法确认进程是否仍在运行。"};
    BOOL critical = FALSE;
    if (!IsProcessCritical(h, &critical)) return {lastError(), L"无法确认进程是否为关键进程，已取消操作。"};
    if (critical) return {ERROR_ACCESS_DENIED, L"不允许操作系统关键进程。"};
    PROCESS_PROTECTION_LEVEL_INFORMATION level{};
    if (!GetProcessInformation(h, ProcessProtectionLevelInfo, &level, sizeof(level)))
        return {lastError(), L"无法确认进程保护级别，已取消操作。"};
    if (level.ProtectionLevel != PROTECTION_LEVEL_NONE)
        return {ERROR_ACCESS_DENIED, L"不允许操作受保护的进程。"};
    return {};
}

Result openChecked(Target target, DWORD access, Handle& handle) {
    if (target.pid == GetCurrentProcessId()) return {ERROR_ACCESS_DENIED, L"不允许操作任务管理器自身。"};
    if (target.pid <= 4) return {ERROR_ACCESS_DENIED, L"不允许操作系统保留进程。"};
    if (!target.created) return {ERROR_INVALID_DATA, L"缺少进程创建时间，无法确认进程身份。"};

    Handle h(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE | access, FALSE, target.pid));
    if (!h) {
        const DWORD error = lastError();
        if (error == ERROR_INVALID_PARAMETER) return {ERROR_NOT_FOUND, L"找不到该进程，它可能已退出。"};
        return {error, L"无法打开目标进程。"};
    }
    const DWORD pid = GetProcessId(h.get());
    if (!pid) return {lastError(), L"无法核对进程标识符。"};
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(h.get(), &created, &exited, &kernel, &user))
        return {lastError(), L"无法读取进程创建时间。"};
    if (pid != target.pid || ticks(created) != target.created)
        return {ERROR_NOT_FOUND, L"进程已退出或 PID 已重新分配，请刷新列表后再试。"};
    if (auto result = checkLive(h.get()); result.error) return result;
    handle = std::move(h);
    return {};
}

Result endOne(HANDLE h) {
    if (auto result = checkLive(h); result.error) return result;
    if (!TerminateProcess(h, 1)) return {lastError(), L"无法结束进程。"};
    // TerminateProcess is asynchronous. Wait before moving up to the parent.
    const DWORD wait = WaitForSingleObject(h, 2000);
    if (wait == WAIT_OBJECT_0) return {};
    return {wait == WAIT_TIMEOUT ? ERROR_TIMEOUT : lastError(), L"已请求结束进程，但未能确认它已退出。"};
}

Result endTree(HANDLE root, Target target, const std::vector<Target>& children) {
    if (children.empty()) return endOne(root);
    std::unordered_map<DWORD, size_t> order{{target.pid, children.size()}};
    std::vector<Handle> handles(children.size());
    for (size_t i = 0; i < children.size(); ++i) {
        if (!order.emplace(children[i].pid, i).second)
            return {ERROR_INVALID_DATA, L"进程树包含重复的 PID，未结束任何进程。"};
        auto result = openChecked(children[i], PROCESS_TERMINATE, handles[i]);
        if (result.error) {
            result.detail = L"进程树核验失败（PID " + std::to_wstring(children[i].pid) +
                            L"），未结束任何进程。\n" + result.detail;
            return result;
        }
    }

    // Every edge must lead to an older target later in the list. The only possible
    // endpoint is the root. Never add new processes outside the confirmed set.
    HANDLE raw = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (raw == INVALID_HANDLE_VALUE) return {lastError(), L"无法获取进程树快照。"};
    Handle snapshot(raw);
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (!Process32FirstW(raw, &entry)) return {lastError(), L"无法读取进程树快照。"};
    size_t matched = 0;
    do {
        auto child = order.find(entry.th32ProcessID);
        if (child == order.end() || child->first == target.pid) continue;
        auto parent = order.find(entry.th32ParentProcessID);
        if (parent == order.end() || parent->second <= child->second ||
            children[child->second].created <= (parent->first == target.pid ? target : children[parent->second]).created)
            return {ERROR_INVALID_DATA, L"进程树的父子关系或顺序已失效，未结束任何进程。请刷新列表。"};
        ++matched;
    } while (Process32NextW(raw, &entry));
    const DWORD error = GetLastError();
    if (error != ERROR_NO_MORE_FILES) return {error, L"进程树快照读取不完整。"};
    if (matched != children.size()) return {ERROR_NOT_FOUND, L"子进程已退出，未结束任何进程。请刷新列表。"};

    // Keep every verified handle alive across both phases, including the root.
    if (auto result = checkLive(root); result.error) return result;
    for (const auto& h : handles)
        if (auto result = checkLive(h.get()); result.error) return result;
    for (size_t i = 0; i <= children.size(); ++i) {
        const bool isRoot = i == children.size();
        auto result = endOne(isRoot ? root : handles[i].get());
        if (result.error) {
            const DWORD pid = isRoot ? target.pid : children[i].pid;
            result.detail = L"结束进程树时在 PID " + std::to_wstring(pid) + L" 处停止，已确认结束 " +
                            std::to_wstring(i) + L" 个进程。\n" + result.detail;
            return result;
        }
    }
    return {};
}

DWORD affinityMasks(HANDLE h, DWORD_PTR& current, DWORD_PTR& available) {
    USHORT count = 1, group = 0;
    if (!GetProcessGroupAffinity(h, &count, &group)) {
        const DWORD error = lastError();
        return error == ERROR_INSUFFICIENT_BUFFER ? ERROR_NOT_SUPPORTED : error;
    }
    DWORD_PTR selected = 0, active = 0;
    if (!GetProcessAffinityMask(h, &selected, &active)) return lastError();
    if (count != 1 || !selected || !active || (selected & ~active)) return ERROR_NOT_SUPPORTED;
    current = selected;
    available = active;
    return ERROR_SUCCESS;
}

Result setAffinity(HANDLE h, DWORD_PTR mask) {
    DWORD_PTR current{}, available{};
    if (DWORD error = affinityMasks(h, current, available)) return {error, L"无法读取当前处理器相关性。"};
    if (!mask || (mask & ~available)) return {ERROR_INVALID_PARAMETER, L"请至少选择一个可用的处理器。"};
    if (!SetProcessAffinityMask(h, mask)) return {lastError(), L"无法设置处理器相关性。"};
    return {};
}

Result setPriority(HANDLE h, DWORD_PTR value) {
    switch (value) {
    case IDLE_PRIORITY_CLASS: case BELOW_NORMAL_PRIORITY_CLASS: case NORMAL_PRIORITY_CLASS:
    case ABOVE_NORMAL_PRIORITY_CLASS: case HIGH_PRIORITY_CLASS: case REALTIME_PRIORITY_CLASS:
        break;
    default:
        return {ERROR_INVALID_PARAMETER, L"无效的进程优先级。"};
    }
    if (!SetPriorityClass(h, static_cast<DWORD>(value))) return {lastError(), L"无法更改进程优先级。"};
    const DWORD actual = GetPriorityClass(h);
    if (!actual) return {lastError(), L"无法确认新的进程优先级。"};
    if (actual != value) return {ERROR_ACCESS_DENIED, L"Windows 未采用所选优先级，请刷新列表查看实际值。"};
    return {};
}

Result setEfficiency(HANDLE h, DWORD_PTR enable) {
    if (enable > 1) return {ERROR_INVALID_PARAMETER, L"效率模式的参数无效。"};
    PROCESS_POWER_THROTTLING_STATE previous{};
    previous.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    if (!GetProcessInformation(h, ProcessPowerThrottling, &previous, sizeof(previous)))
        return {lastError(), L"无法读取电源节流策略，系统可能不支持效率模式。"};
    const DWORD priority = GetPriorityClass(h);
    if (!priority) return {lastError(), L"无法读取当前优先级。"};

    constexpr ULONG speed = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    auto next = previous; // Leave unrelated policies such as timer resolution intact.
    next.ControlMask |= speed;
    if (enable) next.StateMask |= speed;
    else next.StateMask &= ~speed;
    if (!SetProcessInformation(h, ProcessPowerThrottling, &next, sizeof(next)))
        return {lastError(), L"无法更改效率模式。"};

    // On disable, leave any separately selected non-idle priority alone.
    const DWORD requested = enable ? IDLE_PRIORITY_CLASS :
        ((previous.StateMask & speed) && priority == IDLE_PRIORITY_CLASS ? NORMAL_PRIORITY_CLASS : priority);
    if (requested != priority && !SetPriorityClass(h, requested)) {
        const DWORD error = lastError();
        if (!SetProcessInformation(h, ProcessPowerThrottling, &previous, sizeof(previous)))
            return {error, L"优先级设置失败，电源节流策略也未能还原，请刷新列表。"};
        return {error, L"无法更改优先级，已还原原有电源节流策略。"};
    }
    return {};
}

bool ownsWindow(DWORD pid, HWND window) {
    DWORD actual = 0;
    return window && GetWindowThreadProcessId(window, &actual) && actual == pid;
}

Result windowAction(Action action, const Process& process) {
    HWND window = process.window;
    if (!ownsWindow(process.pid, window)) return {ERROR_INVALID_WINDOW_HANDLE, L"此进程的窗口已关闭或发生变化。"};
    if (action != Action::Switch || IsIconic(window)) {
        const int show = action == Action::Minimize ? SW_MINIMIZE :
                         action == Action::Maximize ? SW_MAXIMIZE : SW_RESTORE;
        if (!ShowWindowAsync(window, show)) return {ERROR_GEN_FAILURE, L"无法更改窗口状态。"};
    }
    if (action == Action::Switch) {
        if (!ownsWindow(process.pid, window)) return {ERROR_INVALID_WINDOW_HANDLE, L"窗口已发生变化。"};
        if (!SetForegroundWindow(window)) return {ERROR_ACCESS_DENIED, L"Windows 未允许将此窗口切换到前台。"};
    }
    return {};
}

Result imagePath(HANDLE process, Str& path) {
    DWORD size = 32768;
    path.resize(size);
    if (!QueryFullProcessImageNameW(process, 0, path.data(), &size))
        return {lastError(), L"无法获取进程的可执行文件路径。"};
    path.resize(size);
    return {};
}

Result restartExplorer(HANDLE process, Target target) {
    static std::mutex restart;
    std::unique_lock lock(restart, std::try_to_lock);
    if (!lock) return {ERROR_BUSY, L"资源管理器正在重启，请稍候。"};

    DWORD ownSession{}, session{};
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &ownSession) ||
        !ProcessIdToSessionId(target.pid, &session)) return {lastError(), L"无法核对桌面会话。"};
    if (session != ownSession || !ownsWindow(target.pid, GetShellWindow()))
        return {ERROR_ACCESS_DENIED, L"只能重启当前会话中管理桌面的 Windows 资源管理器。"};
    Str path;
    if (auto result = imagePath(process, path); result.error) return result;
    wchar_t windows[MAX_PATH];
    const UINT size = GetSystemWindowsDirectoryW(windows, MAX_PATH);
    if (!size) return {lastError(), L"无法获取 Windows 目录。"};
    if (size >= MAX_PATH) return {ERROR_INSUFFICIENT_BUFFER, L"Windows 目录路径过长。"};
    Str expected(windows, size);
    if (expected.back() != L'\\') expected += L'\\';
    expected += L"explorer.exe";
    if (CompareStringOrdinal(path.c_str(), -1, expected.c_str(), -1, TRUE) != CSTR_EQUAL)
        return {ERROR_ACCESS_DENIED, L"桌面程序不是系统目录中的 Windows 资源管理器。"};

    // Restart Manager cannot restore an elevated process.
    HANDLE rawToken{};
    if (!OpenProcessToken(process, TOKEN_QUERY, &rawToken)) return {lastError(), L"无法核对资源管理器的权限。"};
    Handle token(rawToken);
    TOKEN_ELEVATION elevation{};
    DWORD bytes{};
    if (!GetTokenInformation(token.get(), TokenElevation, &elevation, sizeof(elevation), &bytes))
        return {lastError(), L"无法确认资源管理器的权限。"};
    if (elevation.TokenIsElevated) return {ERROR_NOT_SUPPORTED, L"Windows 无法安全重启已提升权限的桌面进程。"};

    DWORD id{};
    wchar_t key[CCH_RM_SESSION_KEY + 1]{};
    if (DWORD error = RmStartSession(&id, 0, key)) return {error, L"无法启动 Windows 重启管理器。"};
    struct SessionGuard {
        DWORD id;
        ~SessionGuard() { RmEndSession(id); }
    } guard{id};
    RM_UNIQUE_PROCESS app{target.pid, {static_cast<DWORD>(target.created), static_cast<DWORD>(target.created >> 32)}};
    if (DWORD error = RmRegisterResources(id, 0, nullptr, 1, &app, 0, nullptr))
        return {error, L"无法为重启登记资源管理器。"};
    RM_PROCESS_INFO info{};
    UINT needed{}, count = 1;
    DWORD reasons{};
    if (DWORD error = RmGetList(id, &needed, &count, &info, &reasons))
        return {error, L"无法确认重启只影响所选资源管理器。"};
    if (count != 1 || reasons || info.ApplicationType != RmExplorer || !info.bRestartable ||
        info.TSSessionId != session || info.Process.dwProcessId != target.pid ||
        ticks(info.Process.ProcessStartTime) != target.created ||
        (info.AppStatus & (RmStatusShutdownMasked | RmStatusRestartMasked)))
        return {ERROR_NOT_SUPPORTED, L"Windows 未确认此桌面进程可以单独重启，未关闭资源管理器。"};
    if (auto result = checkLive(process); result.error) return result;
    if (!ownsWindow(target.pid, GetShellWindow())) return {ERROR_NOT_FOUND, L"桌面进程已经更换，请刷新列表。"};

    // Let Restart Manager handle both halves, even after a partial shutdown.
    // Never launch another explorer.exe if Windows already replaced the shell.
    const DWORD stopped = RmShutdown(id, RmShutdownOnlyRegistered, nullptr);
    DWORD replacement{};
    HWND shell = GetShellWindow();
    if (shell && GetWindowThreadProcessId(shell, &replacement) && replacement != target.pid) return {};
    const DWORD started = RmRestart(id, 0, nullptr);
    if (stopped) return {stopped, L"Windows 未能正常关闭资源管理器，请检查桌面状态。"};
    if (started) return {started, L"Windows 未能重启资源管理器。若桌面未恢复，可通过“新建任务”运行 explorer.exe。"};
    for (int i = 0; i < 100; ++i) {
        if (WaitForSingleObject(process, 0) == WAIT_OBJECT_0 && GetShellWindow()) return {};
        Sleep(100);
    }
    return {ERROR_TIMEOUT, L"在等待时间内未确认桌面恢复。若桌面仍未恢复，可通过“新建任务”运行 explorer.exe。"};
}

struct ShellApartment {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    ~ShellApartment() { if (SUCCEEDED(hr)) CoUninitialize(); }
};

DWORD shellOpen(HWND owner, const Str& file, const Str& arguments = {}, bool elevate = false) {
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI | SEE_MASK_UNICODE;
    info.hwnd = owner;
    info.lpVerb = elevate ? L"runas" : L"open";
    info.lpFile = file.c_str();
    info.lpParameters = arguments.empty() ? nullptr : arguments.c_str();
    info.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&info)) return lastError();
    return ERROR_SUCCESS;
}

Result searchUrl(const Str& name, Str& url) {
    // No command line, executable path, window title or other snapshot fields.
    if (name.empty() || name.find_first_not_of(L" \t") == Str::npos || name.find(L'\0') != Str::npos ||
        name.find_first_of(L"\\\r\n") != Str::npos || name.starts_with(L'/') || name.find(L":/") != Str::npos)
        return {ERROR_INVALID_NAME, L"只能搜索名称，不能搜索路径或网址。"};
    if (name.size() > 32767) return {ERROR_INVALID_NAME, L"搜索名称过长。"};
    const int size = static_cast<int>(name.size());
    const int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, name.data(), size, nullptr, 0, nullptr, nullptr);
    if (!bytes) return {lastError(), L"无法转换搜索名称。"};
    std::string utf8(bytes, '\0');
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, name.data(), size, utf8.data(), bytes, nullptr, nullptr))
        return {lastError(), L"无法转换搜索名称。"};
    constexpr wchar_t hex[] = L"0123456789ABCDEF";
    url = L"https://www.bing.com/search?q=";
    for (unsigned char c : utf8) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') url += static_cast<wchar_t>(c);
        else {
            url += L'%';
            url += hex[c >> 4];
            url += hex[c & 15];
        }
    }
    if (url.size() >= 32768) return {ERROR_INVALID_NAME, L"搜索网址过长。"};
    return {};
}

Result searchName(const Str& name) {
    Str url;
    if (auto result = searchUrl(name, url); result.error) return result;
    ShellApartment com;
    if (FAILED(com.hr) && com.hr != RPC_E_CHANGED_MODE) return {winError(com.hr), L"无法初始化浏览器调用。"};
    if (DWORD error = shellOpen(nullptr, url)) return {error, L"无法使用默认浏览器进行搜索。"};
    return {};
}

bool drivePath(std::wstring_view path) {
    return path.size() >= 3 && ((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z')) &&
           path[1] == L':' && path[2] == L'\\';
}

Result showFile(const Str& path, bool properties) {
    const bool unc = path.starts_with(L"\\\\") && !path.starts_with(L"\\\\.") && !path.starts_with(L"\\\\?");
    if ((!drivePath(path) && !unc) || path.find(L'\0') != Str::npos ||
        path.find_first_of(L"\"<>|?*\r\n/") != Str::npos || path.find(L':', unc ? 0 : 2) != Str::npos)
        return {ERROR_INVALID_NAME, L"需要有效的完整文件路径。"};
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return {lastError(), L"无法访问指定的文件。"};
    ShellApartment com;
    if (FAILED(com.hr) && com.hr != RPC_E_CHANGED_MODE) return {winError(com.hr), L"无法初始化文件操作。"};
    if (properties) {
        if (!SHObjectProperties(nullptr, SHOP_FILEPATH, path.c_str(), nullptr))
            return {ERROR_GEN_FAILURE, L"无法打开文件属性。"};
    } else {
        PIDLIST_ABSOLUTE item{};
        HRESULT hr = SHParseDisplayName(path.c_str(), nullptr, &item, 0, nullptr);
        if (FAILED(hr)) return {winError(hr), L"无法解析文件位置。"};
        hr = SHOpenFolderAndSelectItems(item, 0, nullptr, 0);
        CoTaskMemFree(item);
        if (FAILED(hr)) return {winError(hr), L"无法在资源管理器中定位文件。"};
    }
    return {};
}

} // namespace

Result processAction(Action action, const Process& process, const std::vector<Target>& descendants, DWORD_PTR value) {
    if (process.critical) return {ERROR_ACCESS_DENIED, L"不允许操作系统关键进程。"};
    DWORD access = 0;
    if (action == Action::End || action == Action::EndTree) access = PROCESS_TERMINATE;
    if (action == Action::Efficiency || action == Action::Priority || action == Action::Affinity) access = PROCESS_SET_INFORMATION;
    Handle handle;
    const Target target{process.pid, process.created};
    if (auto result = openChecked(target, access, handle); result.error) return result;
    HANDLE h = handle.get();
    switch (action) {
    case Action::End: return endOne(h);
    case Action::EndTree: return endTree(h, target, descendants);
    case Action::Switch: case Action::Minimize: case Action::Maximize: case Action::Restore:
        return windowAction(action, process);
    case Action::Efficiency: return setEfficiency(h, value);
    case Action::Priority: return setPriority(h, value);
    case Action::Affinity: return setAffinity(h, value);
    case Action::RestartExplorer: return restartExplorer(h, target);
    case Action::Search: return searchName(process.exe.empty() ? process.name : process.exe);
    case Action::Location: case Action::Properties: {
        Str path;
        if (auto result = imagePath(h, path); result.error) return result;
        return showFile(path, action == Action::Properties);
    }
    }
    return {ERROR_INVALID_PARAMETER, L"未知的进程操作。"};
}

DWORD getAffinity(const Process& process, DWORD_PTR& current, DWORD_PTR& available) {
    current = available = 0;
    if (process.critical) return ERROR_ACCESS_DENIED;
    Handle handle;
    auto result = openChecked({process.pid, process.created}, 0, handle);
    if (result.error) return result.error;
    return affinityMasks(handle.get(), current, available);
}

void searchWeb(const Str& name) {
    if (auto result = searchName(name); result.error) showError(nullptr, result.detail, result.error);
}

void fileLocation(const Str& path) {
    if (auto result = showFile(path, false); result.error) showError(nullptr, result.detail, result.error);
}

void fileProperties(const Str& path) {
    if (auto result = showFile(path, true); result.error) showError(nullptr, result.detail, result.error);
}

namespace {

Str trim(const Str& text) {
    const size_t first = text.find_first_not_of(L" \t\r\n");
    if (first == Str::npos) return {};
    return text.substr(first, text.find_last_not_of(L" \t\r\n") - first + 1);
}

Str messageFor(DWORD error) {
    switch (error) {
    case ERROR_ACCESS_DENIED: return L"访问被拒绝。当前账户没有所需权限，或目标受系统保护。";
    case ERROR_PRIVILEGE_NOT_HELD: return L"当前账户没有执行此操作所需的特权。";
    case ERROR_ELEVATION_REQUIRED: return L"此操作需要管理员权限。";
    case ERROR_CANCELLED: return L"操作已取消。";
    case ERROR_INVALID_PARAMETER: return L"参数无效。";
    case ERROR_FILE_NOT_FOUND: return L"找不到指定的文件，请检查名称是否正确。";
    case ERROR_PATH_NOT_FOUND: return L"找不到指定的路径。";
    case ERROR_NOT_SUPPORTED: return L"当前系统或目标不支持此操作。";
    case ERROR_NOT_FOUND: return L"未找到指定的对象。";
    case ERROR_INVALID_WINDOW_HANDLE: return L"窗口句柄无效。";
    case ERROR_NO_ASSOCIATION: return L"未找到可打开此文件或链接的应用。";
    case ERROR_SERVICE_DISABLED: return L"服务已被禁用。";
    case ERROR_SERVICE_DOES_NOT_EXIST: return L"指定的服务不存在。";
    case ERROR_SERVICE_NOT_ACTIVE: return L"服务尚未运行。";
    case ERROR_SERVICE_ALREADY_RUNNING: return L"服务已在运行。";
    case ERROR_DEPENDENT_SERVICES_RUNNING: return L"仍有依赖此服务的其他服务正在运行。";
    case ERROR_SERVICE_CANNOT_ACCEPT_CTRL: return L"服务暂时无法接受控制命令。";
    case ERROR_TIMEOUT: return L"操作超时。";
    default: break;
    }
    wchar_t buffer[1024]{};
    const DWORD flags = FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    if (FormatMessageW(flags, nullptr, error, MAKELANGID(LANG_CHINESE, SUBLANG_CHINESE_SIMPLIFIED),
                       buffer, _countof(buffer), nullptr) ||
        FormatMessageW(flags, nullptr, error, 0, buffer, _countof(buffer), nullptr)) return trim(buffer);
    return L"操作失败。";
}

constexpr int maxCommand = 32766; // Room for a terminating NUL in a Windows command line.

Result expandFile(const Str& input, Str& file) {
    // A URI can contain percent escapes. Never substitute local variables into it.
    const size_t colon = input.find(L':');
    if (input.find(L'%') == Str::npos || (colon != Str::npos && colon > 1)) {
        file = input;
        return {};
    }
    const DWORD needed = ExpandEnvironmentStringsW(input.c_str(), nullptr, 0);
    if (!needed) return {lastError(), L"无法展开环境变量。"};
    if (needed > maxCommand + 1) return {ERROR_FILENAME_EXCED_RANGE, L"展开后的名称过长。"};
    file.resize(needed);
    const DWORD size = ExpandEnvironmentStringsW(input.c_str(), file.data(), needed);
    if (!size) return {lastError(), L"无法展开环境变量。"};
    if (size > needed) return {ERROR_INSUFFICIENT_BUFFER, L"环境变量已更改，请重试。"};
    file.resize(size - 1);
    return {};
}

// Split only the program token. The target, not this dialog, parses the arguments.
Result splitCommand(const Str& input, Str& file, Str& arguments) {
    const Str line = trim(input);
    if (line.empty()) return {ERROR_INVALID_PARAMETER, L"请输入要运行的程序、文档或网址。"};
    if (line.size() > maxCommand || line.find(L'\0') != Str::npos || line.find_first_of(L"\r\n") != Str::npos)
        return {ERROR_INVALID_PARAMETER, L"命令过长或包含无效字符。"};
    arguments.clear();
    if (line[0] == L'"') {
        const size_t end = line.find(L'"', 1);
        if (end == Str::npos || (end + 1 < line.size() && line[end + 1] != L' ' && line[end + 1] != L'\t'))
            return {ERROR_INVALID_PARAMETER, L"请用一对双引号括住路径，并用空格分隔参数。"};
        if (auto r = expandFile(line.substr(1, end - 1), file); r.error) return r;
        arguments = trim(line.substr(end + 1));
    } else {
        const size_t sep = line.find_first_of(L" \t");
        if (auto r = expandFile(line.substr(0, sep), file); r.error) return r;
        if (sep != Str::npos) {
            if (file.find_first_of(L"\\/") != Str::npos && line.find(L'"') == Str::npos &&
                line.find(L"://") == Str::npos) {
                Str whole;
                if (auto r = expandFile(line, whole); r.error) return r;
                if (!whole.empty() && GetFileAttributesW(whole.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    file = std::move(whole);
                    return {};
                }
            }
            // Never try an executable at a truncated prefix such as C:\Program.exe.
            if ((drivePath(file) || file.starts_with(L"\\\\")) && GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES)
                return {ERROR_FILE_NOT_FOUND, L"找不到程序。带空格的程序路径和参数一起使用时，请用双引号括住路径。"};
            arguments = trim(line.substr(sep));
        }
    }
    if (file.empty() || file.find_first_of(L"\"\r\n") != Str::npos)
        return {ERROR_INVALID_NAME, L"请检查程序名称和路径中的引号。"};
    if (file.size() + arguments.size() > maxCommand) return {ERROR_FILENAME_EXCED_RANGE, L"展开后的命令过长。"};
    return {};
}

HRESULT browse(HWND dialog) {
    using Microsoft::WRL::ComPtr;
    ComPtr<IFileOpenDialog> picker;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&picker));
    if (FAILED(hr)) return hr;
    const COMDLG_FILTERSPEC filters[] = {{L"程序", L"*.exe;*.com;*.bat;*.cmd;*.msc"}, {L"所有文件", L"*.*"}};
    hr = picker->SetOptions(FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR | FOS_FILEMUSTEXIST |
                            FOS_PATHMUSTEXIST | FOS_DONTADDTORECENT | FOS_NODEREFERENCELINKS);
    if (SUCCEEDED(hr)) hr = picker->SetTitle(L"浏览");
    if (SUCCEEDED(hr)) hr = picker->SetFileTypes(_countof(filters), filters);
    if (SUCCEEDED(hr)) hr = picker->Show(dialog);
    ComPtr<IShellItem> item;
    if (SUCCEEDED(hr)) hr = picker->GetResult(&item);
    PWSTR path{};
    if (SUCCEEDED(hr)) hr = item->GetDisplayName(SIGDN_FILESYSPATH, &path);
    if (FAILED(hr)) return hr;
    Str command = Str(L"\"") + path + L"\"";
    CoTaskMemFree(path);
    if (command.size() > maxCommand) return HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE);
    SetDlgItemTextW(dialog, IDC_TM_COMMAND, command.c_str());
    SendDlgItemMessageW(dialog, IDC_TM_COMMAND, EM_SETSEL, static_cast<WPARAM>(-1), 0);
    SetFocus(GetDlgItem(dialog, IDC_TM_COMMAND));
    return S_OK;
}

Str commandText(HWND dialog) {
    HWND edit = GetDlgItem(dialog, IDC_TM_COMMAND);
    Str text(GetWindowTextLengthW(edit) + 1, L'\0');
    const int length = GetWindowTextW(edit, text.data(), static_cast<int>(text.size()));
    text.resize(length);
    return text;
}

INT_PTR CALLBACK runProc(HWND dialog, UINT message, WPARAM wParam, LPARAM) {
    if (message == WM_INITDIALOG) {
        HICON icon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(101));
        if (!icon) icon = LoadIconW(nullptr, IDI_APPLICATION);
        SendDlgItemMessageW(dialog, IDC_TM_RUN_ICON, STM_SETICON,
                            reinterpret_cast<WPARAM>(icon), 0);
        SendDlgItemMessageW(dialog, IDC_TM_COMMAND, EM_SETLIMITTEXT, maxCommand, 0);
        EnableWindow(GetDlgItem(dialog, IDOK), FALSE);
        return TRUE;
    }
    if (message != WM_COMMAND) return FALSE;
    switch (LOWORD(wParam)) {
    case IDCANCEL:
        EndDialog(dialog, IDCANCEL);
        return TRUE;
    case IDC_TM_COMMAND:
        if (HIWORD(wParam) == EN_CHANGE) EnableWindow(GetDlgItem(dialog, IDOK), !trim(commandText(dialog)).empty());
        return TRUE;
    case IDC_TM_ELEVATE:
        Button_SetElevationRequiredState(GetDlgItem(dialog, IDOK), IsDlgButtonChecked(dialog, IDC_TM_ELEVATE) == BST_CHECKED);
        return TRUE;
    case IDC_TM_BROWSE: {
        const HRESULT hr = browse(dialog);
        if (FAILED(hr) && winError(hr) != ERROR_CANCELLED) showError(dialog, L"无法选择文件。", winError(hr));
        return TRUE;
    }
    case IDOK: {
        Str file, arguments;
        auto result = splitCommand(commandText(dialog), file, arguments);
        if (!result.error) {
            const bool elevate = IsDlgButtonChecked(dialog, IDC_TM_ELEVATE) == BST_CHECKED;
            result = {shellOpen(dialog, file, arguments, elevate), L"无法创建新任务。"};
        }
        if (!result.error) EndDialog(dialog, IDOK);
        else {
            if (result.error != ERROR_CANCELLED) showError(dialog, result.detail, result.error);
            SetFocus(GetDlgItem(dialog, IDC_TM_COMMAND));
        }
        return TRUE;
    }
    }
    return FALSE;
}

struct AffinityState {
    Process target; // A modal dialog pumps messages, so the original row can disappear.
    DWORD_PTR current{}, available{};
    std::vector<DWORD_PTR> bits;
    bool updating = false;
};

DWORD_PTR checkedMask(HWND list, const AffinityState& state) {
    DWORD_PTR selected{};
    for (size_t i = 0; i < state.bits.size(); ++i)
        if (ListView_GetCheckState(list, static_cast<int>(i)) == 1) selected |= state.bits[i];
    return selected;
}

void updateSelection(HWND dialog, const AffinityState& state) {
    const DWORD_PTR selected = checkedMask(GetDlgItem(dialog, IDC_TM_CPU_LIST), state);
    CheckDlgButton(dialog, IDC_TM_ALL_CPUS, selected == state.available ? BST_CHECKED :
                   selected ? BST_INDETERMINATE : BST_UNCHECKED);
    EnableWindow(GetDlgItem(dialog, IDOK), selected != 0);
}

bool populateCpus(HWND dialog, AffinityState& state) {
    const auto& p = state.target;
    Str label = L"PID " + std::to_wstring(p.pid) + L"   " + (p.exe.empty() ? p.name : p.exe);
    SetDlgItemTextW(dialog, IDC_TM_TARGET, label.c_str());
    HWND list = GetDlgItem(dialog, IDC_TM_CPU_LIST);
    state.updating = true;
    ListView_SetExtendedListViewStyle(list, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    LVCOLUMNW column{};
    column.mask = LVCF_WIDTH;
    column.cx = 1;
    if (ListView_InsertColumn(list, 0, &column) < 0) return false;
    for (unsigned cpu = 0; cpu < sizeof(DWORD_PTR) * 8; ++cpu) {
        const DWORD_PTR bit = DWORD_PTR{1} << cpu;
        if (!(state.available & bit)) continue;
        Str text = L"CPU " + std::to_wstring(cpu);
        LVITEMW item{};
        item.mask = LVIF_TEXT;
        item.iItem = static_cast<int>(state.bits.size());
        item.pszText = text.data();
        if (ListView_InsertItem(list, &item) < 0) return false;
        state.bits.push_back(bit);
        ListView_SetCheckState(list, item.iItem, (state.current & bit) != 0);
    }
    ListView_SetColumnWidth(list, 0, LVSCW_AUTOSIZE_USEHEADER);
    ListView_SetItemState(list, 0, LVIS_FOCUSED | LVIS_SELECTED, LVIS_FOCUSED | LVIS_SELECTED);
    state.updating = false;
    updateSelection(dialog, state);
    return true;
}

INT_PTR CALLBACK affinityProc(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_INITDIALOG) {
        SetWindowLongPtrW(dialog, DWLP_USER, lParam);
        if (!populateCpus(dialog, *reinterpret_cast<AffinityState*>(lParam))) {
            showError(dialog, L"无法创建处理器列表。", ERROR_GEN_FAILURE);
            EndDialog(dialog, IDCANCEL);
        }
        return TRUE;
    }
    auto* state = reinterpret_cast<AffinityState*>(GetWindowLongPtrW(dialog, DWLP_USER));
    if (!state) return FALSE;
    if (message == WM_NOTIFY && !state->updating) {
        const auto* header = reinterpret_cast<const NMHDR*>(lParam);
        if (header->idFrom == IDC_TM_CPU_LIST && header->code == LVN_ITEMCHANGED) updateSelection(dialog, *state);
    }
    if (message != WM_COMMAND) return FALSE;
    HWND list = GetDlgItem(dialog, IDC_TM_CPU_LIST);
    switch (LOWORD(wParam)) {
    case IDCANCEL:
        EndDialog(dialog, IDCANCEL);
        return TRUE;
    case IDC_TM_ALL_CPUS: {
        const bool all = IsDlgButtonChecked(dialog, IDC_TM_ALL_CPUS) != BST_CHECKED;
        state->updating = true;
        for (int i = 0; i < ListView_GetItemCount(list); ++i) ListView_SetCheckState(list, i, all);
        state->updating = false;
        updateSelection(dialog, *state);
        return TRUE;
    }
    case IDOK: {
        auto result = processAction(Action::Affinity, state->target, {}, checkedMask(list, *state));
        if (result.error) showError(dialog, result.detail, result.error);
        else EndDialog(dialog, IDOK);
        return TRUE;
    }
    }
    return FALSE;
}

void openDialog(HWND owner, int resource, DLGPROC proc, LPARAM param = 0) {
    const INT_PTR status = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(resource), owner, proc, param);
    if (status == -1 || status == 0) showError(owner, L"无法打开对话框。", lastError());
}

} // namespace

void showError(HWND owner, const Str& text, DWORD error) {
    Str message = text;
    if (error) {
        if (!message.empty()) message += L"\n\n";
        message += messageFor(error) + L"（错误代码 " + std::to_wstring(error) + L"）";
    }
    MessageBoxW(owner, message.c_str(), L"YuoTaskManager", MB_OK | MB_ICONERROR);
}

void runDialog(HWND owner) {
    ShellApartment com;
    if (FAILED(com.hr)) { showError(owner, L"无法初始化新建任务对话框。", winError(com.hr)); return; }
    openDialog(owner, IDD_TM_RUN, runProc);
}

void affinityDialog(HWND owner, const Process& process) {
    AffinityState state{};
    state.target = process;
    if (DWORD error = getAffinity(state.target, state.current, state.available)) {
        showError(owner, error == ERROR_NOT_SUPPORTED ? L"无法用单个掩码设置跨处理器组的相关性。" :
                  L"无法读取处理器相关性，请确认进程仍在运行。", error);
        return;
    }
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_LISTVIEW_CLASSES};
    if (!InitCommonControlsEx(&controls)) { showError(owner, L"无法初始化处理器列表。", ERROR_GEN_FAILURE); return; }
    openDialog(owner, IDD_TM_AFFINITY, affinityProc, reinterpret_cast<LPARAM>(&state));
}

} // namespace tmgr
