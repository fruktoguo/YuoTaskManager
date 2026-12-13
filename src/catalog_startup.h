#pragma once
// Private implementation included only by catalog.cpp.
namespace tmgr {
namespace {
struct Apartment {
    HRESULT result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    ~Apartment() { if (SUCCEEDED(result)) CoUninitialize(); }
};

Str expand(const Str& text) {
    if (text.find(L'%') == Str::npos) return text;
    const DWORD length = ExpandEnvironmentStringsW(text.c_str(), nullptr, 0);
    if (!length || length > 32768) return text;
    Str result(length, L'\0');
    if (ExpandEnvironmentStringsW(text.c_str(), result.data(), length) != length) return text;
    result.pop_back();
    return result;
}

Str systemDirectory() {
    wchar_t path[MAX_PATH];
    const UINT length = GetSystemDirectoryW(path, MAX_PATH);
    return length && length < MAX_PATH ? Str(path, length) : Str{};
}

// Do not follow UNC paths, mapped drives, directory junctions or cloud
// placeholders while looking up icons and versions for untrusted commands.
bool localPath(const Str& path, bool directory = false) {
    if (path.size() < 4 || path.size() >= 32768 || path[1] != L':' || path[2] != L'\\' ||
        !iswascii(path[0]) || !iswalpha(path[0]) || path.find_first_of(L":/*?\"<>|", 2) != Str::npos)
        return false;
    const UINT drive = GetDriveTypeW(path.substr(0, 3).c_str());
    if (drive != DRIVE_FIXED && drive != DRIVE_REMOVABLE && drive != DRIVE_RAMDISK && drive != DRIVE_CDROM)
        return false;
    constexpr DWORD skip = FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE |
        FILE_ATTRIBUTE_RECALL_ON_OPEN | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS;
    for (size_t start = 3;;) {
        const size_t end = path.find(L'\\', start);
        const View component = View(path).substr(start, end - start);
        if (component.empty() || component.back() == L'.' || component.back() == L' ') return false;
        const DWORD attr = GetFileAttributesW(path.substr(0, end).c_str());
        if (attr == INVALID_FILE_ATTRIBUTES || (attr & skip)) return false;
        if (end == Str::npos) return bool(attr & FILE_ATTRIBUTE_DIRECTORY) == directory;
        if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) return false;
        start = end + 1;
    }
}

Str programPath(const Str& command) {
    const Str text = expand(command);
    const size_t start = text.find_first_not_of(L" \t");
    if (start == Str::npos) return {};
    Str path;
    if (text[start] == L'"') {
        const size_t end = text.find(L'"', start + 1);
        if (end == Str::npos) return {};
        path = text.substr(start + 1, end - start - 1);
    } else {
        // Some Run values contain an unquoted absolute path with spaces.
        const size_t space = text.find_first_of(L" \t", start);
        size_t end = space;
        if (text.size() > start + 2 && text[start + 1] == L':') {
            for (size_t i = start; i + 4 <= text.size(); ++i) {
                if (text[i] == L'"') break;
                if (text[i] == L'.' && !_wcsnicmp(text.c_str() + i, L".exe", 4) &&
                    (i + 4 == text.size() || iswspace(text[i + 4]))) {
                    end = i + 4;
                    break;
                }
            }
        }
        path = text.substr(start, end - start);
    }
    std::replace(path.begin(), path.end(), L'/', L'\\');
    if (!path.empty() && path.find_first_of(L"\\:") == Str::npos) {
        Str systemFile = systemDirectory() + L"\\" + path;
        if (!*PathFindExtensionW(systemFile.c_str())) systemFile += L".exe";
        if (localPath(systemFile)) return systemFile;
    }
    return path;
}

void versionInfo(Startup& item, bool useDescription) {
    const DWORD size = GetFileVersionInfoSizeW(item.path.c_str(), nullptr);
    if (!size || size > 16 * 1024 * 1024) return;
    std::vector<BYTE> bytes(size);
    if (!GetFileVersionInfoW(item.path.c_str(), 0, size, bytes.data())) return;
    struct Translation { WORD language, codepage; };
    void* table = nullptr;
    UINT count = 0;
    if (!VerQueryValueW(bytes.data(), L"\\VarFileInfo\\Translation", &table, &count)) return;
    auto languages = static_cast<const Translation*>(table);
    auto stringField = [&](PCWSTR field) -> Str {
        for (UINT i = 0; i < count / sizeof(Translation); ++i) {
            wchar_t key[96];
            swprintf_s(key, L"\\StringFileInfo\\%04x%04x\\%s", languages[i].language, languages[i].codepage, field);
            void* value = nullptr;
            UINT length = 0;
            if (VerQueryValueW(bytes.data(), key, &value, &length) && length && value) {
                auto text = static_cast<PCWSTR>(value);
                if (*text) return Str(text, wcsnlen_s(text, length));
            }
        }
        return {};
    };
    if (item.publisher.empty()) item.publisher = stringField(L"CompanyName");
    if (useDescription) {
        Str description = stringField(L"FileDescription");
        if (!description.empty()) item.name = std::move(description);
    }
}

void describe(Startup& item, bool useDescription) {
    HICON icon = nullptr;
    if (localPath(item.path)) {
        versionInfo(item, useDescription);
        ExtractIconExW(item.path.c_str(), 0, nullptr, &icon, 1);
    }
    if (!icon) {
        SHFILEINFOW info{};
        if (SHGetFileInfoW(L"app.exe", FILE_ATTRIBUTE_NORMAL, &info, sizeof info,
                           SHGFI_USEFILEATTRIBUTES | SHGFI_ICON | SHGFI_SMALLICON)) icon = info.hIcon;
    }
    if (icon) item.icon = ownIcon(icon);
    item.impact = item.enabled ? L"未衡量" : L"无";
}

struct Source {
    PCWSTR id;
    HKEY root;
    REGSAM view;
    const KNOWNFOLDERID* folder;
    PCWSTR approved;
};
// HKCU\Software is shared between WOW64 views. Both HKLM approval keys
// reside in the native view, including Run32 for redirected 32-bit Run.
const Source sources[] = {
    {L"CU.Run", HKEY_CURRENT_USER, KEY_WOW64_64KEY, nullptr, L"Run"},
    {L"LM.Run", HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY, nullptr, L"Run"},
    {L"LM.Run32", HKEY_LOCAL_MACHINE, KEY_WOW64_32KEY, nullptr, L"Run32"},
    {L"CU.Folder", HKEY_CURRENT_USER, 0, &FOLDERID_Startup, L"StartupFolder"},
    {L"LM.Folder", HKEY_LOCAL_MACHINE, 0, &FOLDERID_CommonStartup, L"StartupFolder"},
};
constexpr PCWSTR runKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr PCWSTR approvalBase = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\";

DWORD openKey(Key& key, HKEY parent, PCWSTR path, REGSAM access) {
    HKEY raw = nullptr;
    DWORD error = RegOpenKeyExW(parent, path, 0, access, &raw);
    if (!error) key.reset(raw);
    return error;
}

// Only open the existing, fixed subkeys. Reject registry links at every
// level of the write path, including ancestors under a user-writable hive.
DWORD openApproval(Key& key, const Source& source, REGSAM access) {
    const Str path = Str(approvalBase) + source.approved;
    HKEY parent = source.root;
    for (size_t start = 0;;) {
        const size_t end = path.find(L'\\', start);
        const Str part = path.substr(start, end - start);
        HKEY raw = nullptr;
        const REGSAM rights = (end == Str::npos ? access : KEY_QUERY_VALUE) | KEY_WOW64_64KEY;
        DWORD error = RegOpenKeyExW(parent, part.c_str(), REG_OPTION_OPEN_LINK, rights, &raw);
        if (error) return error;
        key.reset(raw);
        DWORD type = 0;
        error = RegQueryValueExW(raw, L"SymbolicLinkValue", nullptr, &type, nullptr, nullptr);
        if (error != ERROR_FILE_NOT_FOUND && (error || type == REG_LINK)) return ERROR_ACCESS_DENIED;
        if (end == Str::npos) return ERROR_SUCCESS;
        parent = raw;
        start = end + 1;
    }
}

// Probe the ACL using a read-only key and the caller's token. The actual
// KEY_SET_VALUE request is made only on explicit changeStartup calls.
bool mayApprove(HKEY key) {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (GetSecurityInfo(key, SE_REGISTRY_KEY, OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION |
                        DACL_SECURITY_INFORMATION, nullptr, nullptr, nullptr, nullptr, &descriptor)) return false;
    Owner<PSECURITY_DESCRIPTOR, LocalFree> sd(descriptor);
    HANDLE raw = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &raw)) return false;
    Handle processToken(raw);
    if (!DuplicateToken(processToken.get(), SecurityIdentification, &raw)) return false;
    Handle token(raw);
    GENERIC_MAPPING mapping{KEY_READ, KEY_WRITE, KEY_EXECUTE, KEY_ALL_ACCESS};
    PRIVILEGE_SET privileges{};
    DWORD bytes = sizeof privileges, granted = 0;
    BOOL allowed = FALSE;
    return AccessCheck(descriptor, token.get(), KEY_QUERY_VALUE | KEY_SET_VALUE, &mapping,
                       &privileges, &bytes, &granted, &allowed) && allowed;
}

