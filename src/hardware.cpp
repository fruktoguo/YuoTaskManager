#include "model.h"
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <psapi.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <winioctl.h>
#include <dxgi.h>
#include <winternl.h> // NTSTATUS when WIN32_LEAN_AND_MEAN is enabled
#include <d3dkmthk.h>
#include <wrl/client.h>
#include <chrono>
#include <condition_variable>
#include <cwchar>
#include <future>
#include <map>
#include <mutex>
#include <string_view>
#include <thread>

#pragma comment(lib, "Advapi32.lib")
#pragma comment(lib, "Dxgi.lib")
#pragma comment(lib, "Gdi32.lib")
#pragma comment(lib, "Iphlpapi.lib")
#pragma comment(lib, "Pdh.lib")
#pragma comment(lib, "Psapi.lib")
#pragma comment(lib, "Ws2_32.lib")

namespace tmgr {
namespace {
using Microsoft::WRL::ComPtr;
using std::to_wstring;
using View = std::wstring_view;
using Clock = std::chrono::steady_clock;
constexpr double GiB = 1073741824.;
constexpr double MiB = 1048576.;
constexpr int secondsShown = 60;

Str number(double n, int decimals = 1) {
    if (n < 0 || !std::isfinite(n)) return {};
    wchar_t buffer[64]{};
    swprintf_s(buffer, L"%.*f", decimals, n);
    return buffer;
}
Str percent(double n) { return n < 0 ? Str{} : number(n, 0) + L"%"; }
Str join(Str a, const Str& b, const wchar_t* separator = L"  ") {
    if (a.empty()) return b;
    if (!b.empty()) a.append(separator).append(b);
    return a;
}
Str capacity(double bytes) {
    if (bytes < 0) return {};
    if (bytes >= GiB) return number(bytes / GiB) + L" GB";
    if (bytes >= MiB) return number(bytes / MiB) + L" MB";
    return number(bytes / 1024., 0) + L" KB";
}
Str usedOf(double bytes, double total) {
    if (bytes < 0) return {};
    if (total <= 0) return capacity(bytes);
    return number(bytes / GiB) + L"/" + number(total / GiB) + L" GB";
}
Str rate(double bytes, bool network = false) {
    if (bytes < 0) return {};
    if (network) {
        if (bytes >= 125000000.) return number(bytes / 125000000.) + L" Gbps";
        if (bytes >= 125000.) return number(bytes / 125000.) + L" Mbps";
        return number(bytes / 125.) + L" Kbps";
    }
    return capacity(bytes) + L"/秒";
}
Str trim(Str text) {
    constexpr auto spaces = L" \t\r\n";
    text.erase(0, text.find_first_not_of(spaces));
    text.erase(text.find_last_not_of(spaces) + 1);
    return text;
}

// One slot per elapsed second, even if the caller changes its refresh rate or pauses.
class Graphs {
    struct Series {
        U64 last{};
        std::vector<double> data, second;
    };
    std::unordered_map<Str, Series> history;
    U64 now{}, previous{};
public:
    void begin(U64 millis) {
        previous = now;
        now = millis;
        std::erase_if(history, [&](const auto& item) { return now / 1000 - item.second.last / 1000 >= secondsShown; });
    }
    void add(Device& d, const Str& label, const Str& unit, double y, double limit = 100,
             bool dual = false, double other = -1) {
        auto& s = history[d.key + L"/" + label];
        const auto shift = static_cast<size_t>(std::min<U64>(secondsShown, now / 1000 - s.last / 1000));
        auto push = [&](std::vector<double>& a, double v) {
            if (a.empty()) a.resize(secondsShown, -1);
            else if (shift) {
                const double last = a.back();
                a.erase(a.begin(), a.begin() + shift);
                a.resize(secondsShown, -1);
                // Display vertices on the straight segment between consecutive samples.
                // The slow mode is 4 s; do not span a pause or an unavailable reading.
                if (s.last == previous && now - previous <= 5000 && last >= 0 && v >= 0) {
                    for (size_t i = 1; i < shift; ++i)
                        a[secondsShown - 1 - i] = std::lerp(v, last, double(i) / shift);
                }
            }
            a.back() = v;
        };
        push(s.data, y);
        if (dual) push(s.second, other);
        s.last = now;
        d.charts.push_back({label, unit, limit, s.data, s.second});
    }
    // Counters and history stay in bytes/s. Choose one display unit for both curves.
    void throughput(Device& d, const Str& label, double primary, double secondary, bool network) {
        add(d, label, L"", primary, 0, true, secondary);
        auto& chart = d.charts.back();
        const double peak = std::max(*std::max_element(chart.values.begin(), chart.values.end()),
                                     *std::max_element(chart.secondary.begin(), chart.secondary.end()));
        const bool large = peak >= (network ? 125000. : MiB);
        const double divisor = network ? (large ? 125000. : 125.) : (large ? MiB : 1024.);
        chart.unit = network ? (large ? L"Mbps" : L"Kbps") : (large ? L"MB/s" : L"KB/s");
        chart.ceiling = std::max(1., std::ceil(peak / divisor));
        for (auto* series : {&chart.values, &chart.secondary})
            for (double& v : *series) if (v >= 0) v /= divisor;
    }
    static void repeatForDetail(Device& d) { d.charts.push_back(d.charts.front()); }
};

// Keep wildcard counters open: a new query loses the previous timestamps needed for rates.
class Counters {
    PDH_HQUERY query{};
    std::vector<BYTE> buffer;
    bool ready{};
    Clock::time_point primed{};
    static constexpr DWORD format = PDH_FMT_DOUBLE | PDH_FMT_NOSCALE | PDH_FMT_NOCAP100;
    static bool valid(const PDH_FMT_COUNTERVALUE& v) {
        return (v.CStatus == PDH_CSTATUS_NEW_DATA || v.CStatus == PDH_CSTATUS_VALID_DATA) &&
               std::isfinite(v.doubleValue) && v.doubleValue >= 0;
    }
    PDH_HCOUNTER open(const wchar_t* path) {
        PDH_HCOUNTER h{};
        return query && PdhAddEnglishCounterW(query, path, 0, &h) == ERROR_SUCCESS ? h : nullptr;
    }
public:
    PDH_HCOUNTER frequency{}, performance{}, processor{}, privileged{}, idle{}, read{}, write{}, latency{}, engines{},
                 dedicated{}, shared{}, pidDedicated{}, pidShared{};
    Counters() {
        if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS) return;
        frequency = open(LR"(\Processor Information(_Total)\Processor Frequency)");
        performance = open(LR"(\Processor Information(_Total)\% Processor Performance)");
        processor = open(LR"(\Processor Information(*)\% Processor Time)");
        privileged = open(LR"(\Processor Information(*)\% Privileged Time)");
        idle = open(LR"(\PhysicalDisk(*)\% Idle Time)");
        read = open(LR"(\PhysicalDisk(*)\Disk Read Bytes/sec)");
        write = open(LR"(\PhysicalDisk(*)\Disk Write Bytes/sec)");
        latency = open(LR"(\PhysicalDisk(*)\Avg. Disk sec/Transfer)");
        engines = open(LR"(\GPU Engine(*)\Utilization Percentage)");
        dedicated = open(LR"(\GPU Adapter Memory(*)\Dedicated Usage)");
        shared = open(LR"(\GPU Adapter Memory(*)\Shared Usage)");
        pidDedicated = open(LR"(\GPU Process Memory(*)\Dedicated Usage)");
        pidShared = open(LR"(\GPU Process Memory(*)\Shared Usage)");
        ready = PdhCollectQueryData(query) == ERROR_SUCCESS;
        primed = Clock::now();
    }
    Counters(const Counters&) = delete;
    ~Counters() { if (query) PdhCloseQuery(query); }
    void collect() {
        // Use the priming sample itself if requested immediately, instead of deriving
        // rates from two nearly simultaneous samples taken during initialization.
        if (!ready || Clock::now() - primed >= std::chrono::milliseconds(100))
            ready = query && PdhCollectQueryData(query) == ERROR_SUCCESS;
        primed = {};
    }
    double value(PDH_HCOUNTER h) const {
        PDH_FMT_COUNTERVALUE v{};
        return ready && h && !PdhGetFormattedCounterValue(h, format, nullptr, &v) && valid(v) ? v.doubleValue : -1;
    }
    template<class F> void each(PDH_HCOUNTER h, F consume) {
        if (!ready || !h) return;
        DWORD bytes = 0, count = 0;
        if (PdhGetFormattedCounterArrayW(h, format, &bytes, &count, nullptr) != PDH_MORE_DATA || !bytes) return;
        if (bytes > buffer.size()) buffer.resize(bytes);
        auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer.data());
        if (PdhGetFormattedCounterArrayW(h, format, &bytes, &count, items) != ERROR_SUCCESS) return;
        for (DWORD i = 0; i < count; ++i) {
            const auto& item = items[i];
            if (item.szName && valid(item.FmtValue)) consume(View(item.szName), item.FmtValue.doubleValue);
        }
    }
};

