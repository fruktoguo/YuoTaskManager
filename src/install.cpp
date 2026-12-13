#include "install.h"
#include <shlobj.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <wrl/client.h>

#pragma comment(lib, "Advapi32.lib")
#pragma comment(lib, "Ole32.lib")
#pragma comment(lib, "Shell32.lib")
#pragma comment(lib, "Shlwapi.lib")
#pragma comment(lib, "User32.lib")

namespace tmgr {

namespace {

constexpr wchar_t runKeyPath[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t approvedRunKeyPath[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
constexpr wchar_t uninstallKeyPath[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\YuoTaskManager";
constexpr wchar_t legacyUninstallKeyPath[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\VibeTaskManager";
constexpr wchar_t settingsRegPath[] = L"Software\\YuoTaskManager";
constexpr wchar_t legacySettingsRegPath[] = L"Software\\Vibe\\TaskManager";
constexpr wchar_t ifeoKeyPath[] =
    L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Image File Execution Options\\taskmgr.exe";
constexpr wchar_t runValueName[] = L"YuoTaskManager";
constexpr wchar_t legacyRunValueName[] = L"VibeTaskManager";
constexpr wchar_t installSubDir[] = L"Programs\\YuoTaskManager";
constexpr wchar_t legacyInstallSubDir[] = L"Programs\\VibeTaskManager";
constexpr wchar_t exeFileName[] = L"YuoTaskManager.exe";
constexpr wchar_t legacyExeFileName[] = L"TaskManager.exe";
constexpr wchar_t shortcutName[] = L"YuoTaskManager.lnk";
constexpr wchar_t legacyShortcutName[] = L"任务管理器 (Vibe).lnk";
constexpr wchar_t autostartTaskName[] = L"YuoTaskManagerAutostart";
constexpr wchar_t taskCacheSubkey[] =
    L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Schedule\\TaskCache\\Tree\\YuoTaskManagerAutostart";

struct RegKey {
    HKEY h{};
    ~RegKey() {
        if (h) RegCloseKey(h);
    }
    operator HKEY() const { return h; }
};

bool isElevatedSelf() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION level{};
    DWORD bytes = 0;
    const bool ok =
        GetTokenInformation(token, TokenElevation, &level, sizeof(level), &bytes) && level.TokenIsElevated != 0;
    CloseHandle(token);
    return ok;
}

Str knownFolder(REFKNOWNFOLDERID id) {
    PWSTR raw = nullptr;
    if (FAILED(SHGetKnownFolderPath(id, 0, nullptr, &raw)) || !raw) return {};
    Str out(raw);
    CoTaskMemFree(raw);
    while (out.size() > 3 && (out.back() == L'\\' || out.back() == L'/')) out.pop_back();
    return out;
}

Str startMenuShortcutPath() {
    Str programs = knownFolder(FOLDERID_Programs);
    return programs.empty() ? Str{} : programs + L"\\" + shortcutName;
}

Str desktopShortcutPath() {
    Str desktop = knownFolder(FOLDERID_Desktop);
    return desktop.empty() ? Str{} : desktop + L"\\" + shortcutName;
}

Str legacyInstallDir() {
    Str local = knownFolder(FOLDERID_LocalAppData);
    return local.empty() ? Str{} : local + L"\\" + legacyInstallSubDir;
}

bool fileExists(const Str& path) {
    if (path.empty()) return false;
    const DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool readRegString(HKEY root, const wchar_t* subkey, const wchar_t* name, Str& out, REGSAM extra = 0) {
    out.clear();
    RegKey key;
    if (RegOpenKeyExW(root, subkey, 0, KEY_QUERY_VALUE | extra, &key.h) != ERROR_SUCCESS) return false;
    DWORD type = 0, bytes = 0;
    if (RegQueryValueExW(key, name, nullptr, &type, nullptr, &bytes) != ERROR_SUCCESS ||
        (type != REG_SZ && type != REG_EXPAND_SZ) || bytes < sizeof(wchar_t))
        return false;
    Str buf(bytes / sizeof(wchar_t) + 1, L'\0');
    if (RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE*>(buf.data()), &bytes) != ERROR_SUCCESS)
        return false;
    buf.resize(wcsnlen(buf.c_str(), buf.size()));
    out = std::move(buf);
    return true;
}

DWORD writeRegString(HKEY root, const wchar_t* subkey, const wchar_t* name, const Str& val, REGSAM extra = 0) {
    RegKey key;
    DWORD err = RegCreateKeyExW(root, subkey, 0, nullptr, 0, KEY_SET_VALUE | extra, nullptr, &key.h, nullptr);
    if (err != ERROR_SUCCESS) return err;
    const DWORD bytes = DWORD((val.size() + 1) * sizeof(wchar_t));
    return RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(val.c_str()), bytes);
}

DWORD writeRegDword(HKEY root, const wchar_t* subkey, const wchar_t* name, DWORD val, REGSAM extra = 0) {
    RegKey key;
    DWORD err = RegCreateKeyExW(root, subkey, 0, nullptr, 0, KEY_SET_VALUE | extra, nullptr, &key.h, nullptr);
    if (err != ERROR_SUCCESS) return err;
    return RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&val), sizeof(val));
}

DWORD deleteRegValue(HKEY root, const wchar_t* subkey, const wchar_t* name, REGSAM extra = 0) {
    RegKey key;
    DWORD err = RegOpenKeyExW(root, subkey, 0, KEY_SET_VALUE | extra, &key.h);
    if (err == ERROR_FILE_NOT_FOUND) return ERROR_SUCCESS;
    if (err != ERROR_SUCCESS) return err;
    err = RegDeleteValueW(key, name);
    return err == ERROR_FILE_NOT_FOUND ? ERROR_SUCCESS : err;
}

void cleanupLegacyInstallation() {
    // Gracefully close any legacy VibeTaskManager window before cleaning old files.
    if (HWND oldWin = FindWindowW(LegacyWindowClass, nullptr)) {
        DWORD pid = 0;
        GetWindowThreadProcessId(oldWin, &pid);
        if (pid && pid != GetCurrentProcessId()) {
            PostMessageW(oldWin, CloseForUpgradeMessage, 0, 0);
            for (int i = 0; i < 20 && IsWindow(oldWin); ++i) Sleep(50);
        }
    }
    deleteRegValue(HKEY_CURRENT_USER, runKeyPath, legacyRunValueName);
    deleteRegValue(HKEY_CURRENT_USER, approvedRunKeyPath, legacyRunValueName);
    RegDeleteTreeW(HKEY_CURRENT_USER, legacyUninstallKeyPath);
    if (Str programs = knownFolder(FOLDERID_Programs); !programs.empty())
        DeleteFileW((programs + L"\\" + legacyShortcutName).c_str());
    if (Str desktop = knownFolder(FOLDERID_Desktop); !desktop.empty())
        DeleteFileW((desktop + L"\\" + legacyShortcutName).c_str());
    if (Str oldDir = legacyInstallDir(); !oldDir.empty()) {
        const Str oldExe = oldDir + L"\\" + legacyExeFileName;
        for (int i = 0; i < 10 && fileExists(oldExe); ++i) {
            if (DeleteFileW(oldExe.c_str())) break;
            Sleep(100);
        }
        RemoveDirectoryW(oldDir.c_str());
    }
}

bool isStartupApprovedDisabled() {
    RegKey key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, approvedRunKeyPath, 0, KEY_QUERY_VALUE, &key.h) != ERROR_SUCCESS)
        return false;
    BYTE data[16]{};
    DWORD type = 0, size = sizeof(data);
    if (RegQueryValueExW(key, runValueName, nullptr, &type, data, &size) != ERROR_SUCCESS || type != REG_BINARY ||
        size < 1)
        return false;
    // Windows StartupApproved uses odd first byte (e.g. 0x03) for disabled, even (0x02 / 0x06) for enabled.
    return (data[0] & 1) != 0;
}

