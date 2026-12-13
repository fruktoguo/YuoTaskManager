#include "model.h"
#include <winternl.h>
#include <psapi.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <cwchar>

#pragma comment(lib, "Advapi32.lib")
#pragma comment(lib, "Dwmapi.lib")
#pragma comment(lib, "Psapi.lib")
#pragma comment(lib, "Shell32.lib")
#pragma comment(lib, "User32.lib")
#pragma comment(lib, "Version.lib")

namespace tmgr {
namespace {
using NativeQuery = decltype(&NtQuerySystemInformation);
using ProcessInfo = SYSTEM_PROCESS_INFORMATION;
using ThreadInfo = SYSTEM_THREAD_INFORMATION;
using Clock = std::chrono::steady_clock;

// Windows 11 x64, SDK 26100. Only decode the reserved parts of the SDK
// structure. CreateTime, UserTime and KernelTime use GetProcessTimes units.
struct Times {
    U64 privateWorkingSet, unused, cycles, created, user, kernel;
};
static_assert(sizeof(void*) == 8 && sizeof(ProcessInfo) == 0x100);
static_assert(offsetof(ProcessInfo, Reserved1) == 0x08 && sizeof(Times) == 0x30);
static_assert(offsetof(ProcessInfo, Reserved1) + offsetof(Times, created) == 0x20);
static_assert(offsetof(ProcessInfo, ImageName) == 0x38);
static_assert(offsetof(ProcessInfo, Reserved2) == 0x58); // InheritedFromUniqueProcessId
static_assert(offsetof(ProcessInfo, Reserved4) == 0x80); // PageFaultCount
static_assert(offsetof(ProcessInfo, PrivatePageCount) == 0xc8);
static_assert(offsetof(ProcessInfo, Reserved7) == 0xd0 && sizeof(IO_COUNTERS) == 0x30);
static_assert(sizeof(ThreadInfo) == 0x50 && offsetof(ThreadInfo, ThreadState) == 0x44
              && offsetof(ThreadInfo, WaitReason) == 0x48);

bool suspended(const BYTE* data, ULONG count) {
    constexpr ULONG waiting = 5, suspendedWait = 5, wrSuspended = 12;
    for (ULONG i = 0; i < count; ++i, data += sizeof(ThreadInfo)) {
        ThreadInfo t;
        std::memcpy(&t, data, sizeof(t));
        if (t.ThreadState != waiting || (t.WaitReason != suspendedWait && t.WaitReason != wrSuspended))
            return false;
    }
    return count != 0;
}

bool decode(const BYTE* data, size_t left, Snapshot& out) {
    for (;;) {
        if (left < sizeof(ProcessInfo)) return false;
        ProcessInfo info;
        std::memcpy(&info, data, sizeof(info));
        const size_t step = info.NextEntryOffset;
        const size_t bytes = step ? step : left;
        if (step && (step >= left || step % alignof(ProcessInfo))) return false;
        if (bytes < sizeof(info) || info.NumberOfThreads > (bytes - sizeof(info)) / sizeof(ThreadInfo))
            return false;
        const auto& image = info.ImageName;
        if (image.Length) {
            const auto begin = reinterpret_cast<uintptr_t>(data + sizeof(info) + info.NumberOfThreads * sizeof(ThreadInfo));
            const auto end = reinterpret_cast<uintptr_t>(data + bytes);
            const auto name = reinterpret_cast<uintptr_t>(image.Buffer);
            if (name < begin || name > end || name % alignof(wchar_t) || image.Length % sizeof(wchar_t)
                || image.Length > image.MaximumLength || image.Length > end - name)
                return false;
        }
        if (reinterpret_cast<uintptr_t>(info.UniqueProcessId) > MAXDWORD
            || reinterpret_cast<uintptr_t>(info.Reserved2) > MAXDWORD) return false;

        // PID 0 is idle time, not work done by a process. Including its
        // synthetic threads would also inflate the system thread count.
        if (info.UniqueProcessId) {
            const auto times = std::bit_cast<Times>(info.Reserved1);
            const auto io = std::bit_cast<IO_COUNTERS>(info.Reserved7);
            auto& p = out.processes.emplace_back();
            p.pid = HandleToULong(info.UniqueProcessId);
            p.parent = HandleToULong(info.Reserved2);
            p.session = info.SessionId;
            p.threads = info.NumberOfThreads;
            p.handles = info.HandleCount;
            p.created = times.created;
            p.cpuTicks = times.user + times.kernel;
            p.cycles = times.cycles;
            p.workingSet = info.WorkingSetSize;
            p.peakWorkingSet = info.PeakWorkingSetSize;
            p.privateWorkingSet = times.privateWorkingSet;
            p.privateBytes = info.PrivatePageCount; // private commit, in bytes on this ABI
            p.faults = info.Reserved4;
            p.readBytes = io.ReadTransferCount;
            p.writeBytes = io.WriteTransferCount;
            p.suspended = suspended(data + sizeof(info), p.threads);
            for (DWORD i = 0; i < p.threads; ++i) {
                ThreadInfo thread;
                std::memcpy(&thread, data + sizeof(info) + i * sizeof(thread), sizeof(thread));
                out.threadOwners.emplace_back(HandleToULong(thread.ClientId.UniqueThread), p.pid);
            }
            if (image.Length) p.exe.assign(image.Buffer, image.Length / sizeof(wchar_t));
            p.system = p.pid == 4 || p.session == 0;
            p.critical = p.pid == 4;
        }
        if (!step) return true;
        data += step;
        left -= step;
    }
}

struct Cpu {
    U64 total{}, idle{};
    DWORD count{};
};

// GetSystemTimes can cover only one processor group. Require a complete
// processor array so that all process deltas share the machine denominator.
Cpu cpuTimes(NativeQuery query) {
    const DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (!n) return {};
    std::vector<SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION> processors(n);
    const auto size = static_cast<ULONG>(n * sizeof(processors[0]));
    ULONG returned = 0;
    if (query(SystemProcessorPerformanceInformation, processors.data(), size, &returned) < 0
        || returned != size) return {};
    Cpu cpu{0, 0, n};
    for (const auto& core : processors) {
        cpu.total += core.KernelTime.QuadPart + core.UserTime.QuadPart; // kernel includes idle
        cpu.idle += core.IdleTime.QuadPart;
    }
    return cpu;
}

void systemTotals(Snapshot& out) {
    PERFORMANCE_INFORMATION info{};
    if (GetPerformanceInfo(&info, sizeof(info))) {
        out.totalMemory = info.PhysicalTotal * info.PageSize;
        out.availableMemory = info.PhysicalAvailable * info.PageSize;
        out.threadCount = info.ThreadCount;
        out.handleCount = info.HandleCount;
    } else {
        MEMORYSTATUSEX mem{};
        mem.dwLength = sizeof(mem);
        if (GlobalMemoryStatusEx(&mem)) {
            out.totalMemory = mem.ullTotalPhys;
            out.availableMemory = mem.ullAvailPhys;
        }
        for (const auto& p : out.processes) {
            out.threadCount += p.threads;
            out.handleCount += p.handles;
        }
    }
    if (out.totalMemory && out.availableMemory <= out.totalMemory)
        out.memory = 100.0 * (out.totalMemory - out.availableMemory) / out.totalMemory;
}

struct Metadata {
    Str path, arch, user;
    DWORD priority{};
    bool system{}, critical{}, eco{}, elevated{};
};

using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;
using Accounts = std::unordered_map<std::string, Str>;

void readAccount(HANDLE process, Metadata& meta, Accounts& accounts) {
    HANDLE raw = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &raw)) return;
    Handle token(raw, CloseHandle);
    DWORD length = 0;
    TOKEN_ELEVATION elevation{};
    if (GetTokenInformation(token.get(), TokenElevation, &elevation, sizeof(elevation), &length))
        meta.elevated = elevation.TokenIsElevated != 0;
    SE_TOKEN_USER user{};
    if (!GetTokenInformation(token.get(), TokenUser, &user, sizeof(user), &length)) return;
    PSID sid = user.TokenUser.User.Sid;
    meta.system = IsWellKnownSid(sid, WinLocalSystemSid) || IsWellKnownSid(sid, WinLocalServiceSid)
                  || IsWellKnownSid(sid, WinNetworkServiceSid);
    // Only retain the display name across samples. Look up each SID once in this batch.
    auto [it, inserted] = accounts.try_emplace(std::string(static_cast<const char*>(sid), GetLengthSid(sid)));
    if (inserted) {
        wchar_t name[257], domain[257];
        DWORD names = _countof(name), domains = _countof(domain);
        SID_NAME_USE use;
        if (LookupAccountSidW(nullptr, sid, name, &names, domain, &domains, &use))
            it->second = name;
    }
    meta.user = it->second;
}

