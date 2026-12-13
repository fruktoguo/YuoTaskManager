#include "firewall.h"
#include "install.h"
#include "action_ids.h"
#include <netfw.h>
#include <iphlpapi.h>
#include <tlhelp32.h>
#include <shellapi.h>
#include <wrl/client.h>
#include <cwctype>
#include <unordered_map>

#pragma comment(lib, "Ole32.lib")
#pragma comment(lib, "OleAut32.lib")
#pragma comment(lib, "Iphlpapi.lib")
#pragma comment(lib, "Ws2_32.lib")
#pragma comment(lib, "Shell32.lib")

namespace tmgr {
namespace {

constexpr wchar_t ruleGroup[] = L"YuoTaskManager_NetBlock";
constexpr wchar_t legacyRuleGroup[] = L"VibeTaskManager_NetBlock";

struct ComInit {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ~ComInit() {
        if (SUCCEEDED(hr)) CoUninitialize();
    }
};

struct Bstr {
    BSTR value{};
    Bstr() = default;
    explicit Bstr(const Str& s) : value(SysAllocStringLen(s.data(), UINT(s.size()))) {}
    explicit Bstr(const wchar_t* s) : value(s ? SysAllocString(s) : nullptr) {}
    ~Bstr() {
        if (value) SysFreeString(value);
    }
    Bstr(const Bstr&) = delete;
    Bstr& operator=(const Bstr&) = delete;
    operator BSTR() const { return value; }
};

bool isElevatedNow() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    TOKEN_ELEVATION ev{};
    DWORD bytes = 0;
    const bool ok = GetTokenInformation(tok, TokenElevation, &ev, sizeof(ev), &bytes) && ev.TokenIsElevated != 0;
    CloseHandle(tok);
    return ok;
}

Str fileBaseName(const Str& path) {
    const size_t pos = path.find_last_of(L"\\/");
    return pos == Str::npos ? path : path.substr(pos + 1);
}

Str hashPathHex(const Str& normalized) {
    uint64_t h = 14695981039346656037ULL;
    for (wchar_t ch : normalized) {
        h ^= uint64_t(ch);
        h *= 1099511628211ULL;
    }
    wchar_t buf[20]{};
    swprintf_s(buf, L"%08X", unsigned(h & 0xFFFFFFFFu));
    return buf;
}

Str ruleNameFor(const Str& path, bool outbound) {
    const Str norm = normalizeExePath(path);
    return Str(outbound ? L"YuoTaskManager Block (Out): " : L"YuoTaskManager Block (In): ") + fileBaseName(path) +
           L" [" + hashPathHex(norm) + L"]";
}

DWORD hrToWin32(HRESULT hr) {
    if (SUCCEEDED(hr)) return ERROR_SUCCESS;
    if (HRESULT_FACILITY(hr) == FACILITY_WIN32) return HRESULT_CODE(hr);
    return DWORD(hr);
}

Result runElevatedNetHelper(HWND owner, const Str& args, const Str& failMsg) {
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
    if (code == STILL_ACTIVE) return {ERROR_TIMEOUT, L"等待防火墙规则操作完成超时。"};
    if (code != 0) return {code, failMsg};
    return {};
}

// Immediately terminate existing established IPv4 TCP connections belonging to any running
// process whose image path matches exePath, just like classic desktop traffic blockers.
void terminateActiveTcpForExe(const Str& targetPath) {
    const Str targetNorm = normalizeExePath(targetPath);
    if (targetNorm.empty()) return;

    std::unordered_set<DWORD> targetPids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe)) {
            do {
                if (pe.th32ProcessID <= 4) continue;
                HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
                if (!h) continue;
                wchar_t buf[32768]{};
                DWORD len = _countof(buf);
                if (QueryFullProcessImageNameW(h, 0, buf, &len) && len) {
                    if (normalizeExePath(Str(buf, len)) == targetNorm) targetPids.insert(pe.th32ProcessID);
                }
                CloseHandle(h);
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }
    if (targetPids.empty()) return;

    DWORD size = 0;
    if (GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_ALL, 0) != ERROR_INSUFFICIENT_BUFFER ||
        !size)
        return;
    std::vector<BYTE> buffer(size);
    if (GetExtendedTcpTable(buffer.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_ALL, 0) != NO_ERROR) return;

    const auto* table = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buffer.data());
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const auto& row = table->table[i];
        if (!targetPids.contains(row.dwOwningPid)) continue;
        if (row.dwState == MIB_TCP_STATE_LISTEN || row.dwState == MIB_TCP_STATE_CLOSED ||
            row.dwState == MIB_TCP_STATE_TIME_WAIT)
            continue;
        MIB_TCPROW killRow{};
        killRow.dwState = MIB_TCP_STATE_DELETE_TCB;
        killRow.dwLocalAddr = row.dwLocalAddr;
        killRow.dwLocalPort = row.dwLocalPort;
        killRow.dwRemoteAddr = row.dwRemoteAddr;
        killRow.dwRemotePort = row.dwRemotePort;
        SetTcpEntry(&killRow);
    }
}

