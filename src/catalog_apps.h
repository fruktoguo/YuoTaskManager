#pragma once
// Private implementation included by catalog_startup.h.
namespace tmgr {
namespace {
Str attribute(IXmlReader* reader, PCWSTR name) {
    if (reader->MoveToAttributeByName(name, nullptr) != S_OK) return {};
    PCWSTR value = nullptr;
    if (FAILED(reader->GetValue(&value, nullptr))) value = nullptr;
    Str result = value ? value : L"";
    reader->MoveToElement();
    return result;
}

template<class Visit>
bool readXml(const Str& path, Visit visit) {
    if (!localPath(path)) return false;
    ComPtr<IStream> stream;
    ComPtr<IXmlReader> reader;
    if (FAILED(SHCreateStreamOnFileEx(path.c_str(), STGM_READ | STGM_SHARE_DENY_NONE,
                                       FILE_ATTRIBUTE_NORMAL, FALSE, nullptr, &stream)) ||
        FAILED(CreateXmlReader(IID_PPV_ARGS(&reader), nullptr)) ||
        FAILED(reader->SetProperty(XmlReaderProperty_DtdProcessing, DtdProcessing_Prohibit)) ||
        FAILED(reader->SetInput(stream.Get()))) return false;
    XmlNodeType type{};
    HRESULT result;
    while ((result = reader->Read(&type)) == S_OK) {
        const bool text = type == XmlNodeType_Text || type == XmlNodeType_CDATA;
        if (!text && type != XmlNodeType_Element && type != XmlNodeType_EndElement) continue;
        PCWSTR raw = nullptr;
        UINT depth = 0;
        if (FAILED(reader->GetDepth(&depth)) ||
            FAILED(text ? reader->GetValue(&raw, nullptr) : reader->GetLocalName(&raw, nullptr))) return false;
        // Moving the reader to attributes invalidates XmlLite's string pointers.
        const Str token = raw ? raw : L"";
        visit(reader.Get(), type, depth, token);
    }
    return result == S_FALSE;
}

Str packageString(const Str& package, const Str& text) {
    if (_wcsnicmp(text.c_str(), L"ms-resource:", 12)) return text;
    Str uri = text.substr(12);
    if (!uri.starts_with(L"//")) {
        if (!uri.starts_with(L'/')) uri = L"/Resources/" + uri;
        uri = L"//" + package.substr(0, package.find(L'_')) + uri;
    }
    const Str ref = L"@{" + package + L"?ms-resource:" + uri + L"}";
    wchar_t translated[1024]{};
    return SUCCEEDED(SHLoadIndirectString(ref.c_str(), translated, ARRAYSIZE(translated), nullptr))
        ? translated : L"";
}

using TaskStates = std::unordered_map<Str, DWORD>;

void manifestTasks(Catalog& out, const Str& package, const TaskStates& states) {
    UINT32 length = 0;
    if (GetPackagePathByFullName(package.c_str(), &length, nullptr) != ERROR_INSUFFICIENT_BUFFER || !length) return;
    Str root(length, L'\0');
    if (GetPackagePathByFullName(package.c_str(), &length, root.data())) return;
    root.resize(length - 1);
    Str app, extension, publisher, display, field;
    bool startup = false;
    std::vector<Startup> tasks;
    const bool parsed = readXml(root + L"\\AppxManifest.xml", [&](IXmlReader* xml, XmlNodeType type,
                                                            UINT depth, const Str& token) {
        if (type == XmlNodeType_EndElement) {
            field.clear();
            if (token == L"Extension") startup = false;
        } else if (type == XmlNodeType_Element) {
            field = token;
            if (token == L"Application") {
                app = attribute(xml, L"Executable");
                startup = false;
            } else if (token == L"Extension") {
                startup = attribute(xml, L"Category") == L"windows.startupTask";
                if (startup) extension = attribute(xml, L"Executable");
            } else if (startup && token == L"StartupTask") {
                const Str id = attribute(xml, L"TaskId");
                auto it = states.find(id);
                if (it == states.end()) return;
                Startup item;
                item.key = L"Package:" + package + L"|" + id;
                item.name = packageString(package, attribute(xml, L"DisplayName"));
                if (item.name.empty()) item.name = display.empty() ? id : display;
                item.publisher = publisher;
                const Str& file = extension.empty() ? app : extension;
                if (!file.empty() && PathIsRelativeW(file.c_str()) && file.find(L"..") == Str::npos) {
                    item.path = root + L"\\" + file;
                    item.command = L"\"" + item.path + L"\"";
                } else item.path = root;
                // StartupTaskState::Enabled and EnabledByPolicy. Public StartupTask
                // control is scoped to the caller's own package, so never edit these.
                item.enabled = it->second == 2 || it->second == 4;
                tasks.push_back(std::move(item));
            }
        } else if (depth == 3) {
            if (field == L"PublisherDisplayName") publisher = packageString(package, token);
            if (field == L"DisplayName") display = packageString(package, token);
        }
    });
    if (!parsed) return;
    for (auto& item : tasks) {
        describe(item, false);
        out.startup.push_back(std::move(item));
    }
}

template<class Visit>
DWORD subkeys(HKEY parent, Visit visit) {
    for (DWORD index = 0;; ++index) {
        wchar_t name[256];
        DWORD size = ARRAYSIZE(name);
        DWORD error = RegEnumKeyExW(parent, index, name, &size, nullptr, nullptr, nullptr, nullptr);
        if (error == ERROR_NO_MORE_ITEMS) return ERROR_SUCCESS;
        if (error) return error;
        visit(name);
    }
}

void packagedStartup(Catalog& out) {
    Key families;
    constexpr PCWSTR systemAppData = L"Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\"
                                      L"CurrentVersion\\AppModel\\SystemAppData";
    DWORD error = openKey(families, HKEY_CURRENT_USER, systemAppData, KEY_ENUMERATE_SUB_KEYS);
    if (error) {
        if (error != ERROR_FILE_NOT_FOUND) report(out.startupError, L"应用启动状态不可读", error);
        return;
    }
    // SystemAppData is a read-only hint. Discard orphan and unrelated State
    // values by verifying the current user's installed packages and task IDs.
    error = subkeys(families.get(), [&](PCWSTR family) {
        Key tasks;
        if (openKey(tasks, families.get(), family, KEY_ENUMERATE_SUB_KEYS)) return;
        TaskStates states;
        subkeys(tasks.get(), [&](PCWSTR id) {
            DWORD state = 0, size = sizeof state;
            if (!RegGetValueW(tasks.get(), id, L"State", RRF_RT_REG_DWORD, nullptr, &state, &size) &&
                size == sizeof state && state <= 4) states.emplace(id, state);
        });
        if (states.empty()) return;
        UINT32 count = 0, size = 0;
        if (FindPackagesByPackageFamily(family, PACKAGE_FILTER_HEAD, &count, nullptr, &size, nullptr, nullptr)
            != ERROR_INSUFFICIENT_BUFFER || !count || !size) return;
        std::vector<PWSTR> names(count);
        std::vector<wchar_t> storage(size);
        if (FindPackagesByPackageFamily(family, PACKAGE_FILTER_HEAD, &count, names.data(), &size,
                                        storage.data(), nullptr)) return;
        for (UINT32 i = 0; i < count; ++i) manifestTasks(out, names[i], states);
    });
    if (error) report(out.startupError, L"无法完整枚举应用启动任务", error);
}

Str latestStartupLog() {
    HANDLE handle = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &handle)) return {};
    Handle token(handle);
    alignas(TOKEN_USER) BYTE data[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    DWORD used = 0;
    if (!GetTokenInformation(handle, TokenUser, data, sizeof data, &used)) return {};
    PWSTR raw = nullptr;
    if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(data)->User.Sid, &raw)) return {};
    Owner<PWSTR, LocalFree> sid(raw);
    const Str directory = systemDirectory() + L"\\WDI\\LogFiles\\StartupInfo";
    if (!localPath(directory, true)) return {};
    const Str filter = directory + L"\\" + raw + L"_StartupInfo*.xml";
    WIN32_FIND_DATAW row{};
    HANDLE first = FindFirstFileW(filter.c_str(), &row);
    if (first == INVALID_HANDLE_VALUE) return {};
    FindHandle search(first);
    FILETIME latest{};
    Str file;
    do {
        if (!(row.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && CompareFileTime(&row.ftLastWriteTime, &latest) > 0) {
            latest = row.ftLastWriteTime;
            file = directory + L"\\" + row.cFileName;
        }
    } while (FindNextFileW(first, &row));
    return file;
}

