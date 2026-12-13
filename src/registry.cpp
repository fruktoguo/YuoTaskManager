#include "registry.h"
#include "action_ids.h"
#include <shlobj.h>
#include <shlwapi.h>
#include <shellapi.h>
#include <wrl/client.h>
#include <cwctype>
#include <cwchar>
#include <fstream>
#include <sstream>

#pragma comment(lib, "Advapi32.lib")
#pragma comment(lib, "Comctl32.lib")
#pragma comment(lib, "Ole32.lib")
#pragma comment(lib, "Shell32.lib")
#pragma comment(lib, "Shlwapi.lib")

namespace tmgr {
namespace {

struct RegHandle {
    HKEY h{};
    ~RegHandle() {
        if (h) RegCloseKey(h);
    }
    operator HKEY() const { return h; }
};

int rw(RECT r) { return r.right - r.left; }
int rh(RECT r) { return r.bottom - r.top; }

Str trimWs(const Str& s) {
    const size_t a = s.find_first_not_of(L" \t\r\n");
    if (a == Str::npos) return {};
    return s.substr(a, s.find_last_not_of(L" \t\r\n") - a + 1);
}

bool containsCI(const Str& text, const Str& query) {
    return query.empty() || StrStrIW(text.c_str(), query.c_str()) != nullptr;
}

Str extractWideZ(const std::vector<BYTE>& data) {
    if (data.size() < sizeof(wchar_t)) return {};
    const auto* w = reinterpret_cast<const wchar_t*>(data.data());
    const size_t count = data.size() / sizeof(wchar_t);
    size_t len = wcsnlen(w, count);
    return Str(w, len);
}

std::vector<Str> extractMultiSz(const std::vector<BYTE>& data) {
    std::vector<Str> out;
    if (data.size() < sizeof(wchar_t)) return out;
    const auto* w = reinterpret_cast<const wchar_t*>(data.data());
    const size_t count = data.size() / sizeof(wchar_t);
    size_t i = 0;
    while (i < count) {
        size_t len = wcsnlen(w + i, count - i);
        if (len == 0) break;
        out.emplace_back(w + i, len);
        i += len + 1;
    }
    return out;
}

std::vector<BYTE> encodeWideZ(const Str& s) {
    std::vector<BYTE> out((s.size() + 1) * sizeof(wchar_t), 0);
    if (!s.empty()) memcpy(out.data(), s.data(), s.size() * sizeof(wchar_t));
    return out;
}

std::vector<BYTE> encodeMultiSz(const Str& multiline) {
    std::vector<wchar_t> buf;
    size_t pos = 0;
    while (pos <= multiline.size()) {
        size_t next = multiline.find(L'\n', pos);
        Str line = next == Str::npos ? multiline.substr(pos) : multiline.substr(pos, next - pos);
        if (!line.empty() && line.back() == L'\r') line.pop_back();
        if (!line.empty()) {
            buf.insert(buf.end(), line.begin(), line.end());
            buf.push_back(L'\0');
        }
        if (next == Str::npos) break;
        pos = next + 1;
    }
    if (buf.empty()) buf.push_back(L'\0');
    buf.push_back(L'\0');
    std::vector<BYTE> out(buf.size() * sizeof(wchar_t));
    memcpy(out.data(), buf.data(), out.size());
    return out;
}

bool parseHexBytes(const Str& text, std::vector<BYTE>& out) {
    out.clear();
    int hi = -1;
    for (wchar_t ch : text) {
        if (ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n' || ch == L',' || ch == L'-') continue;
        int v = -1;
        if (ch >= L'0' && ch <= L'9')
            v = ch - L'0';
        else if (ch >= L'a' && ch <= L'f')
            v = ch - L'a' + 10;
        else if (ch >= L'A' && ch <= L'F')
            v = ch - L'A' + 10;
        else
            return false;
        if (hi < 0)
            hi = v;
        else {
            out.push_back(BYTE((hi << 4) | v));
            hi = -1;
        }
    }
    if (hi >= 0) return false;
    return true;
}

Str formatHexBytes(const std::vector<BYTE>& data, size_t maxBytes = 0) {
    if (data.empty()) return {};
    const size_t n = maxBytes ? std::min(maxBytes, data.size()) : data.size();
    Str out;
    out.reserve(n * 3 + 4);
    wchar_t buf[4]{};
    for (size_t i = 0; i < n; ++i) {
        if (i) out += L' ';
        swprintf_s(buf, L"%02x", unsigned(data[i]));
        out += buf;
    }
    if (maxBytes && data.size() > maxBytes) out += L" ...";
    return out;
}

Str escapeRegFileString(const Str& s) {
    Str out;
    out.reserve(s.size() + 8);
    for (wchar_t ch : s) {
        if (ch == L'\\' || ch == L'"') out += L'\\';
        out += ch;
    }
    return out;
}

Str formatRegExportValue(const RegValueItem& item) {
    Str line = item.isDefault ? L"@" : (L"\"" + escapeRegFileString(item.name) + L"\"");
    line += L"=";
    if (item.type == REG_SZ) {
        line += L"\"" + escapeRegFileString(extractWideZ(item.data)) + L"\"";
    } else if (item.type == REG_DWORD && item.data.size() >= 4) {
        DWORD v = 0;
        memcpy(&v, item.data.data(), 4);
        wchar_t buf[24]{};
        swprintf_s(buf, L"dword:%08x", unsigned(v));
        line += buf;
    } else {
        if (item.type == REG_BINARY)
            line += L"hex:";
        else {
            wchar_t hdr[24]{};
            swprintf_s(hdr, L"hex(%x):", unsigned(item.type));
            line += hdr;
        }
        wchar_t byteBuf[4]{};
        for (size_t i = 0; i < item.data.size(); ++i) {
            if (i) line += L',';
            swprintf_s(byteBuf, L"%02x", unsigned(item.data[i]));
            line += byteBuf;
        }
    }
    return line;
}

void exportKeyRecursive(HKEY root, const Str& subPath, Str& out) {
    RegHandle key;
    if (RegOpenKeyExW(root, subPath.empty() ? nullptr : subPath.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &key.h) !=
        ERROR_SUCCESS)
        return;

    const Str full = subPath.empty() ? rootNameOf(root) : (rootNameOf(root) + L"\\" + subPath);
    out += L"\r\n[" + full + L"]\r\n";

    DWORD subKeys = 0, maxSubLen = 0, valCount = 0, maxValName = 0, maxValData = 0;
    if (RegQueryInfoKeyW(key, nullptr, nullptr, nullptr, &subKeys, &maxSubLen, nullptr, &valCount, &maxValName,
                         &maxValData, nullptr, nullptr) != ERROR_SUCCESS)
        return;

    std::vector<wchar_t> nameBuf(std::max<DWORD>(maxValName, 256) + 2);
    std::vector<BYTE> dataBuf(std::max<DWORD>(maxValData, 16));
    for (DWORD i = 0; i < valCount; ++i) {
        DWORD nLen = DWORD(nameBuf.size()), dLen = DWORD(dataBuf.size()), type = 0;
        if (RegEnumValueW(key, i, nameBuf.data(), &nLen, nullptr, &type, dataBuf.data(), &dLen) != ERROR_SUCCESS)
            continue;
        RegValueItem item;
        item.name = Str(nameBuf.data(), nLen);
        item.isDefault = item.name.empty();
        item.type = type;
        item.data.assign(dataBuf.begin(), dataBuf.begin() + dLen);
        out += formatRegExportValue(item) + L"\r\n";
    }

    std::vector<wchar_t> subBuf(std::max<DWORD>(maxSubLen, 256) + 2);
    std::vector<Str> children;
    children.reserve(subKeys);
    for (DWORD i = 0; i < subKeys; ++i) {
        DWORD len = DWORD(subBuf.size());
        if (RegEnumKeyExW(key, i, subBuf.data(), &len, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS)
            children.emplace_back(subBuf.data(), len);
    }
    std::sort(children.begin(), children.end(),
              [](const Str& a, const Str& b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });
    for (const auto& child : children) {
        exportKeyRecursive(root, subPath.empty() ? child : (subPath + L"\\" + child), out);
    }
}

bool confirmDialog(HWND owner, const Str& title, const Str& body, const Str& actionLabel, bool danger = true) {
    TASKDIALOG_BUTTON btn{101, actionLabel.c_str()};
    TASKDIALOGCONFIG cfg{sizeof(cfg)};
    cfg.hwndParent = owner;
    cfg.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW | TDF_SIZE_TO_CONTENT;
    cfg.pszWindowTitle = L"注册表编辑器";
    cfg.pszMainInstruction = title.c_str();
    cfg.pszContent = body.c_str();
    cfg.pszMainIcon = danger ? TD_WARNING_ICON : TD_INFORMATION_ICON;
    cfg.cButtons = 1;
    cfg.pButtons = &btn;
    cfg.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    cfg.nDefaultButton = IDCANCEL;
    int choice = 0;
    return SUCCEEDED(TaskDialogIndirect(&cfg, &choice, nullptr, nullptr)) && choice == 101;
}

// Prompt dialog for key / value name input.
struct KeyPromptState {
    Str title;
    Str prompt;
    Str text;
};

INT_PTR CALLBACK keyPromptProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_INITDIALOG) {
        SetWindowLongPtrW(dlg, DWLP_USER, lp);
        auto* st = reinterpret_cast<KeyPromptState*>(lp);
        SetWindowTextW(dlg, st->title.c_str());
        SetDlgItemTextW(dlg, IDC_TM_REG_KEY_PROMPT, st->prompt.c_str());
        SetDlgItemTextW(dlg, IDC_TM_REG_KEY_EDIT, st->text.c_str());
        SendDlgItemMessageW(dlg, IDC_TM_REG_KEY_EDIT, EM_SETSEL, 0, -1);
        SetFocus(GetDlgItem(dlg, IDC_TM_REG_KEY_EDIT));
        return FALSE;
    }
    auto* st = reinterpret_cast<KeyPromptState*>(GetWindowLongPtrW(dlg, DWLP_USER));
    if (!st || msg != WM_COMMAND) return FALSE;
    if (LOWORD(wp) == IDCANCEL) {
        EndDialog(dlg, IDCANCEL);
        return TRUE;
    }
    if (LOWORD(wp) == IDOK) {
        HWND ed = GetDlgItem(dlg, IDC_TM_REG_KEY_EDIT);
        Str val(GetWindowTextLengthW(ed) + 1, L'\0');
        val.resize(GetWindowTextW(ed, val.data(), int(val.size())));
        val = trimWs(val);
        if (val.empty() || val.find(L'\\') != Str::npos) {
            MessageBoxW(dlg, L"名称不能为空，且不能包含反斜杠“\\”。", L"注册表编辑器", MB_OK | MB_ICONWARNING);
            SetFocus(ed);
            return TRUE;
        }
        st->text = std::move(val);
        EndDialog(dlg, IDOK);
        return TRUE;
    }
    return FALSE;
}

// Edit / create registry value dialog.
struct ValueEditState {
    bool isNew = false;
    bool isDefault = false;
    Str name;
    DWORD type = REG_SZ;
    std::vector<BYTE> data;
    bool hexBase = true;
};

Str getDlgStr(HWND dlg, int id) {
    HWND ed = GetDlgItem(dlg, id);
    Str s(GetWindowTextLengthW(ed) + 1, L'\0');
    s.resize(GetWindowTextW(ed, s.data(), int(s.size())));
    return s;
}

bool parseIntegerStr(const Str& text, bool hex, bool qword, U64& out) {
    Str s = trimWs(text);
    if (s.empty()) {
        out = 0;
        return true;
    }
    if (s.starts_with(L"0x") || s.starts_with(L"0X")) {
        s = s.substr(2);
        hex = true;
    }
    if (s.empty()) return false;
    wchar_t* end = nullptr;
    errno = 0;
    const unsigned long long v = wcstoull(s.c_str(), &end, hex ? 16 : 10);
    if (errno == ERANGE || !end || *end != L'\0') return false;
    if (!qword && v > 0xFFFFFFFFULL) return false;
    out = U64(v);
    return true;
}

INT_PTR CALLBACK valueEditProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_INITDIALOG) {
        SetWindowLongPtrW(dlg, DWLP_USER, lp);
        auto* st = reinterpret_cast<ValueEditState*>(lp);
        SetWindowTextW(dlg, st->isNew ? L"新建注册表值" : L"编辑注册表值");
        SetDlgItemTextW(dlg, IDC_TM_REG_VAL_NAME, st->isDefault ? L"(默认)" : st->name.c_str());
        EnableWindow(GetDlgItem(dlg, IDC_TM_REG_VAL_NAME), st->isNew);
        SetDlgItemTextW(dlg, IDC_TM_REG_VAL_TYPE, formatRegType(st->type).c_str());

        const bool isNumeric = (st->type == REG_DWORD || st->type == REG_QWORD);
        ShowWindow(GetDlgItem(dlg, IDC_TM_REG_VAL_HEX), isNumeric ? SW_SHOW : SW_HIDE);
        ShowWindow(GetDlgItem(dlg, IDC_TM_REG_VAL_DEC), isNumeric ? SW_SHOW : SW_HIDE);
        CheckRadioButton(dlg, IDC_TM_REG_VAL_HEX, IDC_TM_REG_VAL_DEC,
                         st->hexBase ? IDC_TM_REG_VAL_HEX : IDC_TM_REG_VAL_DEC);

        Str initialText;
        Str hint;
        if (st->type == REG_SZ || st->type == REG_EXPAND_SZ) {
            initialText = extractWideZ(st->data);
            hint = st->type == REG_EXPAND_SZ ? L"支持环境变量，例如 %SystemRoot%\\System32" : L"直接输入字符串内容。";
        } else if (st->type == REG_DWORD) {
            DWORD v = 0;
            if (st->data.size() >= 4) memcpy(&v, st->data.data(), 4);
            wchar_t buf[32]{};
            swprintf_s(buf, st->hexBase ? L"%x" : L"%u", unsigned(v));
            initialText = buf;
            hint = L"32 位无符号整数（0 ~ 4294967295 / 0xffffffff）。";
        } else if (st->type == REG_QWORD) {
            U64 v = 0;
            if (st->data.size() >= 8) memcpy(&v, st->data.data(), 8);
            wchar_t buf[32]{};
            swprintf_s(buf, st->hexBase ? L"%llx" : L"%llu", static_cast<unsigned long long>(v));
            initialText = buf;
            hint = L"64 位无符号整数。";
        } else if (st->type == REG_MULTI_SZ) {
            for (const auto& line : extractMultiSz(st->data)) {
                if (!initialText.empty()) initialText += L"\r\n";
                initialText += line;
            }
            hint = L"多字符串：每行代表一个独立条目。";
        } else {
            initialText = formatHexBytes(st->data);
            hint = L"十六进制字节序列，例如：02 00 00 00 ff 1a（空格或逗号分隔）。";
        }
        SetDlgItemTextW(dlg, IDC_TM_REG_VAL_DATA, initialText.c_str());
        SetDlgItemTextW(dlg, IDC_TM_REG_VAL_HINT, hint.c_str());

        HWND focusTarget = GetDlgItem(dlg, st->isNew ? IDC_TM_REG_VAL_NAME : IDC_TM_REG_VAL_DATA);
        SendMessageW(focusTarget, EM_SETSEL, 0, -1);
        SetFocus(focusTarget);
        return FALSE;
    }
    auto* st = reinterpret_cast<ValueEditState*>(GetWindowLongPtrW(dlg, DWLP_USER));
    if (!st || msg != WM_COMMAND) return FALSE;
    switch (LOWORD(wp)) {
    case IDCANCEL:
        EndDialog(dlg, IDCANCEL);
        return TRUE;
    case IDC_TM_REG_VAL_HEX:
    case IDC_TM_REG_VAL_DEC: {
        const bool wantHex = LOWORD(wp) == IDC_TM_REG_VAL_HEX;
        if (wantHex == st->hexBase) return TRUE;
        U64 v = 0;
        if (parseIntegerStr(getDlgStr(dlg, IDC_TM_REG_VAL_DATA), st->hexBase, st->type == REG_QWORD, v)) {
            wchar_t buf[32]{};
            swprintf_s(buf, wantHex ? L"%llx" : L"%llu", static_cast<unsigned long long>(v));
            SetDlgItemTextW(dlg, IDC_TM_REG_VAL_DATA, buf);
        }
        st->hexBase = wantHex;
        return TRUE;
    }
    case IDOK: {
        if (st->isNew) {
            Str nm = trimWs(getDlgStr(dlg, IDC_TM_REG_VAL_NAME));
            if (nm.empty()) {
                MessageBoxW(dlg, L"请输入数值名称。", L"注册表编辑器", MB_OK | MB_ICONWARNING);
                SetFocus(GetDlgItem(dlg, IDC_TM_REG_VAL_NAME));
                return TRUE;
            }
            st->name = nm;
        }
        const Str raw = getDlgStr(dlg, IDC_TM_REG_VAL_DATA);
        if (st->type == REG_SZ || st->type == REG_EXPAND_SZ) {
            st->data = encodeWideZ(raw);
        } else if (st->type == REG_DWORD || st->type == REG_QWORD) {
            U64 v = 0;
            if (!parseIntegerStr(raw, st->hexBase, st->type == REG_QWORD, v)) {
                MessageBoxW(dlg, L"数值格式无效或超出范围，请检查输入。", L"注册表编辑器", MB_OK | MB_ICONWARNING);
                SetFocus(GetDlgItem(dlg, IDC_TM_REG_VAL_DATA));
                return TRUE;
            }
            const size_t sz = st->type == REG_QWORD ? 8 : 4;
            st->data.resize(sz);
            memcpy(st->data.data(), &v, sz);
        } else if (st->type == REG_MULTI_SZ) {
            st->data = encodeMultiSz(raw);
        } else {
            std::vector<BYTE> bytes;
            if (!parseHexBytes(raw, bytes)) {
                MessageBoxW(dlg, L"十六进制数据格式无效，请输入偶数个十六进制字符（0-9, A-F）。", L"注册表编辑器",
                            MB_OK | MB_ICONWARNING);
                SetFocus(GetDlgItem(dlg, IDC_TM_REG_VAL_DATA));
                return TRUE;
            }
            st->data = std::move(bytes);
        }
        EndDialog(dlg, IDOK);
        return TRUE;
    }
    }
    return FALSE;
}