Str extractFirstToken(const Str& command) {
    size_t start = command.find_first_not_of(L" \t");
    if (start == Str::npos) return {};
    if (command[start] == L'"') {
        size_t end = command.find(L'"', start + 1);
        if (end == Str::npos) return command.substr(start + 1);
        return command.substr(start + 1, end - start - 1);
    }
    size_t end = command.find_first_of(L" \t", start);
    return end == Str::npos ? command.substr(start) : command.substr(start, end - start);
}

bool isOurDebuggerValue(const Str& value, const Str& current, const Str& installed) {
    const Str exe = extractFirstToken(value);
    if (exe.empty()) return false;
    if (!installed.empty() && pathsEqual(exe, installed)) return true;
    if (!current.empty() && pathsEqual(exe, current)) return true;
    const Str dir = defaultInstallDir();
    if (!dir.empty() && exe.size() > dir.size() + 1 &&
        CompareStringOrdinal(exe.c_str(), int(dir.size()), dir.c_str(), int(dir.size()), TRUE) == CSTR_EQUAL &&
        exe[dir.size()] == L'\\')
        return true;
    const Str oldDir = legacyInstallDir();
    if (!oldDir.empty() && exe.size() > oldDir.size() + 1 &&
        CompareStringOrdinal(exe.c_str(), int(oldDir.size()), oldDir.c_str(), int(oldDir.size()), TRUE) == CSTR_EQUAL &&
        exe[oldDir.size()] == L'\\')
        return true;
    return false;
}