void readIdentity(HANDLE process, Metadata& meta, Accounts& accounts) {
    wchar_t path[1024];
    DWORD length = _countof(path);
    if (QueryFullProcessImageNameW(process, 0, path, &length)) {
        meta.path.assign(path, length);
    } else if (GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
        Str full(32768, L'\0');
        length = static_cast<DWORD>(full.size());
        if (QueryFullProcessImageNameW(process, 0, full.data(), &length))
            meta.path.assign(full.data(), length);
    }
    USHORT machine = 0, native = 0;
    if (IsWow64Process2(process, &machine, &native)) {
        switch (machine ? machine : native) {
        case IMAGE_FILE_MACHINE_AMD64: meta.arch = L"x64"; break;
        case IMAGE_FILE_MACHINE_I386: meta.arch = L"x86"; break;
        case IMAGE_FILE_MACHINE_ARM64: meta.arch = L"ARM64"; break;
        case IMAGE_FILE_MACHINE_ARMNT: meta.arch = L"ARM"; break;
        }
    }
    readAccount(process, meta, accounts);
}

struct Entry {
    size_t index{};
    U64 created{}, cpuTicks{}, nextQuery{};
    Metadata meta;
};
using Entries = std::unordered_map<DWORD, Entry>;

void refresh(Entry& entry, const Process& p, U64 tick, Accounts& accounts) {
    Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p.pid), CloseHandle);
    FILETIME create, exit, kernel, user;
    if (!process || !GetProcessTimes(process.get(), &create, &exit, &kernel, &user)
        || std::bit_cast<U64>(create) != p.created) {
        entry.meta = {};
        entry.nextQuery = tick + 15000; // avoid repeated denied opens
        return;
    }
    auto& m = entry.meta;
    if (!m.priority) readIdentity(process.get(), m, accounts);
    m.priority = GetPriorityClass(process.get());
    PROCESS_POWER_THROTTLING_STATE power{PROCESS_POWER_THROTTLING_CURRENT_VERSION};
    m.eco = GetProcessInformation(process.get(), ProcessPowerThrottling, &power, sizeof(power))
            && (power.ControlMask & power.StateMask & PROCESS_POWER_THROTTLING_EXECUTION_SPEED);
    BOOL critical = FALSE;
    PROCESS_PROTECTION_LEVEL_INFORMATION level{};
    // The model has a single flag for both reasons to protect a process.
    m.critical = (IsProcessCritical(process.get(), &critical) && critical)
                 || (GetProcessInformation(process.get(), ProcessProtectionLevelInfo, &level, sizeof(level))
                     && level.ProtectionLevel != PROTECTION_LEVEL_NONE);
    entry.nextQuery = tick + 750;
}