void drawTextGdi(HDC dc, RECT r, const Str& str, HFONT font, COLORREF color, UINT align = DT_LEFT) {
    if (str.empty() || r.right <= r.left || r.bottom <= r.top) return;
    SelectObject(dc, font);
    SetTextColor(dc, color);
    SIZE sz{};
    const int len = int(str.size());
    if (len <= 64 && GetTextExtentPoint32W(dc, str.c_str(), len, &sz) && sz.cx <= r.right - r.left) {
        const int x = align == DT_RIGHT    ? r.right - sz.cx
                      : align == DT_CENTER ? (r.left + r.right - sz.cx) / 2
                                           : r.left;
        ExtTextOutW(dc, x, (r.top + r.bottom - sz.cy) / 2, ETO_CLIPPED, &r, str.c_str(), len, nullptr);
    } else {
        DrawTextW(dc, str.c_str(), len, &r, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX | align);
    }
}

} // namespace

Str RegNode::fullPath() const {
    return subPath.empty() ? rootNameOf(root) : (rootNameOf(root) + L"\\" + subPath);
}

Str rootNameOf(HKEY root) {
    if (root == HKEY_CLASSES_ROOT) return L"HKEY_CLASSES_ROOT";
    if (root == HKEY_CURRENT_USER) return L"HKEY_CURRENT_USER";
    if (root == HKEY_LOCAL_MACHINE) return L"HKEY_LOCAL_MACHINE";
    if (root == HKEY_USERS) return L"HKEY_USERS";
    if (root == HKEY_CURRENT_CONFIG) return L"HKEY_CURRENT_CONFIG";
    return {};
}

bool parseRegistryPath(const Str& input, HKEY& outRoot, Str& outSubPath) {
    Str s = trimWs(input);
    if (s.size() >= 2 && s.front() == L'[' && s.back() == L']') s = trimWs(s.substr(1, s.size() - 2));
    for (wchar_t& ch : s)
        if (ch == L'/') ch = L'\\';
    while (!s.empty() && s.front() == L'\\') s.erase(s.begin());
    while (!s.empty() && s.back() == L'\\') s.pop_back();
    if (s.starts_with(L"计算机\\")) s = s.substr(4);
    else if (s.size() > 9 && CompareStringOrdinal(s.c_str(), 9, L"Computer\\", 9, TRUE) == CSTR_EQUAL)
        s = s.substr(9);
    if (s.empty()) return false;

    const size_t sep = s.find(L'\\');
    const Str head = sep == Str::npos ? s : s.substr(0, sep);
    Str rest = sep == Str::npos ? Str{} : s.substr(sep + 1);
    while (!rest.empty() && rest.front() == L'\\') rest.erase(rest.begin());
    while (!rest.empty() && rest.back() == L'\\') rest.pop_back();

    auto eq = [&](const wchar_t* tag) { return _wcsicmp(head.c_str(), tag) == 0; };
    if (eq(L"HKCR") || eq(L"HKEY_CLASSES_ROOT"))
        outRoot = HKEY_CLASSES_ROOT;
    else if (eq(L"HKCU") || eq(L"HKEY_CURRENT_USER"))
        outRoot = HKEY_CURRENT_USER;
    else if (eq(L"HKLM") || eq(L"HKEY_LOCAL_MACHINE"))
        outRoot = HKEY_LOCAL_MACHINE;
    else if (eq(L"HKU") || eq(L"HKEY_USERS"))
        outRoot = HKEY_USERS;
    else if (eq(L"HKCC") || eq(L"HKEY_CURRENT_CONFIG"))
        outRoot = HKEY_CURRENT_CONFIG;
    else
        return false;

    outSubPath = std::move(rest);
    return true;
}