HRESULT openFirewallRules(Microsoft::WRL::ComPtr<INetFwRules>& rules) {
    Microsoft::WRL::ComPtr<INetFwPolicy2> policy;
    HRESULT hr = CoCreateInstance(__uuidof(NetFwPolicy2), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&policy));
    if (FAILED(hr)) return hr;
    return policy->get_Rules(&rules);
}

bool createBlockRule(INetFwRules* rules, const Str& exePath, bool outbound, HRESULT& outHr) {
    Microsoft::WRL::ComPtr<INetFwRule> rule;
    outHr = CoCreateInstance(__uuidof(NetFwRule), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&rule));
    if (FAILED(outHr)) return false;

    const Str name = ruleNameFor(exePath, outbound);
    const Str desc = L"由 YuoTaskManager 创建：禁止程序联网访问";
    Bstr bName(name), bDesc(desc), bApp(exePath), bGroup(ruleGroup);

    rule->put_Name(bName);
    rule->put_Description(bDesc);
    rule->put_ApplicationName(bApp);
    rule->put_Grouping(bGroup);
    rule->put_Protocol(NET_FW_IP_PROTOCOL_ANY);
    rule->put_Direction(outbound ? NET_FW_RULE_DIR_OUT : NET_FW_RULE_DIR_IN);
    rule->put_Action(NET_FW_ACTION_BLOCK);
    rule->put_Profiles(NET_FW_PROFILE2_ALL);
    rule->put_Enabled(VARIANT_TRUE);

    // Replace any existing rule with identical name cleanly.
    rules->Remove(bName);
    outHr = rules->Add(rule.Get());
    return SUCCEEDED(outHr);
}

void enumerateOurRules(INetFwRules* rules,
                       const std::function<void(const Str& name, const Str& appPath)>& callback) {
    Microsoft::WRL::ComPtr<IUnknown> unk;
    if (FAILED(rules->get__NewEnum(&unk)) || !unk) return;
    Microsoft::WRL::ComPtr<IEnumVARIANT> iter;
    if (FAILED(unk.As(&iter)) || !iter) return;

    VARIANT var;
    VariantInit(&var);
    ULONG fetched = 0;
    while (iter->Next(1, &var, &fetched) == S_OK && fetched == 1) {
        if (var.vt == VT_DISPATCH && var.pdispVal) {
            Microsoft::WRL::ComPtr<INetFwRule> rule;
            if (SUCCEEDED(var.pdispVal->QueryInterface(IID_PPV_ARGS(&rule)))) {
                BSTR grp = nullptr;
                if (SUCCEEDED(rule->get_Grouping(&grp)) && grp) {
                    const bool ours = (_wcsicmp(grp, ruleGroup) == 0 || _wcsicmp(grp, legacyRuleGroup) == 0);
                    SysFreeString(grp);
                    if (ours) {
                        VARIANT_BOOL en = VARIANT_FALSE;
                        NET_FW_ACTION act = NET_FW_ACTION_ALLOW;
                        rule->get_Enabled(&en);
                        rule->get_Action(&act);
                        if (en == VARIANT_TRUE && act == NET_FW_ACTION_BLOCK) {
                            BSTR bName = nullptr, bApp = nullptr;
                            rule->get_Name(&bName);
                            rule->get_ApplicationName(&bApp);
                            Str rName = bName ? Str(bName) : Str{};
                            Str rApp = bApp ? Str(bApp) : Str{};
                            if (bName) SysFreeString(bName);
                            if (bApp) SysFreeString(bApp);
                            if (!rApp.empty()) callback(rName, rApp);
                        }
                    }
                }
            }
        }
        VariantClear(&var);
    }
}

struct NetRulesDialogState {
    std::vector<BlockedApp> items;
    bool changed = false;
};