bool filesDiffer(const Str& a, const Str& b) {
    WIN32_FILE_ATTRIBUTE_DATA fa{}, fb{};
    if (!GetFileAttributesExW(a.c_str(), GetFileExInfoStandard, &fa) ||
        !GetFileAttributesExW(b.c_str(), GetFileExInfoStandard, &fb))
        return true;
    if (fa.nFileSizeHigh != fb.nFileSizeHigh || fa.nFileSizeLow != fb.nFileSizeLow) return true;
    return CompareFileTime(&fa.ftLastWriteTime, &fb.ftLastWriteTime) != 0;
}

HRESULT createShortcut(const Str& lnkPath, const Str& targetExe, const Str& description) {
    if (lnkPath.empty() || targetExe.empty()) return E_INVALIDARG;
    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    struct CoGuard {
        bool release;
        ~CoGuard() {
            if (release) CoUninitialize();
        }
    } guard{SUCCEEDED(co)};

    Microsoft::WRL::ComPtr<IShellLinkW> link;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link));
    if (FAILED(hr)) return hr;
    hr = link->SetPath(targetExe.c_str());
    if (SUCCEEDED(hr)) {
        Str dir = targetExe;
        const size_t slash = dir.find_last_of(L"\\/");
        if (slash != Str::npos) dir.resize(slash);
        link->SetWorkingDirectory(dir.c_str());
        link->SetIconLocation(targetExe.c_str(), 0);
        link->SetDescription(description.c_str());
    }
    Microsoft::WRL::ComPtr<IPersistFile> file;
    if (SUCCEEDED(hr)) hr = link.As(&file);
    if (SUCCEEDED(hr)) hr = file->Save(lnkPath.c_str(), TRUE);
    return hr;
}

Result runElevatedHelper(HWND owner, const Str& args, const Str& failMsg) {
    const Str exe = currentExePath();
    if (exe.empty()) return {ERROR_FILE_NOT_FOUND, L"无法定位当前程序路径。"};
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    sei.hwnd = owner;
    sei.lpVerb = L"runas";
    sei.lpFile = exe.c_str();
    sei.lpParameters = args.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei)) {
        const DWORD err = GetLastError();
        if (err == ERROR_CANCELLED) return {ERROR_CANCELLED, L"已取消管理员授权。"};
        return {err ? err : ERROR_GEN_FAILURE, failMsg};
    }
    if (!sei.hProcess) return {};
    WaitForSingleObject(sei.hProcess, 15000);
    DWORD code = ERROR_GEN_FAILURE;
    GetExitCodeProcess(sei.hProcess, &code);
    CloseHandle(sei.hProcess);
    if (code == STILL_ACTIVE) return {ERROR_TIMEOUT, L"等待管理员操作完成超时。"};
    if (code != 0) return {code, failMsg};
    return {};
}