Str uptime(U64 millis) {
    const U64 s = millis / 1000;
    wchar_t text[48]{};
    swprintf_s(text, L"%llu:%02llu:%02llu:%02llu", s / 86400, s / 3600 % 24, s / 60 % 60, s % 60);
    return text;
}
struct CpuInfo {
    static double addCharts(Device& cpu, Graphs& graphs, Counters& c, double snapshotLoad);
    Str model;
    std::vector<std::pair<Str, Str>> details;
    double installed = -1;
    CpuInfo() {
        constexpr auto key = L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0";
        wchar_t brand[256]{};
        DWORD size = sizeof brand, nominal{};
        if (!RegGetValueW(HKEY_LOCAL_MACHINE, key, L"ProcessorNameString", RRF_RT_REG_SZ, nullptr, brand, &size))
            model = trim(brand);
        size = sizeof nominal;
        if (!RegGetValueW(HKEY_LOCAL_MACHINE, key, L"~MHz", RRF_RT_REG_DWORD, nullptr, &nominal, &size) && nominal)
            details.emplace_back(L"标称频率", number(nominal / 1000., 2) + L" GHz");
        ULONGLONG kb{};
        if (GetPhysicallyInstalledSystemMemory(&kb) && kb) installed = kb * 1024.;
        DWORD bytes = 0, sockets = 0, cores = 0;
        U64 caches[4]{};
        GetLogicalProcessorInformationEx(RelationAll, nullptr, &bytes);
        std::vector<BYTE> data(bytes);
        if (bytes && GetLogicalProcessorInformationEx(RelationAll,
                reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(data.data()), &bytes)) {
            for (DWORD i = 0; i < bytes;) {
                auto* r = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(data.data() + i);
                if (!r->Size || r->Size > bytes - i) break;
                if (r->Relationship == RelationProcessorPackage) ++sockets;
                if (r->Relationship == RelationProcessorCore) ++cores;
                if (r->Relationship == RelationCache && r->Cache.Level < 4) caches[r->Cache.Level] += r->Cache.CacheSize;
                i += r->Size;
            }
        }
        if (sockets) details.emplace_back(L"插槽", to_wstring(sockets));
        if (cores) details.emplace_back(L"内核", to_wstring(cores));
        if (DWORD logical = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS))
            details.emplace_back(L"逻辑处理器", to_wstring(logical));
        for (int level = 1; level <= 3; ++level)
            if (caches[level]) details.emplace_back(L"L" + to_wstring(level) + L" 缓存", capacity(double(caches[level])));
    }
    void append(Hardware& out, Graphs& graphs, Counters& c, const Snapshot& snapshot, U64 now) const {
        PERFORMANCE_INFORMATION p{};
        const bool ok = GetPerformanceInfo(&p, sizeof p) != FALSE;
        Device cpu{L"cpu", L"CPU（处理器）", model, {}, RGB(39, 130, 159)};
        const double load = addCharts(cpu, graphs, c, snapshot.cpu);
        const double mhz = c.value(c.frequency);
        const Str speed = mhz > 0 ? number(mhz / 1000., 2) + L" GHz" : Str{};
        cpu.summary = join(percent(load), speed);
        cpu.stats = {{L"利用率", percent(load)}, {L"速度", speed}};
        if (ok || !snapshot.processes.empty()) {
            cpu.stats.emplace_back(L"进程", to_wstring(ok ? p.ProcessCount : snapshot.processes.size()));
            cpu.stats.emplace_back(L"线程", to_wstring(ok ? p.ThreadCount : snapshot.threadCount));
            cpu.stats.emplace_back(L"句柄", to_wstring(ok ? p.HandleCount : snapshot.handleCount));
        }
        cpu.stats.emplace_back(L"正常运行时间", uptime(now));
        cpu.details = details;
        if (const double performance = c.value(c.performance); performance >= 0)
            cpu.details.emplace_back(L"相对标称性能", percent(performance));
        out.devices.push_back(std::move(cpu));

        U64 total = snapshot.totalMemory, available = snapshot.availableMemory;
        if (ok) {
            total = p.PhysicalTotal * p.PageSize;
            available = p.PhysicalAvailable * p.PageSize;
        } else if (!total) {
            MEMORYSTATUSEX m{sizeof m};
            if (GlobalMemoryStatusEx(&m)) { total = m.ullTotalPhys; available = m.ullAvailPhys; }
        }
        const double used = total && total >= available ? double(total - available) : -1;
        const double pct = used >= 0 ? used * 100 / total : -1;
        Device ram{L"memory", L"内存", capacity(installed > 0 ? installed : total ? double(total) : -1),
                   join(usedOf(used, double(total)), pct < 0 ? Str{} : L"(" + percent(pct) + L")", L" "), RGB(128, 75, 194)};
        graphs.add(ram, L"使用率", L"%", pct);
        graphs.add(ram, L"内存使用量", L"GB", used < 0 ? -1 : used / GiB, total ? total / GiB : 1);
        ram.stats.emplace_back(L"使用中", capacity(used));
        if (used >= 0) ram.stats.emplace_back(L"可用", capacity(double(available)));
        if (ok) {
            const double page = double(p.PageSize);
            ram.stats.emplace_back(L"已提交", usedOf(p.CommitTotal * page, p.CommitLimit * page));
            ram.stats.emplace_back(L"系统缓存", capacity(p.SystemCache * page));
            ram.stats.emplace_back(L"分页池", capacity(p.KernelPaged * page));
            ram.stats.emplace_back(L"非分页池", capacity(p.KernelNonpaged * page));
            ram.details.emplace_back(L"提交峰值", capacity(p.CommitPeak * page));
        }
        if (total) ram.details.emplace_back(L"可用总量", capacity(double(total)));
        if (total && installed >= total) ram.details.emplace_back(L"为硬件保留", capacity(installed - total));
        out.devices.push_back(std::move(ram));
    }
};