// Explorer's StartupApproved layout is private. Only accept the known
// 12-byte forms. Flags 2/3 and 6/7 differ only in the disable bit per pair.
struct Approval {
    DWORD flags = 0; // no approval value means enabled by default
    FILETIME disabled{};
};
static_assert(sizeof(Approval) == 12);

DWORD readApproval(HKEY key, const Str& name, Approval& value) {
    value = {};
    if (!key) return ERROR_SUCCESS; // no approval subkey (read only)
    DWORD type = 0, bytes = sizeof value;
    DWORD error = RegQueryValueExW(key, name.c_str(), nullptr, &type, reinterpret_cast<BYTE*>(&value), &bytes);
    if (error == ERROR_FILE_NOT_FOUND) return ERROR_SUCCESS;
    if (error) return error;
    if (type != REG_BINARY || bytes != sizeof value ||
        (value.flags != 2 && value.flags != 3 && value.flags != 6 && value.flags != 7))
        return ERROR_INVALID_DATA;
    return ERROR_SUCCESS;
}

Str fileTimeKey(FILETIME time) {
    return std::to_wstring((U64(time.dwHighDateTime) << 32) | time.dwLowDateTime);
}

// Identify a replacement even when a shortcut or executable retains its name.
Str fileStamp(const Str& file, Handle& keep, bool changing) {
    if (!localPath(file)) return {};
    const DWORD share = changing ? FILE_SHARE_READ : FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    HANDLE raw = CreateFileW(file.c_str(), FILE_READ_ATTRIBUTES, share, nullptr, OPEN_EXISTING,
                             FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (raw == INVALID_HANDLE_VALUE) return {};
    keep.reset(raw);
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(raw, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return {};
    return std::to_wstring(info.dwVolumeSerialNumber) + L"." +
        std::to_wstring((U64(info.nFileIndexHigh) << 32) | info.nFileIndexLow) + L"." +
        std::to_wstring((U64(info.nFileSizeHigh) << 32) | info.nFileSizeLow) + L"." + fileTimeKey(info.ftLastWriteTime);
}

struct Entry {
    Startup item;
    Handle sourceFile, programFile;
    Str revision;
    Approval approval;
    bool targetKnown = false;
};

DWORD runEntry(Entry& entry, HKEY run, const Str& name) {
    DWORD type = 0, size = 0;
    DWORD error = RegQueryValueExW(run, name.c_str(), nullptr, &type, nullptr, &size);
    if (error) return error;
    if ((type != REG_SZ && type != REG_EXPAND_SZ) || !size || size > 65536 || size % sizeof(wchar_t))
        return ERROR_INVALID_DATA;
    Str text(size / sizeof(wchar_t), L'\0');
    const DWORD expected = type, original = size;
    error = RegQueryValueExW(run, name.c_str(), nullptr, &type, reinterpret_cast<BYTE*>(text.data()), &size);
    if (error) return error;
    if (size != original || type != expected) return ERROR_RETRY;
    if (text.back() == L'\0') text.pop_back();
    if (text.empty() || text.find(L'\0') != Str::npos) return ERROR_INVALID_DATA;
    entry.revision = std::to_wstring(type) + L"." + std::to_wstring(size);
    entry.item.command = std::move(text);
    entry.item.path = programPath(entry.item.command);
    entry.item.name = name;
    return ERROR_SUCCESS;
}

DWORD startupDirectory(const Source& source, Str& folder) {
    PWSTR raw = nullptr;
    HRESULT result = SHGetKnownFolderPath(*source.folder, KF_FLAG_DONT_VERIFY, nullptr, &raw);
    Owner<PWSTR, CoTaskMemFree> allocation(raw);
    if (FAILED(result)) return HRESULT_CODE(result);
    folder = raw;
    if (!localPath(folder, true)) return ERROR_PATH_NOT_FOUND;
    return ERROR_SUCCESS;
}

bool folderItem(PCWSTR name, DWORD attributes) {
    return !(attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) &&
        _wcsicmp(name, L"desktop.ini") && _wcsicmp(name, L"thumbs.db");
}

DWORD folderEntry(Entry& entry, const Str& directory, const Str& name, bool changing) {
    if (name.empty() || name == L"." || name == L".." || name.find_first_of(L"\\/:*?\"<>|") != Str::npos)
        return ERROR_INVALID_NAME;
    const Str file = directory + L"\\" + name;
    if (!folderItem(name.c_str(), GetFileAttributesW(file.c_str()))) return ERROR_FILE_NOT_FOUND;
    entry.revision = fileStamp(file, entry.sourceFile, changing);
    if (entry.revision.empty()) return ERROR_ACCESS_DENIED;
    Startup& item = entry.item;
    item.name = name;
    item.path = file;
    item.command = L"\"" + file + L"\"";
    if (_wcsicmp(PathFindExtensionW(name.c_str()), L".lnk")) return ERROR_SUCCESS;
    if (name.size() > 4) item.name.resize(name.size() - 4);
    ComPtr<IShellLinkW> link;
    ComPtr<IPersistFile> persist;
    // Never call Resolve: it can search remote shares, show UI or update a link.
    wchar_t target[MAX_PATH]{}, args[32768]{};
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))) &&
        SUCCEEDED(link.As(&persist)) && SUCCEEDED(persist->Load(file.c_str(), STGM_READ | STGM_SHARE_DENY_NONE)) &&
        link->GetPath(target, MAX_PATH, nullptr, SLGP_RAWPATH) == S_OK && *target) {
        item.path = expand(target);
        item.command = L"\"" + item.path + L"\"";
        if (SUCCEEDED(link->GetArguments(args, ARRAYSIZE(args))) && *args) item.command += Str(L" ") + args;
    }
    return ERROR_SUCCESS;
}