bool ensureDirectoryRecursive(const Str& dir) {
    if (dir.empty()) return false;
    const int err = SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    return err == ERROR_SUCCESS || err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS;
}

bool runSchtasksSilent(const Str& args, DWORD& outCode) {
    outCode = ERROR_GEN_FAILURE;
    wchar_t sysDir[MAX_PATH]{};
    const UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
    const Str exe = (n && n < MAX_PATH) ? (Str(sysDir, n) + L"\\schtasks.exe") : L"schtasks.exe";
    Str cmd = quotePath(exe) + L" " + args;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        outCode = GetLastError();
        return false;
    }
    WaitForSingleObject(pi.hProcess, 10000);
    GetExitCodeProcess(pi.hProcess, &outCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return outCode == 0;
}

} // namespace

bool hasElevatedAutostartTask() {
    RegKey key;
    return RegOpenKeyExW(HKEY_LOCAL_MACHINE, taskCacheSubkey, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key.h) ==
           ERROR_SUCCESS;
}

Str currentExePath() {
    wchar_t buf[32768]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, _countof(buf));
    return len && len < _countof(buf) ? Str(buf, len) : Str{};
}

Str defaultInstallDir() {
    Str local = knownFolder(FOLDERID_LocalAppData);
    return local.empty() ? Str{} : local + L"\\" + installSubDir;
}

Str defaultInstalledExe() {
    Str dir = defaultInstallDir();
    return dir.empty() ? Str{} : dir + L"\\" + exeFileName;
}

bool pathsEqual(const Str& a, const Str& b) {
    if (a.empty() || b.empty()) return false;
    return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_EQUAL;
}

Str stripQuotes(const Str& s) {
    if (s.size() >= 2 && s.front() == L'"' && s.back() == L'"') return s.substr(1, s.size() - 2);
    return s;
}

Str quotePath(const Str& path) {
    return L"\"" + stripQuotes(path) + L"\"";
}

bool isSafeInstallTarget(const Str& exePath) {
    const Str dir = defaultInstallDir();
    if (dir.empty() || exePath.empty()) return false;
    if (exePath.find(L"..") != Str::npos) return false;
    const Str expected = defaultInstalledExe();
    return pathsEqual(exePath, expected);
}

IntegrationStatus queryIntegrationStatus() {
    IntegrationStatus st;
    st.currentExe = currentExePath();
    st.installDir = defaultInstallDir();
    st.installedExe = defaultInstalledExe();
    st.installed = fileExists(st.installedExe);
    st.runningInstalled = st.installed && pathsEqual(st.currentExe, st.installedExe);
    st.updateAvailable = st.installed && !st.runningInstalled && filesDiffer(st.currentExe, st.installedExe);

    Str runCmd;
    if (readRegString(HKEY_CURRENT_USER, runKeyPath, runValueName, runCmd) && !runCmd.empty()) {
        const Str token = extractFirstToken(runCmd);
        st.autostart = !token.empty() && fileExists(token) && !isStartupApprovedDisabled();
    }
    if (!st.autostart && hasElevatedAutostartTask()) st.autostart = true;

    Str dbg;
    if (readRegString(HKEY_LOCAL_MACHINE, ifeoKeyPath, L"Debugger", dbg, KEY_WOW64_64KEY) && !dbg.empty()) {
        if (isOurDebuggerValue(dbg, st.currentExe, st.installedExe))
            st.replacedTaskMgr = true;
        else
            st.externalDebugger = dbg;
    }
    return st;
}

Result applyElevatedAutostartDirect(const Str& targetExe, bool enable) {
    DWORD code = 0;
    if (!enable) {
        runSchtasksSilent(Str(L"/Delete /F /TN ") + quotePath(autostartTaskName), code);
        return {};
    }
    const Str clean = stripQuotes(targetExe);
    if (!fileExists(clean)) return {ERROR_FILE_NOT_FOUND, L"找不到可执行文件，无法配置高权限开机自启。"};
    const Str trArg = L"\"\\\"" + clean + L"\\\" --autostart\"";
    const Str args = Str(L"/Create /F /SC ONLOGON /RL HIGHEST /TN ") + quotePath(autostartTaskName) + L" /TR " + trArg;
    if (!runSchtasksSilent(args, code))
        return {code ? code : ERROR_GEN_FAILURE, L"无法创建高权限开机自启计划任务（需要管理员权限）。"};
    return {};
}