// All instance fields below are ASCII numbers. Consume just the expected prefix so
// a malformed name cannot silently become disk 0, PID 0 or the first GPU.
bool take(View& s, View prefix) {
    if (!s.starts_with(prefix)) return false;
    s.remove_prefix(prefix.size());
    return true;
}
bool integer(View& s, DWORD& out, DWORD base = 10) {
    const auto before = s.size();
    U64 result = 0;
    while (!s.empty()) {
        const auto ch = s.front();
        DWORD digit;
        if (ch >= L'0' && ch <= L'9') digit = ch - L'0';
        else if (ch >= L'a' && ch <= L'f') digit = ch - L'a' + 10;
        else if (ch >= L'A' && ch <= L'F') digit = ch - L'A' + 10;
        else break;
        if (digit >= base) break;
        result = result * base + digit;
        if (result > MAXDWORD) return false;
        s.remove_prefix(1);
    }
    out = DWORD(result);
    return s.size() != before;
}

double CpuInfo::addCharts(Device& cpu, Graphs& graphs, Counters& c, double snapshotLoad) {
    struct Usage { double busy = -1, kernel = -1; } total;
    // Match the two wildcard arrays by numeric instance, never by PDH enumeration order.
    std::map<std::pair<DWORD, DWORD>, Usage> logical;
    auto collect = [&](PDH_HCOUNTER h, double Usage::*field) {
        c.each(h, [&](View name, double value) {
            value = std::min(100., value);
            if (name == L"_Total") { total.*field = value; return; }
            DWORD node, index;
            if (integer(name, node) && take(name, L",") && integer(name, index) && name.empty())
                logical[{node, index}].*field = value; // excludes <node>,_Total
        });
    };
    collect(c.processor, &Usage::busy);
    collect(c.privileged, &Usage::kernel);
    if (snapshotLoad >= 0) total.busy = std::min(100., snapshotLoad);
    auto add = [&](const Str& label, const Usage& sample) {
        graphs.add(cpu, label, L"%", sample.busy, 100, true, sample.kernel);
        auto& kernel = cpu.charts.back().secondary;
        if (std::none_of(kernel.begin(), kernel.end(), [](double v) { return v >= 0; })) kernel.clear();
    };
    // [0] thumbnail, [1] total, [2..] logical processors. Never pretend a subtotal is a CPU.
    add(L"利用率", total);
    graphs.repeatForDetail(cpu);
    cpu.charts.front().secondary.clear();
    if (logical.size() == GetActiveProcessorCount(ALL_PROCESSOR_GROUPS) &&
        std::any_of(logical.begin(), logical.end(), [](const auto& row) { return row.second.busy >= 0; })) {
        cpu.charts.reserve(logical.size() + 2);
        for (const auto& [id, sample] : logical)
            add(L"CPU " + to_wstring(id.first) + L"," + to_wstring(id.second), sample);
    }
    return total.busy;
}