Str formatRegType(DWORD type) {
    switch (type) {
    case REG_SZ:
        return L"REG_SZ";
    case REG_EXPAND_SZ:
        return L"REG_EXPAND_SZ";
    case REG_BINARY:
        return L"REG_BINARY";
    case REG_DWORD:
        return L"REG_DWORD";
    case REG_DWORD_BIG_ENDIAN:
        return L"REG_DWORD_BIG_ENDIAN";
    case REG_LINK:
        return L"REG_LINK";
    case REG_MULTI_SZ:
        return L"REG_MULTI_SZ";
    case REG_QWORD:
        return L"REG_QWORD";
    case REG_NONE:
        return L"REG_NONE";
    default:
        return L"REG_" + std::to_wstring(type);
    }
}

Str formatRegData(DWORD type, const std::vector<BYTE>& data, bool isSet) {
    if (!isSet) return L"(数值未设置)";
    if (type == REG_SZ || type == REG_EXPAND_SZ) return extractWideZ(data);
    if (type == REG_DWORD) {
        if (data.size() < 4) return L"(无效 DWORD 值)";
        DWORD v = 0;
        memcpy(&v, data.data(), 4);
        wchar_t buf[64]{};
        swprintf_s(buf, L"0x%08x (%u)", unsigned(v), unsigned(v));
        return buf;
    }
    if (type == REG_QWORD) {
        if (data.size() < 8) return L"(无效 QWORD 值)";
        U64 v = 0;
        memcpy(&v, data.data(), 8);
        wchar_t buf[80]{};
        swprintf_s(buf, L"0x%016llx (%llu)", static_cast<unsigned long long>(v), static_cast<unsigned long long>(v));
        return buf;
    }
    if (type == REG_MULTI_SZ) {
        Str out;
        for (const auto& s : extractMultiSz(data)) {
            if (!out.empty()) out += L"  |  ";
            out += s;
        }
        return out;
    }
    if (data.empty()) return L"(长度为零的二进制值)";
    return formatHexBytes(data, 48);
}

Str serializeRegKeyPreview(HKEY root, const Str& subPath, const std::vector<RegValueItem>& values) {
    Str out = L"Windows Registry Editor Version 5.00\r\n\r\n[";
    out += subPath.empty() ? rootNameOf(root) : (rootNameOf(root) + L"\\" + subPath);
    out += L"]\r\n";
    for (const auto& v : values) {
        if (!v.isSet) continue;
        out += formatRegExportValue(v) + L"\r\n";
    }
    return out;
}

bool isHighRiskRegistryPath(HKEY root, const Str& subPath) {
    if (subPath.empty()) return true;
    if (root == HKEY_LOCAL_MACHINE) {
        auto starts = [&](const wchar_t* p) {
            const size_t n = wcslen(p);
            return subPath.size() >= n && CompareStringOrdinal(subPath.c_str(), int(n), p, int(n), TRUE) == CSTR_EQUAL;
        };
        if (starts(L"SYSTEM") || starts(L"SAM") || starts(L"SECURITY") || starts(L"HARDWARE") || starts(L"BCD"))
            return true;
        if (_wcsicmp(subPath.c_str(), L"SOFTWARE") == 0 ||
            _wcsicmp(subPath.c_str(), L"SOFTWARE\\Microsoft") == 0 ||
            _wcsicmp(subPath.c_str(), L"SOFTWARE\\Microsoft\\Windows") == 0 ||
            _wcsicmp(subPath.c_str(), L"SOFTWARE\\Microsoft\\Windows NT") == 0)
            return true;
    }
    return false;
}

const std::vector<RegistryView::Bookmark>& RegistryView::bookmarks() {
    static const std::vector<Bookmark> list = {
        {L"启动项 · 当前用户 (Run)", L"HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run"},
        {L"启动项 · 本机所有用户 (Run)", L"HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run"},
        {L"任务管理器替换项 (IFEO)",
         L"HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Image File Execution Options\\taskmgr.exe"},
        {L"YuoTaskManager 配置", L"HKEY_CURRENT_USER\\Software\\YuoTaskManager"},
        {L"已安装应用 · 当前用户", L"HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall"},
        {L"已安装应用 · 本机", L"HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall"},
        {L"系统环境变量", L"HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment"},
        {L"Windows 个性化主题", L"HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize"},
        {L"桌面右键菜单 (Directory)", L"HKEY_CLASSES_ROOT\\Directory\\Background\\shell"},
    };
    return list;
}

RegistryView::RegistryView() = default;

void RegistryView::setSavedLayout(int split, int c0, int c1, const Str& path) {
    splitDip = double(std::clamp(split, 165, 640));
    splitSpring.snap(splitDip);
    col0Dip = double(std::clamp(c0, 90, 900));
    col1Dip = double(std::clamp(c1, 80, 480));
    savedPath = path;
}

void RegistryView::ensureInitialized() {
    if (initialized) return;
    initialized = true;
    roots.clear();
    const HKEY hives[] = {HKEY_CLASSES_ROOT, HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE, HKEY_USERS, HKEY_CURRENT_CONFIG};
    for (HKEY h : hives) {
        auto node = std::make_unique<RegNode>();
        node->root = h;
        node->name = rootNameOf(h);
        node->depth = 0;
        node->hasChildren = true;
        roots.push_back(std::move(node));
    }
    if (savedPath.empty() || !navigateTo(savedPath)) {
        navigateTo(L"HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run");
    }
}