Result setAutostart(bool enable, const Str& targetExe, bool elevatedTask, HWND owner) {
    if (!enable) {
        DWORD err = deleteRegValue(HKEY_CURRENT_USER, runKeyPath, runValueName);
        deleteRegValue(HKEY_CURRENT_USER, approvedRunKeyPath, runValueName);
        if (hasElevatedAutostartTask()) {
            if (isElevatedSelf())
                applyElevatedAutostartDirect({}, false);
            else
                runElevatedHelper(owner, L"--autostart-task-off", L"无法移除高权限开机自启任务。");
        }
        if (err != ERROR_SUCCESS) return {err, L"无法移除开机自启项。"};
        return {};
    }
    const Str exe = targetExe.empty()
                        ? (fileExists(defaultInstalledExe()) ? defaultInstalledExe() : currentExePath())
                        : targetExe;
    if (!fileExists(exe)) return {ERROR_FILE_NOT_FOUND, L"找不到可执行文件，无法设置开机自启。"};
    if (elevatedTask) {
        Result tr = isElevatedSelf()
                        ? applyElevatedAutostartDirect(exe, true)
                        : runElevatedHelper(owner, L"--autostart-task-on " + quotePath(exe),
                                            L"无法创建高权限开机自启任务。");
        if (!tr.error) {
            deleteRegValue(HKEY_CURRENT_USER, runKeyPath, runValueName);
            deleteRegValue(HKEY_CURRENT_USER, approvedRunKeyPath, runValueName);
            return {};
        }
        if (tr.error == ERROR_CANCELLED) return tr;
        // Fallback to standard HKCU\Run if Task Scheduler service is disabled.
    }
    if (hasElevatedAutostartTask() && isElevatedSelf()) applyElevatedAutostartDirect({}, false);
    const Str cmd = quotePath(exe) + L" --autostart";
    DWORD err = writeRegString(HKEY_CURRENT_USER, runKeyPath, runValueName, cmd);
    if (err != ERROR_SUCCESS) return {err, L"无法写入开机自启注册表项。"};
    deleteRegValue(HKEY_CURRENT_USER, approvedRunKeyPath, runValueName);
    return {};
}

Result syncAutostartElevation(HWND owner, bool preferAdmin) {
    const auto st = queryIntegrationStatus();
    if (!st.autostart) return {};
    const Str exe = st.installed ? st.installedExe : st.currentExe;
    if (preferAdmin) {
        if (!hasElevatedAutostartTask()) return setAutostart(true, exe, true, owner);
        return {};
    }
    if (hasElevatedAutostartTask()) {
        if (isElevatedSelf())
            applyElevatedAutostartDirect({}, false);
        else {
            auto r = runElevatedHelper(owner, L"--autostart-task-off", L"无法移除高权限开机自启任务。");
            if (r.error) return r;
        }
        return setAutostart(true, exe, false, owner);
    }
    return {};
}

Result applyIfeoDirect(const Str& targetExe) {
    const Str clean = stripQuotes(targetExe);
    if (!fileExists(clean)) return {ERROR_FILE_NOT_FOUND, L"目标任务管理器文件不存在，无法替换系统快捷键。"};
    const DWORD err =
        writeRegString(HKEY_LOCAL_MACHINE, ifeoKeyPath, L"Debugger", quotePath(clean), KEY_WOW64_64KEY);
    if (err != ERROR_SUCCESS) return {err, L"无法写入系统任务管理器替换项（需要管理员权限）。"};
    return {};
}

