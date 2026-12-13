#include "model.h"
#include <winsvc.h>
#include <wtsapi32.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <appmodel.h>
#include <winver.h>
#include <aclapi.h>
#include <sddl.h>
#include <xmllite.h>
#include <wrl/client.h>
#include <cerrno>
#include <cwchar>
#include <cwctype>
#include <string_view>
#include <type_traits>
#include <utility>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "wtsapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "version.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "xmllite.lib")

namespace tmgr {
namespace {
using Microsoft::WRL::ComPtr;
using View = std::wstring_view;

template<auto Close>
struct Closer {
    template<class T> void operator()(T* p) const noexcept { Close(p); }
};
template<class Handle, auto Close>
using Owner = std::unique_ptr<std::remove_pointer_t<Handle>, Closer<Close>>;
using ScHandle = Owner<SC_HANDLE, CloseServiceHandle>;
using Handle = Owner<HANDLE, CloseHandle>;
using Key = Owner<HKEY, RegCloseKey>;
using FindHandle = Owner<HANDLE, FindClose>;

void report(Str& message, PCWSTR what, DWORD error) {
    if (message.empty()) message = Str(what) + L"（错误 " + std::to_wstring(error) + L"）";
}

// Task Manager's shared-process group is the -k parameter, which need not
// match the SCM load-order group. Keep system group identifiers verbatim.
Str serviceGroup(SC_HANDLE manager, PCWSTR name) {
    ScHandle service(OpenServiceW(manager, name, SERVICE_QUERY_CONFIG));
    alignas(QUERY_SERVICE_CONFIGW) BYTE buffer[8192]; // SCM's documented limit
    auto config = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buffer);
    DWORD needed = 0;
    if (!service || !QueryServiceConfigW(service.get(), config, sizeof buffer, &needed)) return {};
    if (config->lpBinaryPathName && *config->lpBinaryPathName) {
        int count = 0;
        Owner<LPWSTR*, LocalFree> args(CommandLineToArgvW(config->lpBinaryPathName, &count));
        if (args && count >= 3 && !_wcsicmp(PathFindFileNameW(args.get()[0]), L"svchost.exe")) {
            for (int i = 1; i + 1 < count; ++i) {
                if (!_wcsicmp(args.get()[i], L"-k")) return args.get()[i + 1];
            }
        }
    }
    return config->lpLoadOrderGroup ? config->lpLoadOrderGroup : L"";
}

Str serviceDisplay(PCWSTR name, PCWSTR display) {
    if (!display || !*display) return name;
    if (*display != L'@') return display; // SCM normally resolves MUI already.
    const Str path = Str(L"SYSTEM\\CurrentControlSet\\Services\\") + name;
    HKEY raw = nullptr;
    if (!RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, KEY_QUERY_VALUE, &raw)) {
        Key key(raw);
        wchar_t localized[1024]{};
        if (!RegLoadMUIStringW(raw, L"DisplayName", localized, sizeof localized, nullptr, 0, nullptr)
            && *localized) return localized;
    }
    return name;
}

void readServices(Catalog& out) {
    // Group names are service configuration, not changing status. Avoid hundreds
    // of SCM round trips every refresh. Never re-use cached permissions or PIDs.
    static thread_local std::unordered_map<Str, Str> groups;
    static thread_local U64 expires{};
    const auto now=GetTickCount64();
    if (now >= expires) { groups.clear(); expires=now+60000; }
    ScHandle manager(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ENUMERATE_SERVICE | SC_MANAGER_CONNECT));
    if (!manager) {
        report(out.serviceError, L"无法打开本机服务管理器", GetLastError());
        return;
    }
    constexpr DWORD capacity = 256 * 1024;
    std::vector<BYTE> buffer(capacity);
    DWORD resume = 0;
    for (;;) {
        DWORD needed = 0, count = 0;
        const DWORD before = resume;
        const BOOL done = EnumServicesStatusExW(manager.get(), SC_ENUM_PROCESS_INFO, SERVICE_WIN32,
            SERVICE_STATE_ALL, buffer.data(), capacity, &needed, &count, &resume, nullptr);
        const DWORD error = done ? ERROR_SUCCESS : GetLastError();
        if (error && (error != ERROR_MORE_DATA || !count || resume == before)) {
            report(out.serviceError, L"无法完整枚举本机服务", error);
            return;
        }
        auto entries = reinterpret_cast<const ENUM_SERVICE_STATUS_PROCESSW*>(buffer.data());
        for (DWORD i = 0; i < count; ++i) {
            const auto& entry = entries[i];
            const auto& status = entry.ServiceStatusProcess;
            Service service;
            service.name = entry.lpServiceName;
            service.display = serviceDisplay(entry.lpServiceName, entry.lpDisplayName);
            auto [cached, added] = groups.try_emplace(service.name);
            if (added) cached->second = serviceGroup(manager.get(), entry.lpServiceName);
            service.group = cached->second;
            service.state = status.dwCurrentState;
            service.controls = status.dwControlsAccepted;
            if (service.state == SERVICE_RUNNING || service.state == SERVICE_PAUSED ||
                service.state == SERVICE_PAUSE_PENDING || service.state == SERVICE_CONTINUE_PENDING)
                service.pid = status.dwProcessId;
            out.services.push_back(std::move(service));
        }
        if (done) return;
    }
}