void RegistryView::loadChildren(RegNode& node) {
    node.children.clear();
    node.loaded = true;
    RegHandle key;
    if (RegOpenKeyExW(node.root, node.subPath.empty() ? nullptr : node.subPath.c_str(), 0,
                      KEY_ENUMERATE_SUB_KEYS | KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key.h) != ERROR_SUCCESS) {
        node.hasChildren = false;
        return;
    }
    DWORD count = 0, maxLen = 0;
    if (RegQueryInfoKeyW(key, nullptr, nullptr, nullptr, &count, &maxLen, nullptr, nullptr, nullptr, nullptr, nullptr,
                         nullptr) != ERROR_SUCCESS) {
        node.hasChildren = false;
        return;
    }
    std::vector<wchar_t> buf(std::max<DWORD>(maxLen, 256) + 2);
    std::vector<Str> names;
    names.reserve(count);
    for (DWORD i = 0; i < count; ++i) {
        DWORD len = DWORD(buf.size());
        if (RegEnumKeyExW(key, i, buf.data(), &len, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS)
            names.emplace_back(buf.data(), len);
    }
    std::sort(names.begin(), names.end(), [](const Str& a, const Str& b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });
    node.children.reserve(names.size());
    for (const auto& name : names) {
        auto child = std::make_unique<RegNode>();
        child->root = node.root;
        child->subPath = node.subPath.empty() ? name : (node.subPath + L"\\" + name);
        child->name = name;
        child->depth = node.depth + 1;
        child->parent = &node;
        // Quick lightweight probe for expand chevron without recursing.
        RegHandle sub;
        if (RegOpenKeyExW(key, name.c_str(), 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &sub.h) == ERROR_SUCCESS) {
            DWORD subCount = 0;
            if (RegQueryInfoKeyW(sub, nullptr, nullptr, nullptr, &subCount, nullptr, nullptr, nullptr, nullptr, nullptr,
                                 nullptr, nullptr) == ERROR_SUCCESS)
                child->hasChildren = subCount > 0;
        }
        node.children.push_back(std::move(child));
    }
    node.hasChildren = !node.children.empty();
}

void RegistryView::rebuildVisible() {
    visibleNodes.clear();
    std::function<void(RegNode*)> walk = [&](RegNode* n) {
        visibleNodes.push_back(n);
        if (n->expanded) {
            for (auto& ch : n->children) walk(ch.get());
        }
    };
    for (auto& r : roots) walk(r.get());
}

void RegistryView::loadValues() {
    values.clear();
    filteredIndices.clear();
    selectedVal = -1;
    accessDenied = false;
    statusMessage.clear();
    if (!selectedNode) return;

    RegHandle key;
    const DWORD err = RegOpenKeyExW(selectedNode->root,
                                    selectedNode->subPath.empty() ? nullptr : selectedNode->subPath.c_str(), 0,
                                    KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key.h);
    if (err != ERROR_SUCCESS) {
        accessDenied = (err == ERROR_ACCESS_DENIED);
        statusMessage = accessDenied ? L"访问被拒绝：请以管理员身份运行任务管理器以查看或编辑此项。"
                                     : L"无法打开注册表项（错误代码 " + std::to_wstring(err) + L"）。";
        return;
    }

    DWORD valCount = 0, maxName = 0, maxData = 0;
    if (RegQueryInfoKeyW(key, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &valCount, &maxName, &maxData,
                         nullptr, nullptr) != ERROR_SUCCESS)
        return;

    std::vector<wchar_t> nameBuf(std::max<DWORD>(maxName, 256) + 2);
    std::vector<BYTE> dataBuf(std::max<DWORD>(maxData, 16));
    bool hasDefault = false;
    std::vector<RegValueItem> others;
    others.reserve(valCount);

    for (DWORD i = 0; i < valCount; ++i) {
        DWORD nLen = DWORD(nameBuf.size()), dLen = DWORD(dataBuf.size()), type = 0;
        if (RegEnumValueW(key, i, nameBuf.data(), &nLen, nullptr, &type, dataBuf.data(), &dLen) != ERROR_SUCCESS)
            continue;
        RegValueItem item;
        item.name = Str(nameBuf.data(), nLen);
        item.isDefault = item.name.empty();
        item.type = type;
        item.data.assign(dataBuf.begin(), dataBuf.begin() + dLen);
        item.isSet = true;
        item.typeLabel = formatRegType(type);
        item.displayData = formatRegData(type, item.data, true);
        if (item.isDefault) {
            values.insert(values.begin(), std::move(item));
            hasDefault = true;
        } else {
            others.push_back(std::move(item));
        }
    }
    if (!hasDefault) {
        RegValueItem def;
        def.isDefault = true;
        def.isSet = false;
        def.type = REG_SZ;
        def.typeLabel = L"REG_SZ";
        def.displayData = L"(数值未设置)";
        values.insert(values.begin(), std::move(def));
    }
    std::sort(others.begin(), others.end(),
              [](const RegValueItem& a, const RegValueItem& b) { return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0; });
    for (auto& o : others) values.push_back(std::move(o));

    applyFilter();
}

void RegistryView::applyFilter() {
    filteredIndices.clear();
    for (int i = 0; i < int(values.size()); ++i) {
        const auto& v = values[i];
        const Str displayName = v.isDefault ? L"(默认)" : v.name;
        if (containsCI(displayName, filter) || containsCI(v.displayData, filter) || containsCI(v.typeLabel, filter))
            filteredIndices.push_back(i);
    }
    if (selectedVal >= int(filteredIndices.size())) selectedVal = filteredIndices.empty() ? -1 : 0;
    valScroll = 0;
    valScrollSpring.snap(0.0);
}

void RegistryView::setFilter(const Str& query) {
    filter = query;
    applyFilter();
}

int RegistryView::indexOfNode(const RegNode* node) const {
    for (int i = 0; i < int(visibleNodes.size()); ++i)
        if (visibleNodes[i] == node) return i;
    return -1;
}

void RegistryView::ensureTreeVisible(int idx) {
    if (idx < 0 || rowH <= 0) return;
    const int viewH = rh(treeRect);
    if (viewH <= 0) return;
    const int maxS = std::max(0, int(visibleNodes.size()) * rowH - viewH);
    double target = treeScrollSpring.initialized ? treeScrollSpring.target : double(treeScroll);
    if (idx * rowH < target) target = double(idx * rowH);
    if ((idx + 1) * rowH > target + viewH) target = double((idx + 1) * rowH - viewH);
    target = std::clamp(target, 0.0, double(maxS));
    if (treeScrollSpring.initialized)
        treeScrollSpring.setTarget(target);
    else {
        treeScroll = int(target);
        treeScrollSpring.snap(target);
    }
}

void RegistryView::ensureValVisible(int idx) {
    if (idx < 0 || rowH <= 0) return;
    const int viewH = rh(valBodyRect);
    if (viewH <= 0) return;
    const int maxS = std::max(0, int(filteredIndices.size()) * rowH - viewH);
    double target = valScrollSpring.initialized ? valScrollSpring.target : double(valScroll);
    if (idx * rowH < target) target = double(idx * rowH);
    if ((idx + 1) * rowH > target + viewH) target = double((idx + 1) * rowH - viewH);
    target = std::clamp(target, 0.0, double(maxS));
    if (valScrollSpring.initialized)
        valScrollSpring.setTarget(target);
    else {
        valScroll = int(target);
        valScrollSpring.snap(target);
    }
}

void RegistryView::selectNode(RegNode* node, bool ensure) {
    if (!node) return;
    selectedNode = node;
    loadValues();
    if (ensure) ensureTreeVisible(indexOfNode(node));
}

void RegistryView::toggleNode(RegNode* node) {
    if (!node || !node->hasChildren) return;
    if (!node->expanded) {
        if (!node->loaded) loadChildren(*node);
        node->expanded = !node->children.empty();
    } else {
        node->expanded = false;
        // If current selection was inside collapsed subtree, move selection to this parent node.
        for (RegNode* cur = selectedNode; cur; cur = cur->parent) {
            if (cur == node && selectedNode != node) {
                selectNode(node, false);
                break;
            }
        }
    }
    rebuildVisible();
}

bool RegistryView::navigateTo(const Str& path) {
    ensureInitialized();
    HKEY root{};
    Str sub;
    if (!parseRegistryPath(path, root, sub)) {
        statusMessage = L"无效的注册表路径格式。示例：HKCU\\Software\\Microsoft";
        return false;
    }
    RegNode* cur = nullptr;
    for (auto& r : roots) {
        if (r->root == root) {
            cur = r.get();
            break;
        }
    }
    if (!cur) return false;

    size_t pos = 0;
    while (pos < sub.size()) {
        const size_t next = sub.find(L'\\', pos);
        const Str seg = next == Str::npos ? sub.substr(pos) : sub.substr(pos, next - pos);
        if (!cur->loaded) loadChildren(*cur);
        cur->expanded = true;
        RegNode* match = nullptr;
        for (auto& ch : cur->children) {
            if (_wcsicmp(ch->name.c_str(), seg.c_str()) == 0) {
                match = ch.get();
                break;
            }
        }
        if (!match) {
            rebuildVisible();
            selectNode(cur, true);
            statusMessage = L"找不到子项“" + seg + L"”，已定位到最近存在的上级路径。";
            return false;
        }
        cur = match;
        if (next == Str::npos) break;
        pos = next + 1;
    }
    rebuildVisible();
    selectNode(cur, true);
    return true;
}

void RegistryView::goParent() {
    if (selectedNode && selectedNode->parent) selectNode(selectedNode->parent, true);
}

void RegistryView::refreshCurrent() {
    ensureInitialized();
    if (!selectedNode) return;
    const Str path = selectedNode->fullPath();
    if (selectedNode->loaded) {
        const bool wasExpanded = selectedNode->expanded;
        loadChildren(*selectedNode);
        selectedNode->expanded = wasExpanded && !selectedNode->children.empty();
        rebuildVisible();
    }
    loadValues();
    if (statusMessage.empty()) statusMessage = L"已刷新：" + path;
}

Str RegistryView::currentFullPath() const {
    return selectedNode ? selectedNode->fullPath() : Str{};
}

const RegValueItem* RegistryView::currentValue() const {
    if (selectedVal < 0 || selectedVal >= int(filteredIndices.size())) return nullptr;
    const int idx = filteredIndices[selectedVal];
    return idx >= 0 && idx < int(values.size()) ? &values[idx] : nullptr;
}

Result RegistryView::createSubKeyInteractive(HWND owner) {
    if (!selectedNode) return {};
    KeyPromptState ps{L"新建子项", L"将在以下路径下创建新子项：\n" + selectedNode->fullPath(), L"新项 #1"};
    if (DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_TM_REG_KEY), owner, keyPromptProc,
                        reinterpret_cast<LPARAM>(&ps)) != IDOK)
        return {};

    const Str targetSub = selectedNode->subPath.empty() ? ps.text : (selectedNode->subPath + L"\\" + ps.text);
    RegHandle created;
    DWORD disp = 0;
    const DWORD err = RegCreateKeyExW(selectedNode->root, targetSub.c_str(), 0, nullptr, 0,
                                      KEY_READ | KEY_WRITE | KEY_WOW64_64KEY, nullptr, &created.h, &disp);
    if (err != ERROR_SUCCESS)
        return {err, err == ERROR_ACCESS_DENIED ? L"无法创建子项：需要管理员权限或目标受系统保护。" : L"无法创建注册表子项。"};

    loadChildren(*selectedNode);
    selectedNode->expanded = true;
    rebuildVisible();
    for (auto& ch : selectedNode->children) {
        if (_wcsicmp(ch->name.c_str(), ps.text.c_str()) == 0) {
            selectNode(ch.get(), true);
            break;
        }
    }
    return {};
}

Result RegistryView::renameSubKeyInteractive(HWND owner) {
    if (!selectedNode || !selectedNode->parent)
        return {ERROR_ACCESS_DENIED, L"不允许重命名注册表根键。"};
    if (isHighRiskRegistryPath(selectedNode->root, selectedNode->subPath))
        return {ERROR_ACCESS_DENIED, L"不允许重命名系统核心注册表路径。"};

    KeyPromptState ps{L"重命名子项", L"输入新的子项名称：", selectedNode->name};
    if (DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_TM_REG_KEY), owner, keyPromptProc,
                        reinterpret_cast<LPARAM>(&ps)) != IDOK)
        return {};
    if (_wcsicmp(ps.text.c_str(), selectedNode->name.c_str()) == 0) return {};

    const Str oldName = selectedNode->name;
    RegNode* parent = selectedNode->parent;
    RegHandle parentKey;
    DWORD err = RegOpenKeyExW(parent->root, parent->subPath.empty() ? nullptr : parent->subPath.c_str(), 0,
                              KEY_WRITE | KEY_WOW64_64KEY, &parentKey.h);
    if (err != ERROR_SUCCESS) return {err, L"无法打开父键进行重命名。"};
    err = RegRenameKey(parentKey, oldName.c_str(), ps.text.c_str());
    if (err != ERROR_SUCCESS)
        return {err, err == ERROR_ACCESS_DENIED ? L"重命名失败：需要管理员权限或目标项正被占用。" : L"无法重命名注册表子项。"};

    selectedNode = parent;
    loadChildren(*parent);
    parent->expanded = true;
    rebuildVisible();
    for (auto& ch : parent->children) {
        if (_wcsicmp(ch->name.c_str(), ps.text.c_str()) == 0) {
            selectNode(ch.get(), true);
            break;
        }
    }
    return {};
}

Result RegistryView::deleteSubKeyInteractive(HWND owner) {
    if (!selectedNode || !selectedNode->parent)
        return {ERROR_ACCESS_DENIED, L"不允许删除注册表根键。"};
    const bool highRisk = isHighRiskRegistryPath(selectedNode->root, selectedNode->subPath);
    Str body = L"目标路径：\n" + selectedNode->fullPath() + L"\n\n删除后将永久移除该项及其所有子项和数值，无法撤销。";
    if (highRisk) body = L"【高危系统路径警告】删除系统核心注册表项可能导致 Windows 无法启动！\n\n" + body;
    if (!confirmDialog(owner, L"确定要永久删除此注册表项吗？", body, L"永久删除", true)) return {};

    const Str delName = selectedNode->name;
    RegNode* parent = selectedNode->parent;
    RegHandle parentKey;
    DWORD err = RegOpenKeyExW(parent->root, parent->subPath.empty() ? nullptr : parent->subPath.c_str(), 0,
                              DELETE | KEY_ENUMERATE_SUB_KEYS | KEY_QUERY_VALUE | KEY_WOW64_64KEY, &parentKey.h);
    if (err != ERROR_SUCCESS) return {err, L"无法打开父键进行删除。"};
    err = RegDeleteTreeW(parentKey, delName.c_str());
    if (err == ERROR_SUCCESS) err = RegDeleteKeyExW(parentKey, delName.c_str(), KEY_WOW64_64KEY, 0);
    if (err != ERROR_SUCCESS)
        return {err, err == ERROR_ACCESS_DENIED ? L"删除失败：需要管理员权限或目标受系统保护。" : L"无法删除注册表子项。"};

    selectedNode = parent;
    loadChildren(*parent);
    rebuildVisible();
    selectNode(parent, true);
    return {};
}