Result removeIfeoDirect() {
    const DWORD err = deleteRegValue(HKEY_LOCAL_MACHINE, ifeoKeyPath, L"Debugger", KEY_WOW64_64KEY);
    if (err != ERROR_SUCCESS) return {err, L"无法还原系统任务管理器设置（需要管理员权限）。"};
    // Clean up empty taskmgr.exe IFEO subkey if no other values remain.
    RegKey key;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, ifeoKeyPath, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key.h) == ERROR_SUCCESS) {
        DWORD values = 0, subkeys = 0;
        if (RegQueryInfoKeyW(key, nullptr, nullptr, nullptr, &subkeys, nullptr, nullptr, &values, nullptr, nullptr,
                             nullptr, nullptr) == ERROR_SUCCESS &&
            values == 0 && subkeys == 0) {
            RegCloseKey(key.h);
            key.h = nullptr;
            RegDeleteKeyExW(HKEY_LOCAL_MACHINE, ifeoKeyPath, KEY_WOW64_64KEY, 0);
        }
    }
    return {};
}

Result setReplaceSystemTaskMgr(HWND owner, bool enable, const Str& targetExe) {
    if (enable) {
        const Str exe = targetExe.empty()
                            ? (fileExists(defaultInstalledExe()) ? defaultInstalledExe() : currentExePath())
                            : targetExe;
        if (!fileExists(exe)) return {ERROR_FILE_NOT_FOUND, L"找不到可执行文件，无法替换系统任务管理器。"};
        if (isElevatedSelf()) return applyIfeoDirect(exe);
        return runElevatedHelper(owner, L"--apply-replace " + quotePath(exe),
                                 L"无法设置系统任务管理器替换项。");
    } else {
        if (isElevatedSelf()) return removeIfeoDirect();
        return runElevatedHelper(owner, L"--remove-replace", L"无法还原系统任务管理器。");
    }
}