struct DiskInfo {
    Str model, bus, size, volumes;
    explicit DiskInfo(DWORD index) {
        Str path = L"\\\\.\\PhysicalDrive" + to_wstring(index);
        HANDLE file = CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                  OPEN_EXISTING, 0, nullptr);
        if (file == INVALID_HANDLE_VALUE) return;
        std::unique_ptr<void, decltype(&CloseHandle)> close(file, CloseHandle);
        DWORD bytes = 0;
        DISK_GEOMETRY_EX geometry{};
        if (DeviceIoControl(file, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, nullptr, 0,
                            &geometry, sizeof geometry, &bytes, nullptr) && geometry.DiskSize.QuadPart > 0)
            size = capacity(double(geometry.DiskSize.QuadPart));
        STORAGE_PROPERTY_QUERY q{};
        q.PropertyId = StorageDeviceProperty;
        q.QueryType = PropertyStandardQuery;
        alignas(STORAGE_DEVICE_DESCRIPTOR) BYTE data[4096]{};
        if (!DeviceIoControl(file, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, data, sizeof data,
                             &bytes, nullptr) || bytes < sizeof(STORAGE_DEVICE_DESCRIPTOR)) return;
        auto* desc = reinterpret_cast<STORAGE_DEVICE_DESCRIPTOR*>(data);
        auto field = [&](DWORD offset) -> Str {
            if (!offset || offset >= bytes) return {};
            const char* value = reinterpret_cast<const char*>(data + offset);
            const size_t length = strnlen_s(value, bytes - offset);
            if (length == bytes - offset) return {};
            return trim(Str(value, value + length));
        };
        model = join(field(desc->VendorIdOffset), field(desc->ProductIdOffset), L" ");
        switch (desc->BusType) {
        case BusTypeNvme: bus = L"NVMe"; break;
        case BusTypeSata: bus = L"SATA"; break;
        case BusTypeUsb: bus = L"USB"; break;
        case BusTypeScsi: bus = L"SCSI"; break;
        case BusTypeRAID: bus = L"RAID"; break;
        case BusTypeSas: bus = L"SAS"; break;
        case BusTypeVirtual: bus = L"虚拟磁盘"; break;
        case BusTypeFileBackedVirtual: bus = L"虚拟硬盘"; break;
        }
    }
};
class Disks {
    struct Sample { double idle = -1, read = -1, write = -1, latency = -1; };
    std::map<DWORD, DiskInfo> disks;
    U64 nextScan{};
    void scan() {
        // Discovery also works before PDH has a second sample, and with PerfDisk disabled.
        std::vector<wchar_t> names(16384);
        while (!QueryDosDeviceW(nullptr, names.data(), DWORD(names.size()))) {
            if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) return;
            names.resize(names.size() * 2);
        }
        std::map<DWORD, DiskInfo> current;
        for (auto* n = names.data(); *n; n += wcslen(n) + 1) {
            View s(n);
            DWORD index;
            if (take(s, L"PhysicalDrive") && integer(s, index) && s.empty())
                current.try_emplace(index, index);
        }
        disks.swap(current);
    }