Result RegistryView::createValueInteractive(HWND owner, DWORD type) {
    if (!selectedNode) return {};
    ValueEditState vs;
    vs.isNew = true;
    vs.type = type;
    vs.name = L"新值 #1";
    if (type == REG_DWORD) vs.data.assign(4, 0);
    if (type == REG_QWORD) vs.data.assign(8, 0);
    if (DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_TM_REG_VALUE), owner, valueEditProc,
                        reinterpret_cast<LPARAM>(&vs)) != IDOK)
        return {};

    RegHandle key;
    DWORD err = RegOpenKeyExW(selectedNode->root, selectedNode->subPath.empty() ? nullptr : selectedNode->subPath.c_str(),
                              0, KEY_SET_VALUE | KEY_WOW64_64KEY, &key.h);
    if (err != ERROR_SUCCESS)
        return {err, err == ERROR_ACCESS_DENIED ? L"无法写入数值：需要管理员权限。" : L"无法打开目标注册表项。"};

    err = RegSetValueExW(key, vs.name.c_str(), 0, vs.type, vs.data.empty() ? nullptr : vs.data.data(),
                         DWORD(vs.data.size()));
    if (err != ERROR_SUCCESS) return {err, L"写入注册表数值失败。"};

    loadValues();
    for (int i = 0; i < int(filteredIndices.size()); ++i) {
        if (_wcsicmp(values[filteredIndices[i]].name.c_str(), vs.name.c_str()) == 0) {
            selectedVal = i;
            ensureValVisible(i);
            break;
        }
    }
    return {};
}

Result RegistryView::editSelectedValueInteractive(HWND owner) {
    if (!selectedNode) return {};
    const RegValueItem* cur = currentValue();
    if (!cur) return {};

    ValueEditState vs;
    vs.isNew = false;
    vs.isDefault = cur->isDefault;
    vs.name = cur->name;
    vs.type = cur->type;
    vs.data = cur->data;
    if (DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_TM_REG_VALUE), owner, valueEditProc,
                        reinterpret_cast<LPARAM>(&vs)) != IDOK)
        return {};

    RegHandle key;
    DWORD err = RegOpenKeyExW(selectedNode->root, selectedNode->subPath.empty() ? nullptr : selectedNode->subPath.c_str(),
                              0, KEY_SET_VALUE | KEY_WOW64_64KEY, &key.h);
    if (err != ERROR_SUCCESS)
        return {err, err == ERROR_ACCESS_DENIED ? L"无法修改数值：需要管理员权限。" : L"无法打开目标注册表项。"};

    err = RegSetValueExW(key, vs.isDefault ? nullptr : vs.name.c_str(), 0, vs.type,
                         vs.data.empty() ? nullptr : vs.data.data(), DWORD(vs.data.size()));
    if (err != ERROR_SUCCESS) return {err, L"保存注册表数值失败。"};

    const Str keepName = vs.name;
    const bool keepDef = vs.isDefault;
    loadValues();
    for (int i = 0; i < int(filteredIndices.size()); ++i) {
        const auto& item = values[filteredIndices[i]];
        if ((keepDef && item.isDefault) || (!keepDef && _wcsicmp(item.name.c_str(), keepName.c_str()) == 0)) {
            selectedVal = i;
            ensureValVisible(i);
            break;
        }
    }
    return {};
}

Result RegistryView::renameSelectedValueInteractive(HWND owner) {
    if (!selectedNode) return {};
    const RegValueItem* cur = currentValue();
    if (!cur || cur->isDefault) return {ERROR_INVALID_PARAMETER, L"无法重命名“(默认)”数值。"};

    KeyPromptState ps{L"重命名数值", L"输入新的数值名称：", cur->name};
    if (DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_TM_REG_KEY), owner, keyPromptProc,
                        reinterpret_cast<LPARAM>(&ps)) != IDOK)
        return {};
    if (_wcsicmp(ps.text.c_str(), cur->name.c_str()) == 0) return {};

    RegHandle key;
    DWORD err = RegOpenKeyExW(selectedNode->root, selectedNode->subPath.empty() ? nullptr : selectedNode->subPath.c_str(),
                              0, KEY_SET_VALUE | KEY_WOW64_64KEY, &key.h);
    if (err != ERROR_SUCCESS) return {err, L"无法打开注册表项进行重命名（需要管理员权限）。"};

    err = RegSetValueExW(key, ps.text.c_str(), 0, cur->type, cur->data.empty() ? nullptr : cur->data.data(),
                         DWORD(cur->data.size()));
    if (err != ERROR_SUCCESS) return {err, L"写入新名称数值失败。"};
    RegDeleteValueW(key, cur->name.c_str());

    loadValues();
    for (int i = 0; i < int(filteredIndices.size()); ++i) {
        if (_wcsicmp(values[filteredIndices[i]].name.c_str(), ps.text.c_str()) == 0) {
            selectedVal = i;
            ensureValVisible(i);
            break;
        }
    }
    return {};
}

Result RegistryView::deleteSelectedValueInteractive(HWND owner) {
    if (!selectedNode) return {};
    const RegValueItem* cur = currentValue();
    if (!cur) return {};
    if (cur->isDefault && !cur->isSet) return {};
    const Str label = cur->isDefault ? L"(默认)" : cur->name;
    if (!confirmDialog(owner, L"删除数值“" + label + L"”？",
                       L"删除某些注册表值可能导致系统或应用工作异常，此操作无法撤销。", L"删除", true))
        return {};

    RegHandle key;
    DWORD err = RegOpenKeyExW(selectedNode->root, selectedNode->subPath.empty() ? nullptr : selectedNode->subPath.c_str(),
                              0, KEY_SET_VALUE | KEY_WOW64_64KEY, &key.h);
    if (err != ERROR_SUCCESS) return {err, L"无法删除数值：需要管理员权限。"};
    err = RegDeleteValueW(key, cur->isDefault ? nullptr : cur->name.c_str());
    if (err != ERROR_SUCCESS && err != ERROR_FILE_NOT_FOUND) return {err, L"删除注册表数值失败。"};
    loadValues();
    return {};
}

Result RegistryView::exportCurrentKey(HWND owner) {
    if (!selectedNode) return {};
    using Microsoft::WRL::ComPtr;
    ComPtr<IFileSaveDialog> picker;
    HRESULT hr = CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&picker));
    if (FAILED(hr)) return {DWORD(hr), L"无法打开保存对话框。"};

    const COMDLG_FILTERSPEC filters[] = {{L"注册表文件 (*.reg)", L"*.reg"}, {L"所有文件 (*.*)", L"*.*"}};
    picker->SetFileTypes(_countof(filters), filters);
    picker->SetDefaultExtension(L"reg");
    Str suggested = selectedNode->name;
    for (wchar_t& ch : suggested)
        if (wcschr(L"\\/:*?\"<>|", ch)) ch = L'_';
    picker->SetFileName((suggested + L".reg").c_str());
    picker->SetTitle(L"导出注册表项");

    hr = picker->Show(owner);
    if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return {};
    if (FAILED(hr)) return {DWORD(hr), L"无法选择导出路径。"};

    ComPtr<IShellItem> item;
    PWSTR outPath = nullptr;
    hr = picker->GetResult(&item);
    if (SUCCEEDED(hr)) hr = item->GetDisplayName(SIGDN_FILESYSPATH, &outPath);
    if (FAILED(hr) || !outPath) return {DWORD(hr), L"无法解析导出路径。"};
    Str savePath(outPath);
    CoTaskMemFree(outPath);

    Str content = L"Windows Registry Editor Version 5.00\r\n";
    exportKeyRecursive(selectedNode->root, selectedNode->subPath, content);

    HANDLE file = CreateFileW(savePath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {GetLastError(), L"无法创建导出文件。"};
    const wchar_t bom = 0xFEFF;
    DWORD written = 0;
    WriteFile(file, &bom, sizeof(bom), &written, nullptr);
    WriteFile(file, content.data(), DWORD(content.size() * sizeof(wchar_t)), &written, nullptr);
    CloseHandle(file);
    statusMessage = L"已导出至：" + savePath;
    return {};
}

Result RegistryView::openInSystemRegedit(HWND owner) {
    if (!selectedNode) return {};
    const Str lastKey = L"计算机\\" + selectedNode->fullPath();
    RegHandle key;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Applets\\Regedit", 0,
                        nullptr, 0, KEY_SET_VALUE, nullptr, &key.h, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(key, L"LastKey", 0, REG_SZ, reinterpret_cast<const BYTE*>(lastKey.c_str()),
                       DWORD((lastKey.size() + 1) * sizeof(wchar_t)));
    }
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_FLAG_NO_UI;
    sei.hwnd = owner;
    sei.lpVerb = L"open";
    sei.lpFile = L"regedit.exe";
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei)) {
        const DWORD err = GetLastError();
        if (err != ERROR_CANCELLED) return {err, L"无法打开系统注册表编辑器。"};
    }
    return {};
}

int RegistryView::clampSplitDip(double d, RECT area, UINT dpi) const {
    const int sc = dpi ? int(dpi) : 96;
    const int maxPx = std::max(MulDiv(180, sc, 96), rw(area) * 56 / 100);
    const int maxDip = MulDiv(maxPx, 96, sc);
    return std::clamp(int(std::lround(d)), 165, std::max(165, maxDip));
}

int RegistryView::dividerX(RECT area, UINT dpi) const {
    const int sc = dpi ? int(dpi) : 96;
    const double cur = splitSpring.initialized ? splitSpring.value : splitDip;
    return area.left + MulDiv(clampSplitDip(cur, area, dpi), sc, 96);
}

void RegistryView::computeLayout(RECT area, UINT dpi) {
    auto px = [dpi](int n) { return MulDiv(n, dpi ? int(dpi) : 96, 96); };
    lastArea = area;
    rowH = px(26);
    const int addrH = px(40);
    const int statusH = px(26);
    addrBar = {area.left, area.top, area.right, area.top + addrH};
    statusRect = {area.left, area.bottom - statusH, area.right, area.bottom};

    const int bY0 = addrBar.top + px(6), bY1 = addrBar.bottom - px(6);
    int bx = addrBar.left + px(10);
    upBtn = {bx, bY0, bx + px(28), bY1};
    bx += px(32);
    refreshBtn = {bx, bY0, bx + px(28), bY1};
    bx += px(32);
    bookmarkBtn = {bx, bY0, bx + px(28), bY1};
    goBtn = {addrBar.right - px(38), bY0, addrBar.right - px(10), bY1};

    const int divX = dividerX(area, dpi);
    const int bodyTop = addrBar.bottom;
    const int bodyBot = statusRect.top;
    const int headH = px(30);

    treeRect = {area.left, bodyTop, divX - 1, bodyBot};
    valHeaderRect = {divX, bodyTop, area.right, bodyTop + headH};
    valBodyRect = {divX, bodyTop + headH, area.right, bodyBot};

    const int valW = std::max(px(180), rw(valBodyRect) - px(10));
    valCol0Px = std::clamp(px(int(std::lround(col0Dip))), px(90), std::max(px(90), valW - px(150)));
    valCol1Px = std::clamp(px(int(std::lround(col1Dip))), px(80), std::max(px(80), valW - valCol0Px - px(70)));

    treeScrollMax = std::max(0, int(visibleNodes.size()) * rowH - rh(treeRect));
    valScrollMax = std::max(0, int(filteredIndices.size()) * rowH - rh(valBodyRect));
    treeScroll = std::clamp(treeScroll, 0, treeScrollMax);
    valScroll = std::clamp(valScroll, 0, valScrollMax);
}