DWORD finishEntry(Entry& entry, const Source& source, const Str& name, HKEY approved, bool changing) {
    auto& item = entry.item;
    if (!entry.sourceFile || !_wcsicmp(PathFindExtensionW(name.c_str()), L".lnk")) {
        const Str stamp = fileStamp(item.path, entry.programFile, changing);
        entry.targetKnown = !stamp.empty() && (!entry.sourceFile ||
            _wcsicmp(PathFindExtensionW(item.path.c_str()), L".lnk"));
        entry.revision += L":" + stamp;
    } else entry.targetKnown = true;
    if (DWORD error = readApproval(approved, name, entry.approval)) return error;
    item.enabled = !(entry.approval.flags & 1);
    item.key = Str(source.id) + L":" + entry.revision + L":" + std::to_wstring(entry.approval.flags) +
        L":" + fileTimeKey(entry.approval.disabled) + L"|" + name;
    return ERROR_SUCCESS;
}

void desktopStartup(Catalog& out, const Source& source) {
    Key approved, run;
    DWORD error = openApproval(approved, source, KEY_QUERY_VALUE | READ_CONTROL);
    if (error == ERROR_ACCESS_DENIED) error = openApproval(approved, source, KEY_QUERY_VALUE);
    if (error) {
        approved.reset();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) {
            report(out.startupError, L"部分启动状态不可读", error);
            return;
        }
    }
    const bool writable = approved && mayApprove(approved.get());
    Str directory;
    auto add = [&](const Str& name) {
        Entry entry;
        DWORD status = source.folder ? folderEntry(entry, directory, name, false) : runEntry(entry, run.get(), name);
        if (!status) status = finishEntry(entry, source, name, approved.get(), false);
        if (status) {
            report(out.startupError, L"部分启动项或状态无法识别", status);
            return;
        }
        // A broken or nonlocal target can be disabled but cannot be re-enabled
        // without an identity that can be checked against the original snapshot.
        entry.item.canChange = writable && (entry.item.enabled || entry.targetKnown);
        describe(entry.item, !source.folder);
        out.startup.push_back(std::move(entry.item));
    };
    if (source.folder) {
        error = startupDirectory(source, directory);
        if (!error) {
            WIN32_FIND_DATAW data{};
            HANDLE raw = FindFirstFileW((directory + L"\\*").c_str(), &data);
            if (raw == INVALID_HANDLE_VALUE) error = GetLastError();
            else {
                FindHandle search(raw);
                do {
                    if (folderItem(data.cFileName, data.dwFileAttributes)) add(data.cFileName);
                } while (FindNextFileW(raw, &data));
                error = GetLastError();
                if (error == ERROR_NO_MORE_FILES) return;
            }
        }
    } else {
        error = openKey(run, source.root, runKey, KEY_QUERY_VALUE | source.view);
        if (!error) {
            wchar_t name[16384];
            for (DWORD i = 0;; ++i) {
                DWORD length = ARRAYSIZE(name), type = 0;
                error = RegEnumValueW(run.get(), i, name, &length, nullptr, &type, nullptr, nullptr);
                if (error == ERROR_NO_MORE_ITEMS) return;
                if (error) break;
                if (length && (type == REG_SZ || type == REG_EXPAND_SZ)) add(Str(name, length));
            }
        }
    }
    if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
        report(out.startupError, L"无法完整枚举启动项", error);
}
} // namespace
} // namespace tmgr