void populateBlockedList(HWND dialog, NetRulesDialogState& st) {
    st.items = listBlockedApps();
    HWND lv = GetDlgItem(dialog, IDC_TM_NET_LIST);
    ListView_DeleteAllItems(lv);
    for (int i = 0; i < int(st.items.size()); ++i) {
        LVITEMW item{};
        item.mask = LVIF_TEXT;
        item.iItem = i;
        item.pszText = st.items[i].name.data();
        ListView_InsertItem(lv, &item);
        ListView_SetItemText(lv, i, 1, st.items[i].exePath.data());
    }
    const bool hasAny = !st.items.empty();
    EnableWindow(GetDlgItem(dialog, IDC_TM_NET_CLEAR), hasAny);
    EnableWindow(GetDlgItem(dialog, IDC_TM_NET_UNBLOCK), FALSE);
    Str summary = hasAny ? L"以下程序当前已被 Windows 防火墙禁止联网（共 " + std::to_wstring(st.items.size()) + L" 项）："
                         : L"当前没有被本程序禁止联网的应用。";
    SetDlgItemTextW(dialog, IDC_TM_NET_INFO, summary.c_str());
}

INT_PTR CALLBACK netRulesProc(HWND dialog, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_INITDIALOG) {
        SetWindowLongPtrW(dialog, DWLP_USER, lp);
        auto* st = reinterpret_cast<NetRulesDialogState*>(lp);
        HWND lv = GetDlgItem(dialog, IDC_TM_NET_LIST);
        ListView_SetExtendedListViewStyle(lv, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_GRIDLINES);
        LVCOLUMNW col{};
        col.mask = LVCF_TEXT | LVCF_WIDTH;
        col.pszText = const_cast<LPWSTR>(L"程序名称");
        col.cx = 135;
        ListView_InsertColumn(lv, 0, &col);
        col.pszText = const_cast<LPWSTR>(L"可执行文件路径");
        col.cx = 310;
        ListView_InsertColumn(lv, 1, &col);
        populateBlockedList(dialog, *st);
        return TRUE;
    }
    auto* st = reinterpret_cast<NetRulesDialogState*>(GetWindowLongPtrW(dialog, DWLP_USER));
    if (!st) return FALSE;
    if (msg == WM_NOTIFY) {
        const auto* nm = reinterpret_cast<const NMHDR*>(lp);
        if (nm->idFrom == IDC_TM_NET_LIST && nm->code == LVN_ITEMCHANGED) {
            const int sel = ListView_GetNextItem(nm->hwndFrom, -1, LVNI_SELECTED);
            EnableWindow(GetDlgItem(dialog, IDC_TM_NET_UNBLOCK), sel >= 0);
        }
        return FALSE;
    }
    if (msg != WM_COMMAND) return FALSE;
    switch (LOWORD(wp)) {
    case IDCANCEL:
    case IDOK:
        EndDialog(dialog, st->changed ? IDOK : IDCANCEL);
        return TRUE;
    case IDC_TM_NET_UNBLOCK: {
        HWND lv = GetDlgItem(dialog, IDC_TM_NET_LIST);
        const int sel = ListView_GetNextItem(lv, -1, LVNI_SELECTED);
        if (sel >= 0 && sel < int(st->items.size())) {
            auto r = setAppNetworkBlocked(dialog, st->items[sel].exePath, false);
            if (r.error && r.error != ERROR_CANCELLED)
                showError(dialog, r.detail, r.error);
            else if (!r.error) {
                st->changed = true;
                populateBlockedList(dialog, *st);
            }
        }
        return TRUE;
    }
    case IDC_TM_NET_CLEAR: {
        auto r = clearAllBlockedApps(dialog);
        if (r.error && r.error != ERROR_CANCELLED)
            showError(dialog, r.detail, r.error);
        else if (!r.error) {
            st->changed = true;
            populateBlockedList(dialog, *st);
        }
        return TRUE;
    }
    }
    return FALSE;
}

} // namespace

Str normalizeExePath(const Str& path) {
    Str s = stripQuotes(path);
    for (wchar_t& ch : s) ch = wchar_t(std::towlower(ch));
    return s;
}

bool isProtectedNetworkExe(const Str& exePath) {
    if (exePath.empty()) return true;
    const Str norm = normalizeExePath(exePath);
    if (norm == normalizeExePath(currentExePath())) return true;
    const Str base = fileBaseName(norm);
    constexpr const wchar_t* protectedNames[] = {
        L"system",      L"smss.exe",       L"csrss.exe",      L"wininit.exe",  L"winlogon.exe",
        L"services.exe", L"lsass.exe",     L"svchost.exe",    L"dwm.exe",      L"explorer.exe",
        L"taskmgr.exe", L"taskmanager.exe", L"yuotaskmanager.exe", L"spoolsv.exe", L"fontdrvhost.exe"};
    for (const auto* p : protectedNames)
        if (base == p) return true;
    return false;
}