RECT RegistryView::pathEditRect(RECT area, UINT dpi) const {
    auto px = [dpi](int n) { return MulDiv(n, dpi ? int(dpi) : 96, 96); };
    const int left = area.left + px(10 + 32 * 3 + 6);
    const int right = area.right - px(44);
    const int top = area.top + px(9);
    const int bottom = area.top + px(31);
    return {left, top, std::max(left, right), bottom};
}

RECT RegistryView::treeBarThumb(UINT dpi) const {
    auto px = [dpi](int n) { return MulDiv(n, dpi ? int(dpi) : 96, 96); };
    const int track = rh(treeRect) - px(8);
    if (treeScrollMax <= 0 || track <= 0) return {};
    const int h = std::max(px(30), MulDiv(track, rh(treeRect), rh(treeRect) + treeScrollMax));
    const int y = treeRect.top + px(4) + MulDiv(treeScroll, track - h, treeScrollMax);
    return {treeRect.right - px(10), y, treeRect.right, y + h};
}

RECT RegistryView::valBarThumb(UINT dpi) const {
    auto px = [dpi](int n) { return MulDiv(n, dpi ? int(dpi) : 96, 96); };
    const int track = rh(valBodyRect) - px(8);
    if (valScrollMax <= 0 || track <= 0) return {};
    const int h = std::max(px(30), MulDiv(track, rh(valBodyRect), rh(valBodyRect) + valScrollMax));
    const int y = valBodyRect.top + px(4) + MulDiv(valScroll, track - h, valScrollMax);
    return {valBodyRect.right - px(10), y, valBodyRect.right, y + h};
}

bool RegistryView::overAnyDivider(POINT pt, RECT area, UINT dpi) const {
    auto px = [dpi](int n) { return MulDiv(n, dpi ? int(dpi) : 96, 96); };
    const int half = px(5);
    const int divX = dividerX(area, dpi);
    if (pt.y >= area.top + px(40) && pt.y < area.bottom - px(26) && std::abs(pt.x - divX) <= half) return true;
    if (pt.y >= valHeaderRect.top && pt.y < valHeaderRect.bottom) {
        const int c0 = valHeaderRect.left + valCol0Px;
        const int c1 = c0 + valCol1Px;
        if (std::abs(pt.x - c0) <= half || std::abs(pt.x - c1) <= half) return true;
    }
    return false;
}

int RegistryView::contextPaneAt(POINT pt, RECT area, UINT dpi) {
    ensureInitialized();
    computeLayout(area, dpi);
    if (PtInRect(&treeRect, pt)) {
        treeFocused = true;
        const int idx = (pt.y - treeRect.top + treeScroll) / std::max(1, rowH);
        if (idx >= 0 && idx < int(visibleNodes.size())) selectNode(visibleNodes[idx], false);
        return 1;
    }
    if (PtInRect(&valBodyRect, pt)) {
        treeFocused = false;
        const int idx = (pt.y - valBodyRect.top + valScroll) / std::max(1, rowH);
        if (idx >= 0 && idx < int(filteredIndices.size())) selectedVal = idx;
        return 2;
    }
    return 0;
}

bool RegistryView::click(HWND owner, POINT pt, RECT area, UINT dpi, bool twice, bool& startedDrag, bool& wantBookmarks,
                         bool& wantJumpPath, bool& wantRefresh) {
    startedDrag = wantBookmarks = wantJumpPath = wantRefresh = false;
    ensureInitialized();
    computeLayout(area, dpi);
    auto px = [dpi](int n) { return MulDiv(n, dpi ? int(dpi) : 96, 96); };

    if (PtInRect(&upBtn, pt)) {
        goParent();
        return true;
    }
    if (PtInRect(&refreshBtn, pt)) {
        wantRefresh = true;
        refreshCurrent();
        return true;
    }
    if (PtInRect(&bookmarkBtn, pt)) {
        wantBookmarks = true;
        return true;
    }
    if (PtInRect(&goBtn, pt)) {
        wantJumpPath = true;
        return true;
    }

    // Main split divider drag
    const int divX = dividerX(area, dpi);
    const int half = px(5);
    if (pt.y >= treeRect.top && pt.y < treeRect.bottom && std::abs(pt.x - divX) <= half) {
        if (twice) {
            splitDip = 290.0;
            splitSpring.setTarget(290.0);
            return true;
        }
        dragMode = DragSplit;
        dragOffset = pt.x - divX;
        splitSpring.snap(splitSpring.value);
        startedDrag = true;
        return true;
    }

    // Value column divider drags
    if (PtInRect(&valHeaderRect, pt)) {
        const int c0 = valHeaderRect.left + valCol0Px;
        const int c1 = c0 + valCol1Px;
        if (std::abs(pt.x - c0) <= half) {
            dragMode = DragCol0;
            dragOffset = pt.x - c0;
            startedDrag = true;
            return true;
        }
        if (std::abs(pt.x - c1) <= half) {
            dragMode = DragCol1;
            dragOffset = pt.x - c1;
            startedDrag = true;
            return true;
        }
        return true;
    }

    // Scrollbars
    const RECT tBar = treeBarThumb(dpi);
    if (rw(tBar) > 0 && PtInRect(&tBar, pt)) {
        dragMode = DragTreeBar;
        dragStart = pt.y;
        dragBase = treeScroll;
        dragRange = std::max(1, rh(treeRect) - px(8) - rh(tBar));
        treeScrollSpring.snap(double(treeScroll));
        treeBarAct = 0.6;
        startedDrag = true;
        return true;
    }
    const RECT vBar = valBarThumb(dpi);
    if (rw(vBar) > 0 && PtInRect(&vBar, pt)) {
        dragMode = DragValBar;
        dragStart = pt.y;
        dragBase = valScroll;
        dragRange = std::max(1, rh(valBodyRect) - px(8) - rh(vBar));
        valScrollSpring.snap(double(valScroll));
        valBarAct = 0.6;
        startedDrag = true;
        return true;
    }

    // Tree item click
    if (PtInRect(&treeRect, pt)) {
        treeFocused = true;
        if (rw(tBar) > 0 && pt.x >= treeRect.right - px(10)) {
            const int pageStep = std::max(rowH, rh(treeRect) - rowH);
            const double cur = treeScrollSpring.initialized ? treeScrollSpring.target : double(treeScroll);
            treeScrollSpring.setTarget(std::clamp(cur + (pt.y < tBar.top ? -pageStep : pageStep), 0.0,
                                                  double(treeScrollMax)));
            treeBarAct = 0.6;
            return true;
        }
        const int idx = (pt.y - treeRect.top + treeScroll) / std::max(1, rowH);
        if (idx >= 0 && idx < int(visibleNodes.size())) {
            RegNode* node = visibleNodes[idx];
            const int chevronLeft = treeRect.left + px(8 + node->depth * 16);
            const bool onChevron = node->hasChildren && pt.x >= chevronLeft - px(4) && pt.x <= chevronLeft + px(18);
            selectNode(node, false);
            if (onChevron || twice) toggleNode(node);
            return true;
        }
        return true;
    }

    // Value list click / double-click to edit
    if (PtInRect(&valBodyRect, pt)) {
        treeFocused = false;
        if (rw(vBar) > 0 && pt.x >= valBodyRect.right - px(10)) {
            const int pageStep = std::max(rowH, rh(valBodyRect) - rowH);
            const double cur = valScrollSpring.initialized ? valScrollSpring.target : double(valScroll);
            valScrollSpring.setTarget(std::clamp(cur + (pt.y < vBar.top ? -pageStep : pageStep), 0.0,
                                                 double(valScrollMax)));
            valBarAct = 0.6;
            return true;
        }
        const int idx = (pt.y - valBodyRect.top + valScroll) / std::max(1, rowH);
        if (idx >= 0 && idx < int(filteredIndices.size())) {
            selectedVal = idx;
            if (twice) {
                auto r = editSelectedValueInteractive(owner);
                if (r.error) showError(owner, r.detail, r.error);
            }
            return true;
        }
        selectedVal = -1;
        return true;
    }
    return false;
}

void RegistryView::dragMove(POINT pt, RECT area, UINT dpi) {
    if (dragMode == DragNone) return;
    const int sc = dpi ? int(dpi) : 96;
    if (dragMode == DragSplit) {
        const int desiredPx = (pt.x - dragOffset) - area.left;
        splitDip = double(clampSplitDip(double(desiredPx) * 96.0 / double(sc), area, dpi));
        splitSpring.snap(splitDip);
        computeLayout(area, dpi);
    } else if (dragMode == DragCol0) {
        const int desiredPx = (pt.x - dragOffset) - valHeaderRect.left;
        const int valW = std::max(MulDiv(180, sc, 96), rw(valBodyRect) - MulDiv(10, sc, 96));
        const int clampedPx = std::clamp(desiredPx, MulDiv(90, sc, 96), std::max(MulDiv(90, sc, 96), valW - MulDiv(150, sc, 96)));
        col0Dip = double(clampedPx) * 96.0 / double(sc);
        computeLayout(area, dpi);
    } else if (dragMode == DragCol1) {
        const int desiredPx = (pt.x - dragOffset) - (valHeaderRect.left + valCol0Px);
        const int valW = std::max(MulDiv(180, sc, 96), rw(valBodyRect) - MulDiv(10, sc, 96));
        const int clampedPx =
            std::clamp(desiredPx, MulDiv(80, sc, 96), std::max(MulDiv(80, sc, 96), valW - valCol0Px - MulDiv(70, sc, 96)));
        col1Dip = double(clampedPx) * 96.0 / double(sc);
        computeLayout(area, dpi);
    } else if (dragMode == DragTreeBar) {
        const int shift = MulDiv(pt.y - dragStart, treeScrollMax, std::max(1, dragRange));
        treeScroll = std::clamp(dragBase + shift, 0, treeScrollMax);
        treeScrollSpring.snap(double(treeScroll));
        treeBarAct = 0.6;
    } else if (dragMode == DragValBar) {
        const int shift = MulDiv(pt.y - dragStart, valScrollMax, std::max(1, dragRange));
        valScroll = std::clamp(dragBase + shift, 0, valScrollMax);
        valScrollSpring.snap(double(valScroll));
        valBarAct = 0.6;
    }
}

void RegistryView::endDrag() {
    dragMode = DragNone;
}

void RegistryView::wheel(POINT pt, double steps, RECT area, UINT dpi) {
    ensureInitialized();
    computeLayout(area, dpi);
    if (PtInRect(&treeRect, pt)) {
        if (!treeScrollSpring.initialized) treeScrollSpring.snap(double(treeScroll));
        treeScrollSpring.setTarget(
            std::clamp(treeScrollSpring.target - steps * double(rowH * 3), 0.0, double(treeScrollMax)));
        treeBarAct = 0.65;
    } else {
        if (!valScrollSpring.initialized) valScrollSpring.snap(double(valScroll));
        valScrollSpring.setTarget(
            std::clamp(valScrollSpring.target - steps * double(rowH * 3), 0.0, double(valScrollMax)));
        valBarAct = 0.65;
    }
}

