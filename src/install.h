#pragma once
#include "model.h"

namespace tmgr {

inline constexpr wchar_t AppWindowClass[] = L"YuoTaskManager.Win11";
inline constexpr wchar_t LegacyWindowClass[] = L"VibeTaskManager.Win11";
inline constexpr UINT ActivateMessage = WM_APP + 5;
inline constexpr UINT CloseForUpgradeMessage = WM_APP + 6;

struct IntegrationStatus {
    Str currentExe;       // Currently running executable path
    Str installDir;       // %LOCALAPPDATA%\Programs\VibeTaskManager
    Str installedExe;     // %LOCALAPPDATA%\Programs\VibeTaskManager\TaskManager.exe
    bool installed{};     // Installed exe exists on disk
    bool runningInstalled{}; // Current process is running from installedExe
    bool updateAvailable{};  // Installed exists, running portable with different file size/mtime
    bool autostart{};     // Enabled in HKCU\...\Run (and not disabled in StartupApproved)
    bool replacedTaskMgr{}; // HKLM IFEO taskmgr.exe Debugger points to our app
    Str externalDebugger; // Non-empty if IFEO Debugger points to another third-party tool
};

// Read-only queries (safe for UI refresh & self-tests; never mutates system state).
Str currentExePath();
Str defaultInstallDir();
Str defaultInstalledExe();
bool pathsEqual(const Str& a, const Str& b);
bool isSafeInstallTarget(const Str& exePath);
Str stripQuotes(const Str& s);
Str quotePath(const Str& path);
IntegrationStatus queryIntegrationStatus();

// Quick install / update / uninstall (per-user, zero UAC needed for install & autostart).
Result installApp(bool createDesktopShortcut, bool enableAutostart);
Result uninstallApp(HWND owner, bool& needSelfExit);

// Autostart (HKCU\...\Run + clear StartupApproved disabled flag; supports elevated Task Scheduler when preferAdmin).
Result setAutostart(bool enable, const Str& targetExe = {}, bool elevatedTask = false, HWND owner = nullptr);
Result syncAutostartElevation(HWND owner, bool preferAdmin);
Result applyElevatedAutostartDirect(const Str& targetExe, bool enable);
bool hasElevatedAutostartTask();

// Replace / restore system Task Manager (Ctrl+Shift+Esc, Ctrl+Alt+Del, taskbar right-click, taskmgr.exe)
// via official Windows IFEO Debugger registry entry. Automatically elevates via UAC when needed.
Result setReplaceSystemTaskMgr(HWND owner, bool enable, const Str& targetExe = {});

// Safely launch genuine Windows Taskmgr.exe even while IFEO replacement is active.
Result launchSystemTaskMgr(HWND owner);

// Internal elevated CLI helpers invoked by our own UAC-elevated subprocess.
Result applyIfeoDirect(const Str& targetExe);
Result removeIfeoDirect();
Result launchSystemTaskMgrDirect();

// Single-instance helpers & shell notification.
bool activateExistingInstance(bool elevatedRequest, bool closeOlderForElevation);
void openInstallFolder();

} // namespace tmgr