DWORD queryStatus(SC_HANDLE service, SERVICE_STATUS_PROCESS& status) {
    DWORD needed = 0;
    return QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO, reinterpret_cast<BYTE*>(&status),
        sizeof status, &needed) ? ERROR_SUCCESS : GetLastError();
}

DWORD waitForService(SC_HANDLE service, DWORD from, DWORD pending, DWORD target) {
    // A successful control call can precede both the pending and final states.
    const auto start = GetTickCount64();
    for (;;) {
        SERVICE_STATUS_PROCESS status{};
        if (DWORD error = queryStatus(service, status)) return error;
        if (status.dwCurrentState == target) return ERROR_SUCCESS;
        if (status.dwCurrentState == SERVICE_STOPPED)
            return status.dwWin32ExitCode ? status.dwWin32ExitCode : ERROR_SERVICE_NOT_ACTIVE;
        if (status.dwCurrentState != from && status.dwCurrentState != pending)
            return ERROR_SERVICE_CANNOT_ACCEPT_CTRL;
        if (GetTickCount64() - start >= 30000) return ERROR_SERVICE_REQUEST_TIMEOUT;
        Sleep(std::clamp<DWORD>(status.dwWaitHint / 10, 100, 1000));
    }
}

PCWSTR sessionState(WTS_CONNECTSTATE_CLASS state) {
    switch (state) {
    case WTSActive: return L"活动";
    case WTSConnected: return L"已连接";
    case WTSConnectQuery: return L"正在连接";
    case WTSShadow: return L"远程控制";
    case WTSDisconnected: return L"已断开连接";
    case WTSIdle: return L"空闲";
    case WTSListen: return L"正在侦听";
    case WTSReset: return L"正在重置";
    case WTSDown: return L"故障";
    case WTSInit: return L"正在初始化";
    default: return L"未知";
    }
}

struct LocalSessions {
    WTS_SESSION_INFO_1W* rows = nullptr;
    DWORD count = 0;
    ~LocalSessions() { if (rows) WTSFreeMemoryExW(WTSTypeSessionInfoLevel1, rows, count); }
    DWORD load() {
        DWORD level = 1;
        return WTSEnumerateSessionsExW(WTS_CURRENT_SERVER_HANDLE, &level, 0, &rows, &count)
            ? ERROR_SUCCESS : GetLastError();
    }
};

Str sessionUser(const WTS_SESSION_INFO_1W& row) {
    if (!row.pUserName || !*row.pUserName) return {};
    if (row.pDomainName && *row.pDomainName) return Str(row.pDomainName) + L"\\" + row.pUserName;
    return row.pUserName;
}

void readSessions(Catalog& out) {
    LocalSessions sessions;
    if (DWORD error = sessions.load()) {
        report(out.sessionError, L"无法枚举本机用户会话", error);
        return;
    }
    for (DWORD i = 0; i < sessions.count; ++i) {
        const auto& row = sessions.rows[i];
        Session session;
        session.user = sessionUser(row);
        if (session.user.empty() || !row.SessionId || row.SessionId >= WTS_ANY_SESSION) continue;
        session.id = row.SessionId;
        session.state = sessionState(row.State);
        if (row.pSessionName) session.station = row.pSessionName;
        LPWSTR client = nullptr;
        DWORD bytes = 0;
        if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session.id, WTSClientName, &client, &bytes)) {
            Owner<LPWSTR, WTSFreeMemory> buffer(client);
            if (client) session.client.assign(client, wcsnlen_s(client, bytes / sizeof(wchar_t)));
        }
        out.sessions.push_back(std::move(session));
    }
}
} // namespace