bool RegistryView::key(HWND owner, int vk) {
    ensureInitialized();
    if (vk == VK_F5) {
        refreshCurrent();
        return true;
    }
    if (treeFocused) {
        const int idx = indexOfNode(selectedNode);
        if (idx < 0) return false;
        if (vk == VK_UP && idx > 0) {
            selectNode(visibleNodes[idx - 1], true);
            return true;
        }
        if (vk == VK_DOWN && idx + 1 < int(visibleNodes.size())) {
            selectNode(visibleNodes[idx + 1], true);
            return true;
        }
        if (vk == VK_RIGHT) {
            if (selectedNode->hasChildren && !selectedNode->expanded)
                toggleNode(selectedNode);
            else if (selectedNode->expanded && !selectedNode->children.empty())
                selectNode(selectedNode->children.front().get(), true);
            return true;
        }
        if (vk == VK_LEFT) {
            if (selectedNode->expanded)
                toggleNode(selectedNode);
            else if (selectedNode->parent)
                selectNode(selectedNode->parent, true);
            return true;
        }
        if (vk == VK_DELETE) {
            auto r = deleteSubKeyInteractive(owner);
            if (r.error) showError(owner, r.detail, r.error);
            return true;
        }
    } else {
        const int count = int(filteredIndices.size());
        if (!count) return false;
        if (vk == VK_UP) {
            selectedVal = std::max(0, selectedVal < 0 ? 0 : selectedVal - 1);
            ensureValVisible(selectedVal);
            return true;
        }
        if (vk == VK_DOWN) {
            selectedVal = std::min(count - 1, selectedVal < 0 ? 0 : selectedVal + 1);
            ensureValVisible(selectedVal);
            return true;
        }
        if (vk == VK_RETURN && selectedVal >= 0) {
            auto r = editSelectedValueInteractive(owner);
            if (r.error) showError(owner, r.detail, r.error);
            return true;
        }
        if (vk == VK_DELETE && selectedVal >= 0) {
            auto r = deleteSelectedValueInteractive(owner);
            if (r.error) showError(owner, r.detail, r.error);
            return true;
        }
    }
    return false;
}

bool RegistryView::step(double dt, POINT mouse, RECT area, UINT dpi) {
    ensureInitialized();
    computeLayout(area, dpi);
    auto px = [dpi](int n) { return MulDiv(n, dpi ? int(dpi) : 96, 96); };
    bool active = false;

    if (splitSpring.step(dt)) active = true;

    if (dragMode != DragTreeBar) {
        treeScrollSpring.target = std::clamp(treeScrollSpring.target, 0.0, double(treeScrollMax));
        if (treeScrollSpring.step(dt)) {
            treeScroll = std::clamp(int(std::lround(treeScrollSpring.value)), 0, treeScrollMax);
            active = true;
        } else {
            treeScroll = std::clamp(int(std::lround(treeScrollSpring.target)), 0, treeScrollMax);
        }
    }
    if (dragMode != DragValBar) {
        valScrollSpring.target = std::clamp(valScrollSpring.target, 0.0, double(valScrollMax));
        if (valScrollSpring.step(dt)) {
            valScroll = std::clamp(int(std::lround(valScrollSpring.value)), 0, valScrollMax);
            active = true;
        } else {
            valScroll = std::clamp(int(std::lround(valScrollSpring.target)), 0, valScrollMax);
        }
    }

    if (treeBarAct > 0.0) {
        treeBarAct = std::max(0.0, treeBarAct - dt);
        if (treeBarAct > 0.0) active = true;
    }
    if (valBarAct > 0.0) {
        valBarAct = std::max(0.0, valBarAct - dt);
        if (valBarAct > 0.0) active = true;
    }
    const bool tBarHot = (dragMode == DragTreeBar) || treeBarAct > 0.0 ||
                         (treeScrollMax > 0 && PtInRect(&treeRect, mouse) && mouse.x >= treeRect.right - px(12));
    const bool vBarHot = (dragMode == DragValBar) || valBarAct > 0.0 ||
                         (valScrollMax > 0 && PtInRect(&valBodyRect, mouse) && mouse.x >= valBodyRect.right - px(12));
    if (approach(treeBarExpand, tBarHot ? 1.f : 0.f, tBarHot ? 18.f : 10.f, dt)) active = true;
    if (approach(valBarExpand, vBarHot ? 1.f : 0.f, vBarHot ? 18.f : 10.f, dt)) active = true;

    const int divX = dividerX(area, dpi);
    const int half = px(5);
    const bool splitHot = (dragMode == DragSplit) ||
                          (mouse.y >= treeRect.top && mouse.y < treeRect.bottom && std::abs(mouse.x - divX) <= half);
    const bool c0Hot = (dragMode == DragCol0) ||
                       (PtInRect(&valHeaderRect, mouse) && std::abs(mouse.x - (valHeaderRect.left + valCol0Px)) <= half);
    const bool c1Hot = (dragMode == DragCol1) ||
                       (PtInRect(&valHeaderRect, mouse) &&
                        std::abs(mouse.x - (valHeaderRect.left + valCol0Px + valCol1Px)) <= half);
    if (approach(splitHoverT, splitHot ? 1.f : 0.f, 18.f, dt)) active = true;
    if (approach(col0HoverT, c0Hot ? 1.f : 0.f, 18.f, dt)) active = true;
    if (approach(col1HoverT, c1Hot ? 1.f : 0.f, 18.f, dt)) active = true;

    const RECT btns[4] = {upBtn, refreshBtn, bookmarkBtn, goBtn};
    for (int i = 0; i < 4; ++i) {
        const bool hot = (dragMode == DragNone) && PtInRect(&btns[i], mouse);
        if (approach(btnHover[i], hot ? 1.f : 0.f, hot ? 22.f : 13.f, dt)) active = true;
    }

    // Selection pill springs (content-space coordinates)
    const int selIdx = indexOfNode(selectedNode);
    if (selIdx >= 0) {
        const double ty = double(selIdx * rowH + px(4));
        if (!treePillY.initialized || std::abs(treePillY.value - ty) > double(rowH * 10))
            treePillY.snap(ty);
        else
            treePillY.setTarget(ty);
        if (treePillY.step(dt)) active = true;
    }
    if (selectedVal >= 0) {
        const double vy = double(selectedVal * rowH + px(4));
        if (!valPillY.initialized || std::abs(valPillY.value - vy) > double(rowH * 10))
            valPillY.snap(vy);
        else
            valPillY.setTarget(vy);
        if (valPillY.step(dt)) active = true;
    }

    // Smooth hover fade trails
    auto updateHoverMap = [&](std::unordered_map<int, float>& map, int hotRow) {
        if (hotRow >= 0) map.try_emplace(hotRow, 0.f);
        for (auto it = map.begin(); it != map.end();) {
            const float target = (it->first == hotRow) ? 1.f : 0.f;
            if (approach(it->second, target, target > 0.5f ? 24.f : 13.f, dt, 0.008f)) active = true;
            if (target == 0.f && it->second <= 0.008f)
                it = map.erase(it);
            else
                ++it;
        }
    };
    const int hotTree = (dragMode == DragNone && PtInRect(&treeRect, mouse) && mouse.x < treeRect.right - px(10))
                            ? (mouse.y - treeRect.top + treeScroll) / std::max(1, rowH)
                            : -1;
    const int hotVal = (dragMode == DragNone && PtInRect(&valBodyRect, mouse) && mouse.x < valBodyRect.right - px(10))
                           ? (mouse.y - valBodyRect.top + valScroll) / std::max(1, rowH)
                           : -1;
    updateHoverMap(treeHover, hotTree >= 0 && hotTree < int(visibleNodes.size()) ? hotTree : -1);
    updateHoverMap(valHover, hotVal >= 0 && hotVal < int(filteredIndices.size()) ? hotVal : -1);

    return active;
}