Str impactRating(U64 microseconds, U64 bytes) {
    if (microseconds > 1000000 || bytes > 3 * 1024 * 1024) return L"高";
    if (microseconds >= 300000 || bytes >= 300000) return L"中";
    return L"低";
}

void applyStartupLog(std::vector<Startup>& items, const Str& file) {
    // StartupInfo is a log of processes, not just auto-start entries. Never
    // assign measurements by basename or merge unrelated process instances.
    std::unordered_map<Str, std::vector<Startup*>> commands;
    for (auto& item : items) {
        if (item.enabled && !item.command.empty()) commands[expand(item.command)].push_back(&item);
    }
    Str field, command, units;
    constexpr U64 missing = ~U64{};
    U64 cpu = missing, disk = missing;
    std::unordered_map<Startup*, Str> results;
    bool root = false, process = false;
    const bool parsed = readXml(file, [&](IXmlReader* xml, XmlNodeType type, UINT depth, const Str& token) {
        if (type == XmlNodeType_Element) {
            if (depth == 0) root = token == L"StartupData";
            if (depth == 1) {
                process = root && token == L"Process";
                command.clear();
                cpu = disk = missing;
            }
            if (process && depth == 2) {
                field = token;
                if (field == L"CpuUsage" || field == L"DiskUsage") units = attribute(xml, L"Units");
            }
        } else if (type == XmlNodeType_EndElement) {
            field.clear();
            // XmlLite reports the closing tag before it pops the element.
            if (!process || depth != 2 || token != L"Process") return;
            process = false;
            auto match = commands.find(command);
            if (match == commands.end() || match->second.size() != 1) return;
            auto [it, unique] = results.emplace(match->second.front(), L"未衡量");
            if (!unique) it->second = L"未衡量";
            else if (cpu != missing && disk != missing) it->second = impactRating(cpu, disk);
        } else if (process && depth == 3) {
            if (field == L"CommandLine") command += token;
            if (field != L"CpuUsage" && field != L"DiskUsage") return;
            if (token.empty() || token.find_first_not_of(L"0123456789") != Str::npos) return;
            errno = 0;
            const U64 value = wcstoull(token.c_str(), nullptr, 10);
            if (errno) return;
            if (field == L"CpuUsage" && units == L"us") cpu = value;
            if (field == L"DiskUsage" && units == L"bytes") disk = value;
        }
    });
    if (parsed) for (auto& [item, rating] : results) item->impact = std::move(rating);
}

void measureImpact(std::vector<Startup>& items) {
    if (items.empty()) return;
    const Str file = latestStartupLog();
    if (!file.empty()) applyStartupLog(items, file);
}
} // namespace
} // namespace tmgr