public:
    void append(Hardware& out, Graphs& graphs, Counters& c, U64 now) {
        if (now >= nextScan) { scan(); nextScan = now + 30000; }
        std::map<DWORD, Sample> samples;
        auto collect = [&](PDH_HCOUNTER counter, double Sample::*field) {
            c.each(counter, [&](View s, double v) {
                DWORD index;
                if (!integer(s, index) || (!s.empty() && !take(s, L" "))) return; // Excludes _Total
                auto& disk = disks.try_emplace(index, index).first->second;
                if (disk.volumes != s) disk.volumes = s;
                samples[index].*field = v;
            });
        };
        collect(c.idle, &Sample::idle);
        collect(c.read, &Sample::read);
        collect(c.write, &Sample::write);
        collect(c.latency, &Sample::latency);
        for (const auto& [id, disk] : disks) {
            const auto& s = samples[id];
            const double active = s.idle < 0 ? -1 : std::max(0., 100. - s.idle);
            out.disk = std::max(out.disk, active);
            Str name = L"磁盘 " + to_wstring(id);
            if (!disk.volumes.empty()) name += L" (" + disk.volumes + L")";
            Device d{L"disk:" + to_wstring(id), name, disk.model, join(disk.bus, percent(active)), RGB(77, 146, 17)};
            graphs.add(d, L"活动时间", L"%", active);
            graphs.repeatForDetail(d);
            graphs.throughput(d, L"传输速率（读取 / 写入）", s.read, s.write, false);
            d.stats = {{L"活动时间", percent(active)}, {L"平均响应时间", s.latency < 0 ? Str{} : number(s.latency * 1000, 2) + L" 毫秒"},
                       {L"读取速度", rate(s.read)}, {L"写入速度", rate(s.write)}};
            d.details = {{L"容量", disk.size}, {L"总线类型", disk.bus}};
            if (!disk.volumes.empty()) d.details.emplace_back(L"驱动器", disk.volumes);
            out.devices.push_back(std::move(d));
        }
    }
};