std::vector<BlockedApp> listBlockedApps() {
    std::vector<BlockedApp> result;
    ComInit com;
    if (FAILED(com.hr) && com.hr != RPC_E_CHANGED_MODE) return result;
    Microsoft::WRL::ComPtr<INetFwRules> rules;
    if (FAILED(openFirewallRules(rules)) || !rules) return result;

    std::unordered_set<Str> seen;
    enumerateOurRules(rules.Get(), [&](const Str&, const Str& appPath) {
        const Str norm = normalizeExePath(appPath);
        if (seen.insert(norm).second) {
            result.push_back({appPath, fileBaseName(appPath)});
        }
    });
    std::sort(result.begin(), result.end(),
              [](const BlockedApp& a, const BlockedApp& b) { return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0; });
    return result;
}

std::unordered_set<Str> queryBlockedExeSet() {
    std::unordered_set<Str> set;
    for (const auto& item : listBlockedApps()) set.insert(normalizeExePath(item.exePath));
    return set;
}

Result applyNetBlockDirect(const Str& exePath, bool block) {
    const Str clean = stripQuotes(exePath);
    if (clean.empty()) return {ERROR_INVALID_PARAMETER, L"未找到进程的可执行文件路径，无法配置防火墙规则。"};
    if (block && isProtectedNetworkExe(clean))
        return {ERROR_ACCESS_DENIED, L"为防止破坏系统核心网络功能，不允许禁止该系统关键进程联网。"};

    ComInit com;
    if (FAILED(com.hr) && com.hr != RPC_E_CHANGED_MODE)
        return {hrToWin32(com.hr), L"无法初始化 Windows 防火墙接口。"};

    Microsoft::WRL::ComPtr<INetFwRules> rules;
    HRESULT hr = openFirewallRules(rules);
    if (FAILED(hr) || !rules) return {hrToWin32(hr), L"无法访问 Windows Defender 防火墙规则。"};

    if (block) {
        if (!createBlockRule(rules.Get(), clean, true, hr))
            return {hrToWin32(hr), L"无法添加防火墙出站拦截规则（需要管理员权限）。"};
        if (!createBlockRule(rules.Get(), clean, false, hr))
            return {hrToWin32(hr), L"无法添加防火墙入站拦截规则（需要管理员权限）。"};
        terminateActiveTcpForExe(clean);
        return {};
    }

    // Unblock: remove both by deterministic rule name and by normalized ApplicationName under our grouping.
    const Str targetNorm = normalizeExePath(clean);
    std::vector<Str> toRemove;
    enumerateOurRules(rules.Get(), [&](const Str& name, const Str& appPath) {
        if (normalizeExePath(appPath) == targetNorm) toRemove.push_back(name);
    });
    toRemove.push_back(ruleNameFor(clean, true));
    toRemove.push_back(ruleNameFor(clean, false));
    for (const auto& rName : toRemove) {
        Bstr b(rName);
        rules->Remove(b);
    }
    return {};
}

Result clearAllNetBlocksDirect() {
    ComInit com;
    if (FAILED(com.hr) && com.hr != RPC_E_CHANGED_MODE)
        return {hrToWin32(com.hr), L"无法初始化 Windows 防火墙接口。"};
    Microsoft::WRL::ComPtr<INetFwRules> rules;
    HRESULT hr = openFirewallRules(rules);
    if (FAILED(hr) || !rules) return {hrToWin32(hr), L"无法访问 Windows Defender 防火墙规则。"};

    std::vector<Str> names;
    enumerateOurRules(rules.Get(), [&](const Str& name, const Str&) { names.push_back(name); });
    for (const auto& name : names) {
        Bstr b(name);
        rules->Remove(b);
    }
    return {};
}

Result setAppNetworkBlocked(HWND owner, const Str& exePath, bool block) {
    const Str clean = stripQuotes(exePath);
    if (clean.empty()) return {ERROR_INVALID_PARAMETER, L"无法获取该程序的可执行文件路径。"};
    if (block && isProtectedNetworkExe(clean))
        return {ERROR_ACCESS_DENIED, L"为防止破坏系统核心网络功能，不允许禁止该系统关键进程联网。"};
    if (isElevatedNow()) return applyNetBlockDirect(clean, block);
    return runElevatedNetHelper(owner, Str(block ? L"--net-block " : L"--net-unblock ") + quotePath(clean),
                                block ? L"无法禁止程序联网（需要管理员权限）。" : L"无法恢复程序联网（需要管理员权限）。");
}

Result clearAllBlockedApps(HWND owner) {
    if (isElevatedNow()) return clearAllNetBlocksDirect();
    return runElevatedNetHelper(owner, L"--net-clear-all", L"无法清除已禁网规则（需要管理员权限）。");
}

void blockedAppsDialog(HWND owner) {
    NetRulesDialogState st{};
    DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_TM_NET_RULES), owner, netRulesProc,
                    reinterpret_cast<LPARAM>(&st));
}

} // namespace tmgr