struct Windows {
    const Entries& entries;
    std::vector<Process>& processes;
    HWND shell = GetShellWindow();

    static BOOL CALLBACK visit(HWND window, LPARAM param) {
        auto& self = *reinterpret_cast<Windows*>(param);
        if (window == self.shell || !IsWindowVisible(window)) return TRUE;
        const auto style = GetWindowLongPtrW(window, GWL_EXSTYLE);
        if (style & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) return TRUE;
        if (!(style & WS_EX_APPWINDOW) && GetWindow(window, GW_OWNER)) return TRUE;
        DWORD pid = 0;
        GetWindowThreadProcessId(window, &pid);
        auto it = self.entries.find(pid);
        if (it == self.entries.end()) return TRUE;
        auto& p = self.processes[it->second.index];
        if (p.window) return TRUE;
        RECT rect;
        if (!GetWindowRect(window, &rect) || IsRectEmpty(&rect)) return TRUE;
        DWORD cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked)
            return TRUE;
        p.window = window;
        p.hung = IsHungAppWindow(window) != FALSE;
        return TRUE;
    }
};

struct Image {
    Str description, company;
    Icon icon;
    bool used{};
};

void readVersion(const Str& path, Image& image) {
    DWORD ignored;
    const DWORD bytes = GetFileVersionInfoSizeW(path.c_str(), &ignored);
    if (!bytes || bytes > 1024 * 1024) return;
    std::vector<BYTE> info(bytes);
    if (!GetFileVersionInfoW(path.c_str(), 0, bytes, info.data())) return;
    auto field = [&](WORD language, WORD codepage, const wchar_t* key, Str& value) {
        if (!value.empty()) return;
        wchar_t query[96];
        swprintf_s(query, L"\\StringFileInfo\\%04x%04x\\%ls", language, codepage, key);
        void* ptr = nullptr;
        UINT chars = 0;
        if (VerQueryValueW(info.data(), query, &ptr, &chars) && ptr && chars) {
            const auto text = static_cast<const wchar_t*>(ptr);
            value.assign(text, wcsnlen_s(text, std::min(chars, 512u)));
        }
    };
    auto strings = [&](WORD language, WORD codepage) {
        field(language, codepage, L"FileDescription", image.description);
        field(language, codepage, L"CompanyName", image.company);
    };
    struct Translation { WORD language, codepage; };
    void* list = nullptr;
    UINT length = 0;
    if (VerQueryValueW(info.data(), L"\\VarFileInfo\\Translation", &list, &length) && list) {
        const auto items = static_cast<const Translation*>(list);
        for (size_t i = 0; i < length / sizeof(Translation) && i < 16; ++i)
            strings(items[i].language, items[i].codepage);
    }
    strings(0x0409, 1200);
    strings(0x0409, 1252);
}