void RegistryView::draw(HDC dc, RECT area, UINT dpi, const ColorsPalette& pal, HFONT regular, HFONT bold, HFONT caption,
                        HFONT symbol, HFONT tinySymbol, POINT mouse, bool animate) {
    ensureInitialized();
    computeLayout(area, dpi);
    auto px = [dpi](int n) { return MulDiv(n, dpi ? int(dpi) : 96, 96); };
    Surface surf(dc);

    // 1. Address bar container
    surf.fillRectAlpha(addrBar, mixColor(pal.panel, pal.bg, 0.35), 1.f);
    surf.fillRectAlpha({addrBar.left, addrBar.bottom - 1, addrBar.right, addrBar.bottom}, pal.line, 1.f);

    const RECT btns[4] = {upBtn, refreshBtn, bookmarkBtn, goBtn};
    const wchar_t glyphs[4] = {0xe74a, 0xe72c, 0xe728, 0xe72a};
    for (int i = 0; i < 4; ++i) {
        const float ht = animate ? btnHover[i] : (PtInRect(&btns[i], mouse) ? 1.f : 0.f);
        if (ht > 0.01f)
            surf.fillRoundRect(float(btns[i].left), float(btns[i].top), float(rw(btns[i])), float(rh(btns[i])),
                               float(px(5)), pal.hover, ht);
        drawTextGdi(dc, btns[i], Str(1, glyphs[i]), symbol, i == 2 ? pal.accent : pal.fg, DT_CENTER);
    }

    // Rounded path input frame (actual text is rendered by child HWND edit box in Window::layout)
    RECT editBox = pathEditRect(area, dpi);
    InflateRect(&editBox, px(6), px(3));
    surf.fillRoundRect(float(editBox.left), float(editBox.top), float(rw(editBox)), float(rh(editBox)), float(px(5)),
                       pal.edit, 1.f);
    surf.strokeRoundRect(float(editBox.left), float(editBox.top), float(rw(editBox)), float(rh(editBox)), float(px(5)),
                         1.f, pal.line, 1.f);

    // 2. Left Tree Pane
    {
        const int save = SaveDC(dc);
        IntersectClipRect(dc, treeRect.left, treeRect.top, treeRect.right, treeRect.bottom);
        surf.refreshClip();
        const int first = std::max(0, treeScroll / std::max(1, rowH));
        const int last = std::min(int(visibleNodes.size()), (rh(treeRect) + treeScroll + rowH - 1) / std::max(1, rowH));
        for (int i = first; i < last; ++i) {
            const RegNode* node = visibleNodes[i];
            const int y = treeRect.top + i * rowH - treeScroll;
            RECT r{treeRect.left + px(4), y + px(1), treeRect.right - px(10), y + rowH - px(1)};
            const bool sel = (node == selectedNode);
            float ha = 0.f;
            if (animate) {
                if (auto it = treeHover.find(i); it != treeHover.end()) ha = it->second;
            } else if (PtInRect(&r, mouse)) {
                ha = 1.f;
            }
            if (sel) {
                surf.fillRoundRect(float(r.left), float(r.top), float(rw(r)), float(rh(r)), float(px(4)), pal.selected,
                                   1.f);
            } else if (ha > 0.01f) {
                surf.fillRoundRect(float(r.left), float(r.top), float(rw(r)), float(rh(r)), float(px(4)), pal.hover,
                                   ha);
            }
            const int indentX = treeRect.left + px(8 + node->depth * 16);
            if (node->hasChildren) {
                drawTextGdi(dc, {indentX, y, indentX + px(16), y + rowH}, Str(1, node->expanded ? 0xe70d : 0xe76c),
                            tinySymbol, pal.muted, DT_CENTER);
            }
            const int iconX = indentX + px(17);
            const wchar_t folderGlyph = node->depth == 0 ? 0xe7f4 : (node->expanded ? 0xe838 : 0xe8b7);
            const COLORREF folderCol = node->depth == 0 ? pal.accent
                                                        : (pal.dark ? RGB(236, 198, 92) : RGB(204, 152, 24));
            drawTextGdi(dc, {iconX, y, iconX + px(18), y + rowH}, Str(1, folderGlyph), symbol, folderCol, DT_CENTER);
            drawTextGdi(dc, {iconX + px(22), y, r.right - px(4), y + rowH}, node->name, sel ? bold : regular, pal.fg);
        }

        // Elastic accent pill indicator for selected tree node
        const int selIdx = indexOfNode(selectedNode);
        if (selIdx >= 0) {
            const float cy = (animate && treePillY.initialized) ? float(treePillY.value) : float(selIdx * rowH + px(4));
            const float drawY = float(treeRect.top) + cy - float(treeScroll);
            const float pillH = float(std::max(px(10), rowH - px(8)));
            const float pillW = float(std::max(3, px(3)));
            if (drawY + pillH > treeRect.top && drawY < treeRect.bottom) {
                surf.refreshClip();
                surf.fillRoundRect(float(treeRect.left + px(4)), drawY, pillW, pillH, pillW * 0.5f, pal.accent, 1.f);
            }
        }

        // Tree scrollbar
        const RECT tb = treeBarThumb(dpi);
        if (rw(tb) > 0) {
            const float exp = animate ? treeBarExpand : 0.f;
            const float barW = float(px(3)) + float(px(3)) * exp;
            const float barX = float(treeRect.right - px(2)) - barW;
            surf.refreshClip();
            surf.fillRoundRect(barX, float(tb.top), barW, float(rh(tb)), barW * 0.5f, pal.scroll, 0.48f + 0.42f * exp);
        }
        RestoreDC(dc, save);
    }

    // 3. Right Value List Header & Rows
    {
        const int c0 = valHeaderRect.left + valCol0Px;
        const int c1 = c0 + valCol1Px;
        surf.refreshClip();
        surf.fillRectAlpha(valHeaderRect, mixColor(pal.panel, pal.bg, 0.25), 1.f);
        surf.fillRectAlpha({valHeaderRect.left, valHeaderRect.bottom - 1, valHeaderRect.right, valHeaderRect.bottom},
                           pal.line, 1.f);
        surf.fillRectAlpha({c0 - 1, valHeaderRect.top, c0, statusRect.top}, pal.line, 1.f);
        surf.fillRectAlpha({c1 - 1, valHeaderRect.top, c1, statusRect.top}, pal.line, 1.f);

        drawTextGdi(dc, {valHeaderRect.left + px(14), valHeaderRect.top, c0 - px(6), valHeaderRect.bottom}, L"名称",
                    bold, pal.muted);
        drawTextGdi(dc, {c0 + px(8), valHeaderRect.top, c1 - px(6), valHeaderRect.bottom}, L"类型", bold, pal.muted);
        drawTextGdi(dc, {c1 + px(8), valHeaderRect.top, valHeaderRect.right - px(8), valHeaderRect.bottom}, L"数据",
                    bold, pal.muted);

        // Column divider hover/drag guides
        if (col0HoverT > 0.01f || dragMode == DragCol0) {
            const float w = float(std::max(2, px(2)));
            surf.fillRoundRect(float(c0) - w * 0.5f - 0.5f, float(valHeaderRect.top + px(3)), w,
                               float(dragMode == DragCol0 ? (statusRect.top - valHeaderRect.top - px(6))
                                                          : (rh(valHeaderRect) - px(6))),
                               w * 0.5f, pal.accent, dragMode == DragCol0 ? 0.95f : col0HoverT * 0.8f);
        }
        if (col1HoverT > 0.01f || dragMode == DragCol1) {
            const float w = float(std::max(2, px(2)));
            surf.fillRoundRect(float(c1) - w * 0.5f - 0.5f, float(valHeaderRect.top + px(3)), w,
                               float(dragMode == DragCol1 ? (statusRect.top - valHeaderRect.top - px(6))
                                                          : (rh(valHeaderRect) - px(6))),
                               w * 0.5f, pal.accent, dragMode == DragCol1 ? 0.95f : col1HoverT * 0.8f);
        }

        const int save = SaveDC(dc);
        IntersectClipRect(dc, valBodyRect.left, valBodyRect.top, valBodyRect.right, valBodyRect.bottom);
        surf.refreshClip();

        if (accessDenied) {
            drawTextGdi(dc, valBodyRect, statusMessage, regular, pal.muted, DT_CENTER);
        } else if (filteredIndices.empty()) {
            drawTextGdi(dc, valBodyRect, filter.empty() ? L"此注册表项下没有数值" : L"找不到匹配的数值", regular,
                        pal.muted, DT_CENTER);
        } else {
            const int first = std::max(0, valScroll / std::max(1, rowH));
            const int last =
                std::min(int(filteredIndices.size()), (rh(valBodyRect) + valScroll + rowH - 1) / std::max(1, rowH));
            for (int i = first; i < last; ++i) {
                const auto& item = values[filteredIndices[i]];
                const int y = valBodyRect.top + i * rowH - valScroll;
                RECT rowR{valBodyRect.left, y, valBodyRect.right - px(10), y + rowH};
                const bool sel = (i == selectedVal);
                float ha = 0.f;
                if (animate) {
                    if (auto it = valHover.find(i); it != valHover.end()) ha = it->second;
                } else if (PtInRect(&rowR, mouse)) {
                    ha = 1.f;
                }
                if (sel)
                    surf.fillRectAlpha(rowR, pal.selected, 1.f);
                else if (ha > 0.01f)
                    surf.fillRectAlpha(rowR, pal.hover, ha);

                const bool isString = (item.type == REG_SZ || item.type == REG_EXPAND_SZ || item.type == REG_MULTI_SZ);
                const wchar_t valGlyph = isString ? 0xe8d2 : 0xe943;
                const COLORREF iconCol = isString ? pal.accent : (pal.dark ? RGB(178, 152, 255) : RGB(118, 72, 198));
                drawTextGdi(dc, {valBodyRect.left + px(8), y, valBodyRect.left + px(26), y + rowH}, Str(1, valGlyph),
                            tinySymbol, iconCol, DT_CENTER);

                const Str nameText = item.isDefault ? L"(默认)" : item.name;
                drawTextGdi(dc, {valBodyRect.left + px(28), y, c0 - px(6), y + rowH}, nameText, regular,
                            item.isDefault ? pal.muted : pal.fg);
                drawTextGdi(dc, {c0 + px(8), y, c1 - px(6), y + rowH}, item.typeLabel, caption, pal.muted);
                drawTextGdi(dc, {c1 + px(8), y, rowR.right - px(6), y + rowH}, item.displayData, regular,
                            item.isSet ? pal.fg : pal.dim);
            }

            if (selectedVal >= 0) {
                const float cy =
                    (animate && valPillY.initialized) ? float(valPillY.value) : float(selectedVal * rowH + px(4));
                const float drawY = float(valBodyRect.top) + cy - float(valScroll);
                const float pillH = float(std::max(px(10), rowH - px(8)));
                const float pillW = float(std::max(3, px(3)));
                if (drawY + pillH > valBodyRect.top && drawY < valBodyRect.bottom) {
                    surf.refreshClip();
                    surf.fillRoundRect(float(valBodyRect.left + px(2)), drawY, pillW, pillH, pillW * 0.5f, pal.accent,
                                       1.f);
                }
            }
        }

        const RECT vb = valBarThumb(dpi);
        if (rw(vb) > 0) {
            const float exp = animate ? valBarExpand : 0.f;
            const float barW = float(px(3)) + float(px(3)) * exp;
            const float barX = float(valBodyRect.right - px(2)) - barW;
            surf.refreshClip();
            surf.fillRoundRect(barX, float(vb.top), barW, float(rh(vb)), barW * 0.5f, pal.scroll, 0.48f + 0.42f * exp);
        }
        RestoreDC(dc, save);
    }

    // 4. Split divider line + interactive highlight
    const int divX = dividerX(area, dpi);
    surf.refreshClip();
    surf.fillRectAlpha({divX - 1, treeRect.top, divX, statusRect.top}, pal.line, 1.f);
    if (animate && (dragMode == DragSplit || splitHoverT > 0.01f)) {
        const float w = float(std::max(2, px(2)));
        const float lx = float(divX) - w * 0.5f - 0.5f;
        if (dragMode == DragSplit) {
            surf.fillRectAlpha({divX - px(3), treeRect.top, divX + px(2), statusRect.top}, pal.accent, 0.11f);
            surf.fillRoundRect(lx, float(treeRect.top + px(4)), w, float(rh(treeRect) - px(8)), w * 0.5f, pal.accent,
                               0.95f);
        } else {
            const float gripH = float(px(44));
            const float midY = float(treeRect.top + treeRect.bottom) * 0.5f;
            surf.fillRoundRect(lx, midY - gripH * 0.5f, w, gripH, w * 0.5f, pal.accent, splitHoverT * 0.85f);
        }
    }

    // 5. Bottom status bar
    surf.fillRectAlpha(statusRect, mixColor(pal.panel, pal.bg, 0.4), 1.f);
    surf.fillRectAlpha({statusRect.left, statusRect.top, statusRect.right, statusRect.top + 1}, pal.line, 1.f);
    Str info = !statusMessage.empty()
                   ? statusMessage
                   : (currentFullPath() + L"   ·   " + std::to_wstring(filteredIndices.size()) + L" 个数值");
    drawTextGdi(dc, {statusRect.left + px(12), statusRect.top, statusRect.right - px(12), statusRect.bottom}, info,
                caption, accessDenied ? (pal.dark ? RGB(255, 157, 145) : RGB(187, 41, 29)) : pal.muted);
}

} // namespace tmgr