class Network {
    struct Link {
        Str ipv4, ipv6;
        U64 sent{}, received{};
        Clock::time_point tick{};
    };
    std::map<U64, Link> links;
    U64 nextScan{};
    static bool active(const MIB_IF_ROW2& r) {
        return r.OperStatus == IfOperStatusUp && r.Type != IF_TYPE_SOFTWARE_LOOPBACK &&
               !r.InterfaceAndOperStatusFlags.FilterInterface && !r.InterfaceAndOperStatusFlags.EndPointInterface;
    }
    void addresses() {
        PMIB_UNICASTIPADDRESS_TABLE table{};
        if (GetUnicastIpAddressTable(AF_UNSPEC, &table)) return;
        std::unique_ptr<MIB_UNICASTIPADDRESS_TABLE, decltype(&FreeMibTable)> release(table, FreeMibTable);
        for (ULONG i = 0; i < table->NumEntries; ++i) {
            const auto& row = table->Table[i];
            auto it = links.find(row.InterfaceLuid.Value);
            if (it == links.end() || row.DadState != IpDadStatePreferred) continue;
            wchar_t address[INET6_ADDRSTRLEN]{};
            const auto& a = row.Address;
            auto& link = it->second;
            if (a.si_family == AF_INET && link.ipv4.empty() && InetNtopW(AF_INET, &a.Ipv4.sin_addr, address, _countof(address)))
                link.ipv4 = address;
            if (a.si_family == AF_INET6 && (link.ipv6.empty() || !IN6_IS_ADDR_LINKLOCAL(&a.Ipv6.sin6_addr)) &&
                InetNtopW(AF_INET6, &a.Ipv6.sin6_addr, address, _countof(address))) link.ipv6 = address;
        }
    }
    static bool known(U64 speed) { return speed && speed != NET_IF_LINK_SPEED_UNKNOWN; }
    static void appendLink(Hardware& out, Graphs& graphs, Link& prev, const MIB_IF_ROW2& r) {
        const auto now = Clock::now();
        const auto seconds = std::chrono::duration<double>(now - prev.tick).count();
        auto delta = [&](U64 value, U64 last, U64 speed) {
            if (prev.tick == Clock::time_point{} || seconds <= 0 || value < last) return -1.;
            const double bytes = double(value - last) / seconds;
            if (known(speed)) out.net = std::max(out.net, std::min(100., bytes * 800 / speed));
            return bytes;
        };
        const double sent = delta(r.OutOctets, prev.sent, r.TransmitLinkSpeed);
        const double received = delta(r.InOctets, prev.received, r.ReceiveLinkSpeed);
        prev.sent = r.OutOctets;
        prev.received = r.InOctets;
        prev.tick = now;
        const Str kind = r.Type == IF_TYPE_IEEE80211 ? L"无线网络" : r.Type == IF_TYPE_ETHERNET_CSMACD ? L"以太网" : L"网络";
        Str name = kind;
        if (*r.Alias && kind != r.Alias) name += Str(L" · ") + r.Alias;
        Str summary = join(sent < 0 ? Str{} : L"发 " + rate(sent, true), received < 0 ? Str{} : L"收 " + rate(received, true));
        Device d{L"net:" + to_wstring(r.InterfaceLuid.Value), name, r.Description, summary, RGB(181, 99, 28)};
        graphs.throughput(d, L"吞吐量（接收 / 发送）", received, sent, true);
        graphs.repeatForDetail(d);
        d.stats = {{L"发送", rate(sent, true)}, {L"接收", rate(received, true)}};
        d.details = {{L"适配器名称", r.Alias}, {L"连接类型", kind}};
        if (known(r.ReceiveLinkSpeed)) d.details.emplace_back(L"接收链路速度", rate(r.ReceiveLinkSpeed / 8., true));
        if (known(r.TransmitLinkSpeed)) d.details.emplace_back(L"发送链路速度", rate(r.TransmitLinkSpeed / 8., true));
        if (!prev.ipv4.empty()) d.details.emplace_back(L"IPv4 地址", prev.ipv4);
        if (!prev.ipv6.empty()) d.details.emplace_back(L"IPv6 地址", prev.ipv6);
        out.devices.push_back(std::move(d));
    }
public:
    void append(Hardware& out, Graphs& graphs, U64 now) {
        // Enumerating all NDIS filters is noticeably more expensive than polling active LUIDs.
        PMIB_IF_TABLE2 table{};
        std::map<U64, const MIB_IF_ROW2*> rows;
        if (now >= nextScan && !GetIfTable2(&table)) nextScan = now + 5000;
        std::unique_ptr<MIB_IF_TABLE2, decltype(&FreeMibTable)> release(table, FreeMibTable);
        if (table) {
            for (DWORD i = 0; i < table->NumEntries; ++i) {
                auto& r = table->Table[i];
                if (active(r)) rows.emplace(r.InterfaceLuid.Value, &r);
            }
            std::erase_if(links, [&](const auto& entry) { return !rows.contains(entry.first); });
            for (const auto& [luid, row] : rows) {
                auto& link = links[luid];
                link.ipv4.clear();
                link.ipv6.clear();
            }
            addresses();
        }
        for (auto& [luid, link] : links) {
            if (table) appendLink(out, graphs, link, *rows.at(luid));
            else {
                MIB_IF_ROW2 row{};
                row.InterfaceLuid.Value = luid;
                if (!GetIfEntry2(&row) && active(row)) appendLink(out, graphs, link, row);
                else { link.tick = {}; nextScan = 0; }
            }
        }
    }
};