void readImage(const Str& path, Image& image) {
    // Do not probe UNC, mapped network or removable drives for optional resources.
    if (path.size() < 3 || path[1] != L':' || path[2] != L'\\') return;
    wchar_t root[] = {path.front(), L':', L'\\', 0};
    if (GetDriveTypeW(root) != DRIVE_FIXED) return;
    readVersion(path, image);
    HICON icon = nullptr;
    if (ExtractIconExW(path.c_str(), 0, nullptr, &icon, 1) == 1 && icon)
        image.icon = ownIcon(icon);
}

class Source final : public ProcessSource {
    NativeQuery query = std::bit_cast<NativeQuery>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation"));
    std::vector<BYTE> buffer = std::vector<BYTE>(1024 * 1024);
    Entries entries;
    std::unordered_map<Str, Image> images;
    Cpu previous;

    bool capture(Snapshot& out) {
        constexpr NTSTATUS mismatch = static_cast<NTSTATUS>(0xc0000004);
        constexpr NTSTATUS tooSmall = static_cast<NTSTATUS>(0xc0000023);
        constexpr size_t maximum = 128 * 1024 * 1024;
        while (query) {
            ULONG used = 0;
            const NTSTATUS status = query(SystemProcessInformation, buffer.data(),
                                          static_cast<ULONG>(buffer.size()), &used);
            if (status >= 0) {
                out.processes.reserve(std::max<size_t>(entries.size() + 16, 512));
                out.threadOwners.reserve(std::min<size_t>(used, buffer.size()) / sizeof(ThreadInfo));
                return used <= buffer.size() && decode(buffer.data(), used, out);
            }
            if ((status != mismatch && status != tooSmall) || used > maximum || buffer.size() >= maximum)
                break;
            buffer.resize(std::min(maximum, std::max(buffer.size() * 2, size_t(used) + 65536)));
        }
        return false;
    }