Result launchSystemTaskMgrDirect() {
    wchar_t sysDir[MAX_PATH]{};
    const UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (!n || n >= MAX_PATH) return {ERROR_PATH_NOT_FOUND, L"无法定位系统目录。"};
    const Str sysTaskMgr = Str(sysDir, n) + L"\\Taskmgr.exe";

    Str savedDebugger;
    const bool hadDebugger =
        readRegString(HKEY_LOCAL_MACHINE, ifeoKeyPath, L"Debugger", savedDebugger, KEY_WOW64_64KEY) &&
        !savedDebugger.empty();

    struct RestoreGuard {
        bool active;
        Str saved;
        ~RestoreGuard() {
            if (active) writeRegString(HKEY_LOCAL_MACHINE, ifeoKeyPath, L"Debugger", saved, KEY_WOW64_64KEY);
        }
    } guard{false, savedDebugger};

    if (hadDebugger) {
        const DWORD err = deleteRegValue(HKEY_LOCAL_MACHINE, ifeoKeyPath, L"Debugger", KEY_WOW64_64KEY);
        if (err != ERROR_SUCCESS) return {err, L"无法临时放行系统任务管理器。"};
        guard.active = true;
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    Str cmd = quotePath(sysTaskMgr);
    if (!CreateProcessW(sysTaskMgr.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        return {GetLastError(), L"无法启动 Windows 系统任务管理器。"};
    }
    // Wait briefly so the new Taskmgr process finishes initialization before restoring IFEO.
    WaitForInputIdle(pi.hProcess, 400);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return {};
}

Result launchSystemTaskMgr(HWND owner) {
    const auto st = queryIntegrationStatus();
    if (!st.replacedTaskMgr && st.externalDebugger.empty()) {
        wchar_t sysDir[MAX_PATH]{};
        const UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
        if (!n || n >= MAX_PATH) return {ERROR_PATH_NOT_FOUND, L"无法定位系统目录。"};
        const Str sysTaskMgr = Str(sysDir, n) + L"\\Taskmgr.exe";
        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_FLAG_NO_UI;
        sei.hwnd = owner;
        sei.lpVerb = L"open";
        sei.lpFile = sysTaskMgr.c_str();
        sei.nShow = SW_SHOWNORMAL;
        if (!ShellExecuteExW(&sei)) {
            const DWORD err = GetLastError();
            return err == ERROR_CANCELLED ? Result{} : Result{err, L"无法打开系统任务管理器。"};
        }
        return {};
    }
    if (isElevatedSelf()) return launchSystemTaskMgrDirect();
    return runElevatedHelper(owner, L"--launch-system-taskmgr", L"无法打开系统任务管理器。");
}

Result installApp(bool createDesktopShortcut, bool enableAutostart) {
    const Str src = currentExePath();
    const Str dir = defaultInstallDir();
    const Str dst = defaultInstalledExe();
    if (src.empty() || dir.empty() || dst.empty()) return {ERROR_PATH_NOT_FOUND, L"无法确定本机用户安装目录。"};
    if (!ensureDirectoryRecursive(dir)) return {GetLastError(), L"无法创建安装目录。"};

    if (!pathsEqual(src, dst)) {
        bool copied = CopyFileW(src.c_str(), dst.c_str(), FALSE) != FALSE;
        if (!copied) {
            DWORD err = GetLastError();
            if (err == ERROR_SHARING_VIOLATION || err == ERROR_ACCESS_DENIED) {
                // Ask any already-running installed instance to close gracefully before overwriting.
                if (HWND existing = FindWindowW(AppWindowClass, nullptr)) {
                    DWORD pid = 0;
                    GetWindowThreadProcessId(existing, &pid);
                    if (pid && pid != GetCurrentProcessId()) {
                        PostMessageW(existing, CloseForUpgradeMessage, 0, 0);
                        for (int i = 0; i < 20; ++i) {
                            Sleep(100);
                            if (CopyFileW(src.c_str(), dst.c_str(), FALSE)) {
                                copied = true;
                                break;
                            }
                        }
                    }
                }
            }
            if (!copied) return {GetLastError(), L"无法将程序复制到安装目录（目标文件可能正在被占用）。"};
        }
    }

    // Create Start Menu shortcut (and optional Desktop shortcut).
    createShortcut(startMenuShortcutPath(), dst, L"YuoTaskManager");
    if (createDesktopShortcut) createShortcut(desktopShortcutPath(), dst, L"YuoTaskManager");

    // Register in Windows "Installed Apps" (Settings -> Apps -> Installed apps) for clean system uninstall.
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    DWORD sizeKb = 512;
    if (GetFileAttributesExW(dst.c_str(), GetFileExInfoStandard, &fa)) {
        const U64 bytes = (U64{fa.nFileSizeHigh} << 32) | fa.nFileSizeLow;
        sizeKb = std::max<DWORD>(1, DWORD((bytes + 1023) / 1024));
    }
    writeRegString(HKEY_CURRENT_USER, uninstallKeyPath, L"DisplayName", L"YuoTaskManager");
    writeRegString(HKEY_CURRENT_USER, uninstallKeyPath, L"Publisher", L"YuoTaskManager");
    writeRegString(HKEY_CURRENT_USER, uninstallKeyPath, L"DisplayVersion", L"1.0.0");
    writeRegString(HKEY_CURRENT_USER, uninstallKeyPath, L"DisplayIcon", dst + L",0");
    writeRegString(HKEY_CURRENT_USER, uninstallKeyPath, L"InstallLocation", dir);
    writeRegString(HKEY_CURRENT_USER, uninstallKeyPath, L"UninstallString", quotePath(dst) + L" --uninstall");
    writeRegDword(HKEY_CURRENT_USER, uninstallKeyPath, L"NoModify", 1);
    writeRegDword(HKEY_CURRENT_USER, uninstallKeyPath, L"NoRepair", 1);
    writeRegDword(HKEY_CURRENT_USER, uninstallKeyPath, L"EstimatedSize", sizeKb);

    // Migrate away any older VibeTaskManager installation cleanly.
    cleanupLegacyInstallation();

    if (enableAutostart) {
        if (auto r = setAutostart(true, dst); r.error) return r;
    } else {
        // If autostart was already pointing to a portable copy, migrate it smoothly to the installed exe.
        Str runCmd;
        if (readRegString(HKEY_CURRENT_USER, runKeyPath, runValueName, runCmd) && !runCmd.empty()) {
            setAutostart(true, dst);
        }
    }
    return {};
}

Result uninstallApp(HWND owner, bool& needSelfExit) {
    needSelfExit = false;
    const auto st = queryIntegrationStatus();

    // 1. Always restore system Ctrl+Shift+Esc Task Manager first so system never breaks!
    if (st.replacedTaskMgr) {
        auto r = setReplaceSystemTaskMgr(owner, false);
        if (r.error) return r;
    }

    // 2. Remove autostart (including elevated task if present) & Uninstall registry entry.
    setAutostart(false, {}, false, owner);
    RegDeleteTreeW(HKEY_CURRENT_USER, uninstallKeyPath);
    RegDeleteTreeW(HKEY_CURRENT_USER, settingsRegPath);
    RegDeleteTreeW(HKEY_CURRENT_USER, legacySettingsRegPath);
    cleanupLegacyInstallation();

    // 3. Remove Start Menu & Desktop shortcuts.
    if (Str p = startMenuShortcutPath(); !p.empty()) DeleteFileW(p.c_str());
    if (Str p = desktopShortcutPath(); !p.empty()) DeleteFileW(p.c_str());

    // 4. Remove installed binary & directory safely (never touch portable/dev directories).
    if (isSafeInstallTarget(st.installedExe)) {
        if (st.runningInstalled) {
            // Schedule clean post-exit self-deletion inside the dedicated install directory only.
            needSelfExit = true;
            wchar_t comspec[MAX_PATH]{};
            const DWORD n = GetEnvironmentVariableW(L"ComSpec", comspec, MAX_PATH);
            const Str cmdExe = (n && n < MAX_PATH) ? Str(comspec, n) : L"cmd.exe";
            Str cmdLine = quotePath(cmdExe) + L" /c ping -n 2 127.0.0.1 >nul & del /f /q " +
                          quotePath(st.installedExe) + L" & rmdir /q " + quotePath(st.installDir);
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_HIDE;
            PROCESS_INFORMATION pi{};
            if (CreateProcessW(nullptr, cmdLine.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                               &si, &pi)) {
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
            }
        } else {
            // Running from portable location: delete installed copy directly.
            if (fileExists(st.installedExe)) {
                if (!DeleteFileW(st.installedExe.c_str())) {
                    if (HWND existing = FindWindowW(AppWindowClass, nullptr)) {
                        DWORD pid = 0;
                        GetWindowThreadProcessId(existing, &pid);
                        if (pid && pid != GetCurrentProcessId()) {
                            PostMessageW(existing, CloseForUpgradeMessage, 0, 0);
                            for (int i = 0; i < 15; ++i) {
                                Sleep(100);
                                if (DeleteFileW(st.installedExe.c_str())) break;
                            }
                        }
                    }
                }
            }
            RemoveDirectoryW(st.installDir.c_str());
        }
    }
    return {};
}

bool activateExistingInstance(bool elevatedRequest, bool closeOlderForElevation) {
    HWND existing = FindWindowW(AppWindowClass, nullptr);
    if (!existing) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(existing, &pid);
    if (!pid || pid == GetCurrentProcessId()) return false;

    // If this process is elevated and the existing window isn't (user clicked "Run as Administrator"),
    // ask the older standard instance to exit cleanly so the elevated instance takes over.
    if (elevatedRequest && closeOlderForElevation) {
        bool existingElevated = false;
        if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
            HANDLE tok = nullptr;
            if (OpenProcessToken(h, TOKEN_QUERY, &tok)) {
                TOKEN_ELEVATION ev{};
                DWORD bytes = 0;
                if (GetTokenInformation(tok, TokenElevation, &ev, sizeof(ev), &bytes))
                    existingElevated = ev.TokenIsElevated != 0;
                CloseHandle(tok);
            }
            CloseHandle(h);
        }
        if (!existingElevated) {
            PostMessageW(existing, CloseForUpgradeMessage, 0, 0);
            for (int i = 0; i < 15 && IsWindow(existing); ++i) Sleep(50);
            return false; // Continue launching our elevated window.
        }
    }

    AllowSetForegroundWindow(pid);
    PostMessageW(existing, ActivateMessage, 0, 0);
    return true;
}

void openInstallFolder() {
    const auto st = queryIntegrationStatus();
    if (st.installed)
        fileLocation(st.installedExe);
    else if (!st.currentExe.empty())
        fileLocation(st.currentExe);
}

} // namespace tmgr
