#pragma once
#include "model.h"
#include <unordered_set>

namespace tmgr {

struct BlockedApp {
    Str exePath;
    Str name;
};

// Normalize an executable path for case-insensitive matching.
Str normalizeExePath(const Str& path);

// Returns true for core Windows networking/system binaries that should never be blocked casually.
bool isProtectedNetworkExe(const Str& exePath);

// Fast read-only query of all executable paths currently blocked by VibeTaskManager firewall rules.
// Safe for standard (non-elevated) processes and UI rendering cache.
std::vector<BlockedApp> listBlockedApps();
std::unordered_set<Str> queryBlockedExeSet();

// Block or unblock all inbound & outbound network access for an executable path via Windows Defender Firewall
// (INetFwPolicy2) + immediately terminate existing TCP connections of matching processes when blocking.
// Automatically elevates via UAC when invoked from a standard process.
Result setAppNetworkBlocked(HWND owner, const Str& exePath, bool block);
Result clearAllBlockedApps(HWND owner);

// Direct elevated implementations (invoked directly when elevated or by UAC helper subprocess).
Result applyNetBlockDirect(const Str& exePath, bool block);
Result clearAllNetBlocksDirect();

// Modal dialog to inspect and unblock previously blocked applications.
void blockedAppsDialog(HWND owner);

} // namespace tmgr