// DXGI can also enumerate virtual display-only endpoints that have no rendering engine.
bool canRender(LUID luid) {
    D3DKMT_OPENADAPTERFROMLUID open{};
    open.AdapterLuid = luid;
    if (D3DKMTOpenAdapterFromLuid(&open) < 0) return true;
    D3DKMT_ADAPTERTYPE flags{};
    D3DKMT_QUERYADAPTERINFO q{};
    q.hAdapter = open.hAdapter;
    q.Type = KMTQAITYPE_ADAPTERTYPE;
    q.pPrivateDriverData = &flags;
    q.PrivateDriverDataSize = sizeof flags;
    const auto status = D3DKMTQueryAdapterInfo(&q);
    D3DKMT_CLOSEADAPTER close{open.hAdapter};
    (void)D3DKMTCloseAdapter(&close);
    return status < 0 || (flags.RenderSupported && !flags.SoftwareDevice);
}
U64 combine(DWORD high, DWORD low) { return (U64(high) << 32) | low; }
struct GpuInstance {
    U64 luid{};
    DWORD pid{}, physical{}, index{};
    View type;
    bool parse(View name, bool process, bool engine) {
        DWORD high, low;
        if (process && !(take(name, L"pid_") && integer(name, pid) && take(name, L"_"))) return false;
        if (!(take(name, L"luid_0x") && integer(name, high, 16) && take(name, L"_0x") && integer(name, low, 16)
              && take(name, L"_phys_") && integer(name, physical))) return false;
        luid = combine(high, low);
        if (!engine) return true;
        if (!(take(name, L"_eng_") && integer(name, index) && take(name, L"_engtype_"))) return false;
        type = name.substr(0, name.find(L'#'));
        return !type.empty();
    }
};
Str engineLabel(View name) {
    if (name == L"Copy") return L"复制";
    if (name == L"VideoDecode") return L"视频解码";
    if (name == L"VideoEncode") return L"视频编码";
    if (name == L"VideoProcessing") return L"视频处理";
    if (name == L"Compute") return L"计算";
    if (name == L"Other") return L"其他";
    return Str(name);
}
struct GpuInfo {
    U64 luid{};
    Str name, model;
    double dedicated{}, shared{};
    struct Engine { Str type; double load = 0; };
    std::map<U64, Engine> nodes;
    double local = -1, system = -1;

    void append(Hardware& out, Graphs& graphs) const {
        std::map<Str, double> types;
        double usage = -1;
        Str busiest;
        for (const auto& [key, e] : nodes) {
            auto& v = types[e.type];
            v = std::max(v, e.load);
            if (e.load > usage) { usage = e.load; busiest = e.type; }
        }
        out.gpu = std::max(out.gpu, usage);
        Device d{L"gpu:" + to_wstring(luid), name + L"（图形处理器）", model, percent(usage), RGB(187, 76, 169)};
        graphs.add(d, L"利用率", L"%", usage);
        // Prefer four distinct engine types. Keep the busiest visible even on compute workloads.
        std::vector<Str> shown;
        auto show = [&](const Str& type) {
            if (shown.size() < 4 && types.contains(type) && std::find(shown.begin(), shown.end(), type) == shown.end())
                shown.push_back(type);
        };
        for (auto type : {L"3D", L"Copy", L"VideoDecode", L"VideoEncode", L"Compute"}) show(type);
        for (const auto& [type, value] : types) show(type);
        if (shown.size() == 4 && usage > 0 && std::find(shown.begin(), shown.end(), busiest) == shown.end())
            shown.back() = busiest;
        for (const auto& type : shown) graphs.add(d, engineLabel(type), L"%", types.at(type));
        if (shown.empty()) graphs.repeatForDetail(d);
        d.stats.emplace_back(L"利用率", percent(usage));
        if (usage > 0) d.stats.emplace_back(L"最忙引擎", engineLabel(busiest));
        auto memory = [&](const Str& label, double used, double total) {
            if (total <= 0 && used <= 0) return;
            if (total > 0) graphs.add(d, label, L"GB", used < 0 ? -1 : used / GiB, total / GiB);
            d.stats.emplace_back(label, usedOf(used, total));
            if (total > 0) d.details.emplace_back(label + L"容量", capacity(total));
        };
        memory(L"专用 GPU 内存", local, dedicated);
        memory(L"共享 GPU 内存", system, shared);
        if (local >= 0 && system >= 0) d.stats.emplace_back(L"GPU 内存", usedOf(local + system, dedicated + shared));
        out.devices.push_back(std::move(d));
    }
};
class Graphics {
    ComPtr<IDXGIFactory1> factory;
    std::vector<GpuInfo> cards;
    void discover() {
        if (factory && factory->IsCurrent()) return;
        cards.clear();
        factory.Reset();
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf())))) return;
        for (UINT index = 0;; ++index) {
            ComPtr<IDXGIAdapter1> adapter;
            if (FAILED(factory->EnumAdapters1(index, adapter.GetAddressOf()))) break;
            DXGI_ADAPTER_DESC1 d{};
            if (FAILED(adapter->GetDesc1(&d)) || (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) || !canRender(d.AdapterLuid)) continue;
            const auto id = combine(DWORD(d.AdapterLuid.HighPart), d.AdapterLuid.LowPart);
            cards.push_back({id, L"GPU " + to_wstring(cards.size()), d.Description,
                             double(d.DedicatedVideoMemory) + double(d.DedicatedSystemMemory), double(d.SharedSystemMemory)});
        }
    }