#include "catalog_apps.h"

namespace tmgr {
namespace {
void readStartup(Catalog& out) {
    Apartment apartment;
    for (const auto& source : sources) desktopStartup(out, source);
    packagedStartup(out);
    measureImpact(out.startup);
}
} // namespace

DWORD changeStartup(const Startup& expected, bool enable) {
    if (!expected.canChange) return ERROR_ACCESS_DENIED;
    const size_t split = expected.key.find(L'|');
    if (split == Str::npos || split + 1 == expected.key.size() || expected.key.find(L'\0') != Str::npos)
        return ERROR_INVALID_PARAMETER;
    const Str name = expected.key.substr(split + 1);
    for (const auto& source : sources) {
        if (!expected.key.starts_with(Str(source.id) + L":")) continue;
        Apartment apartment;
        Key approved, run;
        DWORD error = openApproval(approved, source, KEY_QUERY_VALUE | KEY_SET_VALUE);
        if (error) return error;
        Entry current;
        if (source.folder) {
            Str directory;
            error = startupDirectory(source, directory);
            if (!error) error = folderEntry(current, directory, name, true);
        } else {
            error = openKey(run, source.root, runKey, KEY_QUERY_VALUE | source.view);
            if (!error) error = runEntry(current, run.get(), name);
        }
        if (error) return error;
        if ((error = finishEntry(current, source, name, approved.get(), true))) return error;
        const Startup& item = current.item;
        if (item.key != expected.key || item.command != expected.command || item.path != expected.path ||
            item.enabled != expected.enabled) return ERROR_RETRY;
        if (item.enabled == enable) return ERROR_SUCCESS;
        if (enable && !current.targetKnown) return ERROR_NOT_SUPPORTED;
        if (run) {
            // File lookups above may have taken time. Recheck the source command
            // immediately before updating its separate Explorer approval record.
            Entry latest;
            if ((error = runEntry(latest, run.get(), name))) return error;
            if (latest.item.command != expected.command || latest.item.path != expected.path ||
                !current.revision.starts_with(latest.revision + L":")) return ERROR_RETRY;
        }
        Approval value{};
        value.flags = current.approval.flags >= 6 ? 6 : 2;
        if (!enable) {
            value.flags |= 1;
            GetSystemTimeAsFileTime(&value.disabled);
        }
        // No writes to Run, the startup folders, AppModel, or policy keys.
        error = RegSetValueExW(approved.get(), name.c_str(), 0, REG_BINARY,
                               reinterpret_cast<const BYTE*>(&value), sizeof value);
        if (error) return error;
        Approval after{};
        if ((error = readApproval(approved.get(), name, after))) return error;
        return after.flags == value.flags && !CompareFileTime(&after.disabled, &value.disabled)
            ? ERROR_SUCCESS : ERROR_RETRY;
    }
    return ERROR_NOT_SUPPORTED;
}
} // namespace tmgr