    void update(Snapshot& out, U64 elapsed) {
        auto& list = out.processes;
        for (size_t i = 0; i < list.size(); ++i) {
            auto& p = list[i];
            auto& entry = entries[p.pid];
            if (entry.created != p.created || !p.created) {
                entry = {};
                entry.created = p.created;
            } else if (elapsed && p.cpuTicks >= entry.cpuTicks) {
                p.cpu = std::min(100.0, 100.0 * (p.cpuTicks - entry.cpuTicks) / elapsed);
            }
            entry.cpuTicks = p.cpuTicks;
            entry.index = i;
        }
        std::erase_if(entries, [&](const auto& pair) {
            auto index = pair.second.index;
            return index >= list.size() || list[index].pid != pair.first;
        });
        Windows windows{entries, list};
        EnumWindows(Windows::visit, reinterpret_cast<LPARAM>(&windows));
        Accounts accounts;
        for (auto& p : list) {
            auto parent = entries.find(p.parent);
            if (parent != entries.end() && parent->second.created >= p.created)
                p.parent = 0; // reused PID or self-reference, never build a cycle
            auto& entry = entries.at(p.pid);
            if (p.created && out.tick >= entry.nextQuery) refresh(entry, p, out.tick, accounts);
            const auto& m = entry.meta;
            p.system |= m.system;
            p.critical |= m.critical;
            p.eco = m.eco;
            p.elevated = m.elevated;
            p.priority = m.priority;
            p.path = m.path;
            p.user = m.user;
            p.arch = m.arch;
            p.name = p.exe;
        }
    }

    void decorate(Snapshot& out, bool first) {
        // Shared per executable. Defer disk access until after the first frame.
        const auto deadline = Clock::now() + std::chrono::milliseconds(8);
        unsigned remaining = first ? 0 : 16;
        for (bool foreground : {true, false}) {
            for (auto& p : out.processes) {
                if (p.path.empty() || (p.window != nullptr) != foreground) continue;
                auto it = images.find(p.path);
                if (it == images.end()) {
                    if (!remaining || images.size() >= 512 || Clock::now() >= deadline) continue;
                    --remaining;
                    it = images.try_emplace(p.path).first;
                    readImage(p.path, it->second);
                }
                auto& image = it->second;
                image.used = true;
                if (!image.description.empty()) p.name = image.description;
                p.company = image.company;
                p.icon = image.icon;
            }
        }
        std::erase_if(images, [](const auto& pair) { return !pair.second.used; });
        for (auto& pair : images) pair.second.used = false;
    }

public:
    Snapshot sample() override {
        Snapshot out;
        out.tick = GetTickCount64();
        if (!capture(out)) {
            out.processes.clear();
            out.threadOwners.clear();
            out.error = L"无法获取系统进程快照";
            return out;
        }
        const auto cpu = cpuTimes(query);
        U64 elapsed = 0;
        if (cpu.count && cpu.count == previous.count && cpu.total > previous.total) {
            elapsed = cpu.total - previous.total;
            if (cpu.idle >= previous.idle && cpu.idle - previous.idle <= elapsed)
                out.cpu = 100.0 * (elapsed - (cpu.idle - previous.idle)) / elapsed;
        }
        previous = cpu;
        systemTotals(out);
        const bool first = entries.empty();
        update(out, elapsed);
        decorate(out, first);
        return out;
    }
};
} // namespace

std::unique_ptr<ProcessSource> makeProcessSource() {
    return std::make_unique<Source>();
}
} // namespace tmgr