public:
    void append(Hardware& out, Graphs& graphs, Counters& c) {
        discover();
        for (auto& card : cards) {
            card.nodes.clear();
            card.local = card.system = -1;
        }
        auto each = [&](PDH_HCOUNTER counter, bool process, bool engine, auto consume) {
            c.each(counter, [&](View name, double value) {
                GpuInstance i;
                if (!i.parse(name, process, engine)) return;
                for (auto& card : cards) if (card.luid == i.luid) { consume(card, i, value); break; }
            });
        };
        auto processGpu = [&](DWORD pid) -> Hardware::Gpu& {
            return out.gpuByPid.try_emplace(pid, Hardware::Gpu{-1, 0, {}}).first->second;
        };
        each(c.engines, true, true, [&](GpuInfo& card, const GpuInstance& i, double value) {
            // Add PID contributions per physical node, never add different engines together.
            auto& node = card.nodes[combine(i.physical, i.index)];
            if (node.type.empty()) node.type = i.type;
            node.load = std::min(100., node.load + value);
            if (!i.pid) return;
            auto& p = processGpu(i.pid);
            if (value > p.usage) {
                p.usage = std::min(100., value);
                if (value > 0) p.engine = card.name + L" - " + engineLabel(i.type);
            }
        });
        auto adapterMemory = [&](PDH_HCOUNTER counter, double GpuInfo::*field) {
            each(counter, false, false, [&](GpuInfo& card, const GpuInstance&, double bytes) {
                card.*field = std::max(0., card.*field) + bytes;
            });
        };
        adapterMemory(c.dedicated, &GpuInfo::local);
        adapterMemory(c.shared, &GpuInfo::system);
        // Process allocations may be shared between PIDs. Only adapter counters measure card totals.
        auto allocation = [&](GpuInfo&, const GpuInstance& i, double bytes) {
            if (i.pid && bytes < double(UINT64_MAX)) processGpu(i.pid).bytes += U64(bytes);
        };
        each(c.pidDedicated, true, false, allocation);
        each(c.pidShared, true, false, allocation);
        for (const auto& card : cards) card.append(out, graphs);
    }
};

struct Collector {
    Counters counters;
    CpuInfo cpu;
    Disks disks;
    Network network;
    Graphics graphics;
    Graphs graphs;
    Hardware sample(const Snapshot& snapshot) {
        Hardware result;
        counters.collect();
        const auto now = GetTickCount64();
        graphs.begin(now);
        cpu.append(result, graphs, counters, snapshot, now);
        disks.append(result, graphs, counters, now);
        network.append(result, graphs, now);
        graphics.append(result, graphs, counters);
        return result;
    }
};

// The caller owns the cadence. Keep PDH and DXGI on a dedicated thread, idle between
// requests (including pause), and return a coherent result for this exact snapshot.
class Source final : public HardwareSource {
    using Job = std::packaged_task<Hardware(Collector&)>;
    std::mutex mutex;
    std::condition_variable changed;
    Job pending;
    bool stopping{};
    std::thread worker{[this] {
        Collector collector;
        for (;;) {
            std::unique_lock lock(mutex);
            changed.wait(lock, [&] { return pending.valid() || stopping; });
            if (stopping) return;
            Job job = std::move(pending);
            lock.unlock();
            changed.notify_all();
            job(collector);
        }
    }};
public:
    ~Source() override {
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        changed.notify_all();
        worker.join();
    }
    Hardware sample(const Snapshot& snapshot) override {
        Job job([&snapshot](Collector& collector) { return collector.sample(snapshot); });
        auto result = job.get_future();
        {
            std::unique_lock lock(mutex);
            changed.wait(lock, [&] { return !pending.valid(); });
            pending = std::move(job);
        }
        changed.notify_all();
        return result.get();
    }
};
} // namespace

std::unique_ptr<HardwareSource> makeHardwareSource() { return std::make_unique<Source>(); }
} // namespace tmgr