DWORD controlService(const Service& expected, ServiceAction action) {
    if (expected.name.empty() || expected.name.size() > 256 || expected.name.find(L'\0') != Str::npos)
        return ERROR_INVALID_PARAMETER;
    DWORD access = SERVICE_QUERY_STATUS;
    switch (action) {
    case ServiceAction::Start: access |= SERVICE_START; break;
    case ServiceAction::Stop: access |= SERVICE_STOP; break;
    case ServiceAction::Restart: access |= SERVICE_STOP | SERVICE_START | SERVICE_QUERY_CONFIG; break;
    case ServiceAction::Pause:
    case ServiceAction::Resume: access |= SERVICE_PAUSE_CONTINUE; break;
    default: return ERROR_INVALID_PARAMETER;
    }
    ScHandle manager(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
    if (!manager) return GetLastError();
    ScHandle service(OpenServiceW(manager.get(), expected.name.c_str(), access));
    if (!service) return GetLastError();
    if (action == ServiceAction::Restart) {
        alignas(QUERY_SERVICE_CONFIGW) BYTE buffer[8192];
        auto config = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buffer);
        DWORD needed = 0;
        if (!QueryServiceConfigW(service.get(), config, sizeof buffer, &needed)) return GetLastError();
        if (config->dwStartType == SERVICE_DISABLED) return ERROR_SERVICE_DISABLED;
    }
    SERVICE_STATUS_PROCESS status{};
    if (DWORD error = queryStatus(service.get(), status)) return error;
    if (!(status.dwServiceType & SERVICE_WIN32)) return ERROR_NOT_SUPPORTED;
    const DWORD state = status.dwCurrentState;
    if (state != expected.state || (state != SERVICE_STOPPED && status.dwProcessId != expected.pid))
        return ERROR_RETRY;
    if (action == ServiceAction::Start) {
        if (state != SERVICE_STOPPED) return ERROR_SERVICE_ALREADY_RUNNING;
    } else {
        if (state != SERVICE_RUNNING && state != SERVICE_PAUSED) return ERROR_SERVICE_CANNOT_ACCEPT_CTRL;
        DWORD control = SERVICE_CONTROL_STOP, required = SERVICE_ACCEPT_STOP;
        DWORD pending = SERVICE_STOP_PENDING, target = SERVICE_STOPPED;
        if (action == ServiceAction::Pause || action == ServiceAction::Resume) {
            const bool pause = action == ServiceAction::Pause;
            if (pause != (state == SERVICE_RUNNING)) return ERROR_INVALID_STATE;
            control = pause ? SERVICE_CONTROL_PAUSE : SERVICE_CONTROL_CONTINUE;
            required = SERVICE_ACCEPT_PAUSE_CONTINUE;
            pending = pause ? SERVICE_PAUSE_PENDING : SERVICE_CONTINUE_PENDING;
            target = pause ? SERVICE_PAUSED : SERVICE_RUNNING;
        }
        if (!(status.dwControlsAccepted & required)) return ERROR_INVALID_SERVICE_CONTROL;
        SERVICE_STATUS result{};
        if (!ControlService(service.get(), control, &result)) return GetLastError();
        const DWORD error = waitForService(service.get(), state, pending, target);
        if (error || action != ServiceAction::Restart) return error;
    }
    if (!StartServiceW(service.get(), 0, nullptr)) return GetLastError();
    return waitForService(service.get(), SERVICE_STOPPED, SERVICE_START_PENDING, SERVICE_RUNNING);
}

DWORD disconnectUser(const Session& expected, bool logoff) {
    DWORD own = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &own)) return GetLastError();
    if (!expected.id || expected.id >= WTS_ANY_SESSION || expected.id == own || expected.user.empty())
        return ERROR_ACCESS_DENIED;
    LocalSessions sessions;
    if (DWORD error = sessions.load()) return error;
    for (DWORD i = 0; i < sessions.count; ++i) {
        const auto& row = sessions.rows[i];
        if (row.SessionId != expected.id) continue;
        if (sessionUser(row) != expected.user || expected.station != (row.pSessionName ? row.pSessionName : L""))
            return ERROR_RETRY;
        // A logoff can wait indefinitely for interactive applications. Report WTS acceptance.
        const BOOL ok = logoff ? WTSLogoffSession(WTS_CURRENT_SERVER_HANDLE, expected.id, FALSE)
                               : WTSDisconnectSession(WTS_CURRENT_SERVER_HANDLE, expected.id, FALSE);
        return ok ? ERROR_SUCCESS : GetLastError();
    }
    return ERROR_CTX_WINSTATION_NOT_FOUND;
}
} // namespace tmgr

#include "catalog_startup.h"

namespace tmgr {
Catalog readCatalog(bool startup, bool services, bool sessions) {
    Catalog out;
    if (services) readServices(out);
    if (sessions) readSessions(out);
    if (startup) readStartup(out);
    return out;
}
} // namespace tmgr
