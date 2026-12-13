#include "table.h"
#include <winsvc.h>
#include <shlwapi.h>
#include <bit>

namespace tmgr {
using std::to_wstring;
Str amount(double v, int decimals) {
    if (v < 0 || !std::isfinite(v)) return L"—";
    wchar_t buffer[80];
    swprintf_s(buffer, L"%.*f", decimals, v);
    return buffer;
}
Str priorityName(DWORD p) {
    const wchar_t* labels[] = {L"实时", L"高", L"高于正常", L"正常", L"低于正常", L"低"};
    for (int i = 0; i < 6; i++)
        if (priorities[i] == p) return labels[i];
    return {};
}
static Str uptime(U64 ticks) {
    auto s = ticks / 10000000;
    wchar_t text[40];
    swprintf_s(text, L"%02llu:%02llu:%02llu", s / 3600, s / 60 % 60, s % 60);
    return text;
}
static Str startTime(U64 ticks) {
    if (!ticks) return {};
    FILETIME t = std::bit_cast<FILETIME>(ticks), local;
    SYSTEMTIME time;
    if (!FileTimeToLocalFileTime(&t, &local) || !FileTimeToSystemTime(&local, &time)) return {};
    wchar_t text[40];
    swprintf_s(text, L"%u/%u/%u %02u:%02u:%02u", time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute,
               time.wSecond);
    return text;
}
static Str percent(double v) {
    return v < 0 ? L"—" : amount(v, v < 0.05 ? 0 : 1) + L"%";
}
static Str mb(double v) {
    return amount(v / 1048576.) + L" MB";
}
static Str speed(double v, bool net) {
    return v < 0 ? L"—" : amount(v / (net ? 125000. : 1048576.), v == 0 ? 0 : 1) + (net ? L" Mbps" : L" MB/秒");
}
Str processKey(const Process& p) {
    return to_wstring(p.pid) + L"/" + to_wstring(p.created);
}
static Str state(const Process& p) {
    return p.hung ? L"无响应" : p.suspended ? L"已挂起" : p.eco ? L"效率模式" : L"";
}
static Str serviceState(DWORD s) {
    switch (s) {
    case SERVICE_RUNNING:
        return L"正在运行";
    case SERVICE_PAUSED:
        return L"已暂停";
    case SERVICE_STOPPED:
        return L"已停止";
    case SERVICE_START_PENDING:
        return L"正在启动";
    case SERVICE_STOP_PENDING:
        return L"正在停止";
    case SERVICE_PAUSE_PENDING:
        return L"正在暂停";
    case SERVICE_CONTINUE_PENDING:
        return L"正在继续";
    default:
        return {};
    }
}
Str Row::path() const {
    return process ? process->path : startup ? startup->path : usage ? usage->path : Str{};
}
HICON Row::icon() const {
    return process ? process->icon.get() : startup ? startup->icon.get() : usage ? usage->icon.get() : nullptr;
}
void Row::add(const Process& p) {
    auto sum = [](double& a, double b) {
        if (b >= 0) a = std::max(0., a) + b;
    };
    sum(cpu, p.cpu);
    sum(net, p.net);
    sum(disk, p.disk);
    sum(gpu, p.gpu);
    if (gpu > 100) gpu = 100;
    memory += p.privateWorkingSet;
    gpuBytes += p.gpuMemory;
    members.push_back(&p);
}
Str Row::cell(Field id) const {
    if (id >= Memory && id <= Network && denominators[id - Memory] != 0) {
        const auto scale = denominators[id - Memory];
        const auto n = value(id);
        return n < 0 || scale < 0 ? L"—" : percent(100 * n / scale);
    }
    switch (id) {
    case Name:
        return name + (count ? L" (" + to_wstring(count) + L")" : L"");
    case Status:
        return status;
    case Pid:
        if (service) return service->pid ? to_wstring(service->pid) : Str{};
        return process && !count ? to_wstring(process->pid) : Str{};
    case CPU:
        return percent(cpu);
    case Memory:
        return mb(double(memory));
    case Disk:
        return speed(disk, false);
    case Network:
        return speed(net, true);
    case GPU:
        return percent(gpu);
    case GpuBytes:
        return gpu < 0 && !gpuBytes ? L"—" : mb(double(gpuBytes));
    case Company:
        return startup ? startup->publisher : process ? process->company : Str{};
    case Description:
        return service ? service->display : process ? process->name : Str{};
    case Group:
        return service ? service->group : Str{};
    case Path:
        return path();
    case Impact:
        return startup ? startup->impact : Str{};
    case SessionId:
        return session ? to_wstring(session->id) : process ? to_wstring(process->session) : Str{};
    case Station:
        return session ? session->station : Str{};
    case Client:
        return session ? session->client : Str{};
    case NetTotal:
        return usage && usage->netKnown ? mb(double(usage->netBytes)) : L"—";
    case CpuTime:
        return usage ? uptime(usage->cpuTicks) : process ? uptime(process->cpuTicks) : Str{};
    case Read:
        return usage ? mb(double(usage->readBytes)) : process ? to_wstring(process->readBytes) : Str{};
    case Written:
        return usage ? mb(double(usage->writeBytes)) : process ? to_wstring(process->writeBytes) : Str{};
    default:
        break;
    }
    if (!process) return {};
    const auto& p = *process;
    switch (id) {
    case Engine:
        return p.engine;
    case User:
        return p.user;
    case Image:
        return p.exe;
    case Architecture:
        return p.arch;
    case Priority:
        return priorityName(p.priority);
    case Parent:
        return p.parent ? to_wstring(p.parent) : Str{};
    case Threads:
        return to_wstring(p.threads);
    case Handles:
        return to_wstring(p.handles);
    case Working:
        return mb(double(p.workingSet));
    case Peak:
        return mb(double(p.peakWorkingSet));
    case Commit:
        return mb(double(p.privateBytes));
    case PageFaults:
        return to_wstring(p.faults);
    case Elevated:
        return p.user.empty() ? L"" : p.elevated ? L"是" : L"否";
    case Started:
        return startTime(p.created);
    default:
        return {};
    }
}
static bool numeric(Field f) {
    switch (f) {
    case Pid:
    case CPU:
    case Memory:
    case Disk:
    case Network:
    case GPU:
    case SessionId:
    case Threads:
    case Handles:
    case Working:
    case Peak:
    case Commit:
    case CpuTime:
    case Read:
    case Written:
    case PageFaults:
    case GpuBytes:
    case Parent:
    case Started:
    case NetTotal:
    case Priority:
        return true;
    default:
        return false;
    }
}
double Row::value(Field id) const {
    switch (id) {
    case Pid:
        return service ? service->pid : process ? process->pid : 0;
    case CPU:
        return cpu;
    case Memory:
        return double(memory);
    case Disk:
        return disk;
    case Network:
        return net;
    case GPU:
        return gpu;
    case GpuBytes:
        return double(gpuBytes);
    case SessionId:
        return session ? session->id : process ? process->session : 0;
    case NetTotal:
        return usage && usage->netKnown ? double(usage->netBytes) : -1.;
    case CpuTime:
        return double(usage ? usage->cpuTicks : process ? process->cpuTicks : 0);
    case Read:
        return double(usage ? usage->readBytes : process ? process->readBytes : 0);
    case Written:
        return double(usage ? usage->writeBytes : process ? process->writeBytes : 0);
    default:
        break;
    }
    if (!process) return -1;
    const auto& p = *process;
    switch (id) {
    case Parent:
        return p.parent;
    case Threads:
        return p.threads;
    case Handles:
        return p.handles;
    case Working:
        return double(p.workingSet);
    case Peak:
        return double(p.peakWorkingSet);
    case Commit:
        return double(p.privateBytes);
    case PageFaults:
        return double(p.faults);
    case Started:
        return double(p.created);
    case Priority:
        for (int i = 0; i < 6; i++)
            if (p.priority == priorities[i]) return 6 - i;
        break;
    default:
        break;
    }
    return -1;
}
Table::Table() {
    layouts[Processes].columns = {{Name, L"名称", 314},
                                  {Status, L"状态", 90},
                                  {Pid, L"PID", 62},
                                  {CPU, L"CPU", 84},
                                  {Memory, L"内存", 118},
                                  {Disk, L"磁盘", 98},
                                  {Network, L"网络", 88},
                                  {GPU, L"GPU", 70},
                                  {Engine, L"GPU 引擎", 158, false},
                                  {Company, L"发布者", 190, false},
                                  {Image, L"进程名称", 166, false},
                                  {Path, L"映像路径名称", 390, false},
                                  {User, L"用户名", 140, false},
                                  {GpuBytes, L"GPU 内存", 115, false}};
    layouts[Details].columns = {{Name, L"名称", 218},
                                {Pid, L"PID", 72},
                                {Status, L"状态", 86},
                                {User, L"用户名", 120},
                                {CPU, L"CPU", 68},
                                {Memory, L"内存 (活动的专用工作集)", 177},
                                {Architecture, L"体系结构", 85},
                                {Description, L"描述", 270},
                                {Priority, L"基本优先级", 103, false},
                                {Parent, L"父 PID", 77, false},
                                {Started, L"启动时间", 184, false},
                                {CpuTime, L"CPU 时间", 115, false},
                                {Threads, L"线程", 75, false},
                                {Handles, L"句柄", 79, false},
                                {SessionId, L"会话 ID", 90, false},
                                {Working, L"工作集 (内存)", 130, false},
                                {Peak, L"峰值工作集", 114, false},
                                {Commit, L"提交大小", 122, false},
                                {PageFaults, L"页面错误", 116, false},
                                {Read, L"I/O 读取字节", 144, false},
                                {Written, L"I/O 写入字节", 144, false},
                                {Elevated, L"已提升", 90, false},
                                {GPU, L"GPU", 74, false},
                                {Engine, L"GPU 引擎", 151, false},
                                {GpuBytes, L"GPU 内存", 121, false},
                                {Path, L"映像路径名称", 437, false},
                                {Company, L"发布者", 190, false}};
    layouts[History].columns = {{Name, L"名称", 292},        {CpuTime, L"CPU 时间", 125},
                                {NetTotal, L"网络", 112},    {Read, L"I/O 读取", 126},
                                {Written, L"I/O 写入", 126}, {Path, L"映像路径名称", 430, false}};
    layouts[Startups].columns = {{Name, L"名称", 272},
                                 {Company, L"发布者", 243},
                                 {Status, L"状态", 120},
                                 {Impact, L"启动影响", 120},
                                 {Path, L"映像路径名称", 400, false}};
    layouts[Users].columns = {{Name, L"用户", 234},           {SessionId, L"ID", 60},
                              {Status, L"状态", 100},         {CPU, L"CPU", 81},
                              {Memory, L"内存", 122},         {Disk, L"磁盘", 100},
                              {Network, L"网络", 94},         {GPU, L"GPU", 80},
                              {Station, L"会话", 100, false}, {Client, L"客户端名称", 145, false}};
    layouts[Services].columns = {{Name, L"名称", 218},
                                 {Pid, L"PID", 81},
                                 {Description, L"描述", 344},
                                 {Status, L"状态", 117},
                                 {Group, L"组", 176}};
}
static bool contains(const Str& text, const Str& query) {
    return query.empty() || StrStrIW(text.c_str(), query.c_str());
}
static bool matches(const Process& p, const Str& query) {
    return contains(p.name, query) || contains(p.exe, query) || contains(p.company, query) ||
           contains(to_wstring(p.pid), query) || contains(p.path, query) || contains(p.user, query);
}
static Row task(const Process& p, bool details = false) {
    Row row;
    row.process = &p;
    row.key = processKey(p);
    row.name = details ? p.exe : p.name;
    row.status = state(p);
    if (details && row.status.empty()) row.status = L"正在运行";
    row.add(p);
    return row;
}
void Table::append(std::vector<Row>& items, const Str& group) {
    if (items.empty()) return;
    const auto column = layout().sort;
    const bool desc = layout().descending;
    if (!group.empty()) {
        Row section;
        section.kind = Section;
        section.name = group;
        section.count = int(items.size());
        rows.push_back(std::move(section));
    }
    auto less = [&](const Row& a, const Row& b) {
        int c;
        if (numeric(column)) {
            auto av = a.value(column), bv = b.value(column);
            if ((av < 0) != (bv < 0)) return av >= 0;
            c = (av > bv) - (av < bv);
        } else if (column == Name)
            c = _wcsicmp(a.name.c_str(), b.name.c_str());
        else
            c = _wcsicmp(a.cell(column).c_str(), b.cell(column).c_str());
        if (!c) return a.key < b.key;
        return desc ? c > 0 : c < 0;
    };
    std::sort(items.begin(), items.end(), less);
    for (auto& item : items) {
        item.expanded = item.count && expanded.contains(item.key);
        if (!item.expanded) {
            rows.push_back(std::move(item));
            continue;
        }
        std::vector<Row> sub;
        for (auto p : item.members) {
            auto child = task(*p);
            child.indent = 1;
            child.key = item.key + L":" + child.key;
            sub.push_back(std::move(child));
        }
        rows.push_back(std::move(item));
        std::sort(sub.begin(), sub.end(), less);
        for (auto& child : sub)
            rows.push_back(std::move(child));
    }
}
void Table::tasks() {
    if (!frame.snapshot) return;
    const auto& s = *frame.snapshot;
    if (!s.error.empty()) empty = s.error;
    std::vector<Row> groups[3];
    std::unordered_map<DWORD, const Process*> ids;
    std::unordered_map<DWORD, std::pair<int, size_t>> roots;
    for (auto& p : s.processes)
        ids[p.pid] = &p;
    for (auto& p : s.processes) {
        if (!matches(p, filter)) continue;
        if (page == Details || !grouped || !filter.empty()) {
            groups[0].push_back(task(p, page == Details));
            continue;
        }
        auto root = &p;
        // Only aggregate related instances. Never group unrelated programs by description.
        while (root->parent) {
            auto it = ids.find(root->parent);
            if (it == ids.end() || it->second->created >= root->created || it->second->session != p.session ||
                p.path.empty() || _wcsicmp(p.path.c_str(), it->second->path.c_str()))
                break;
            root = it->second;
        }
        if (!roots.contains(root->pid)) {
            int group = root->window ? 0 : root->system ? 2 : 1;
            roots[root->pid] = {group, groups[group].size()};
            auto r = task(*root);
            groups[group].push_back(std::move(r));
        }
        auto [g, i] = roots.at(root->pid);
        auto& r = groups[g][i];
        if (&p != root) {
            r.add(p);
            r.count = int(r.members.size());
            if (p.hung || (r.status.empty() && p.eco)) r.status = state(p);
        }
    }
    if (page == Details || !grouped || !filter.empty())
        append(groups[0]);
    else if (resource(layout().sort)) {
        // Sorting a resource column should expose the busiest app, even when
        // it is a background process. Keep expandable app families intact.
        for (auto index : {1, 2})
            for (auto& r : groups[index])
                groups[0].push_back(std::move(r));
        append(groups[0]);
    } else {
        append(groups[0], L"应用");
        append(groups[1], L"后台进程");
        append(groups[2], L"Windows 进程");
    }
}
void Table::users() {
    if (!frame.catalog) return;
    std::vector<Row> items;
    for (auto& session : frame.catalog->sessions) {
        Row r;
        r.kind = UserSession;
        r.session = &session;
        r.name = session.user;
        r.key = L"u/" + to_wstring(session.id) + L"/" + r.name;
        r.status = session.state;
        bool all = contains(session.user, filter) || contains(session.station, filter);
        if (frame.snapshot)
            for (auto& p : frame.snapshot->processes) {
                if (p.session == session.id && !p.system && (all || matches(p, filter))) r.add(p);
            }
        if (!all && r.members.empty()) continue;
        r.count = int(r.members.size());
        items.push_back(std::move(r));
    }
    if (!frame.catalog->sessionError.empty()) empty = frame.catalog->sessionError;
    append(items);
}
void Table::rebuild() {
    rows.clear();
    empty = filter.empty() ? L"" : L"找不到匹配项";
    std::vector<Row> items;
    if (page == Processes || page == Details) tasks();
    if (page == Users) users();
    if (page == Services && frame.catalog) {
        if (!frame.catalog->serviceError.empty()) empty = frame.catalog->serviceError;
        for (auto& s : frame.catalog->services) {
            if (filter.starts_with(L"PID: ")) {
                if (filter.substr(5) != to_wstring(s.pid)) continue;
            } else if (!contains(s.name, filter) && !contains(s.display, filter) && !contains(s.group, filter) &&
                       !contains(to_wstring(s.pid), filter))
                continue;
            Row r;
            r.kind = ServiceItem;
            r.service = &s;
            r.key = s.name;
            r.name = s.name;
            r.status = serviceState(s.state);
            items.push_back(std::move(r));
        }
    }
    if (page == Startups && frame.catalog) {
        if (!frame.catalog->startupError.empty()) empty = frame.catalog->startupError;
        for (auto& app : frame.catalog->startup) {
            if (!contains(app.name, filter) && !contains(app.publisher, filter) && !contains(app.path, filter))
                continue;
            Row r;
            r.kind = StartupItem;
            r.startup = &app;
            r.key = app.key;
            r.name = app.name;
            r.status = app.enabled ? L"已启用" : L"已禁用";
            items.push_back(std::move(r));
        }
    }
    if (page == History && frame.usage) {
        for (auto& item : *frame.usage) {
            if (!allHistory && !(item.cpuTicks || item.netBytes || item.readBytes || item.writeBytes)) continue;
            if (!contains(item.name, filter) && !contains(item.path, filter)) continue;
            Row r;
            r.kind = UsageItem;
            r.usage = &item;
            r.key = item.key;
            r.name = item.name;
            items.push_back(std::move(r));
        }
    }
    append(items);
    if (hasResources(page) && frame.snapshot && (percentages[0] || percentages[1] || percentages[2])) {
        // Memory is a fraction of physical memory. Transfer shares use the
        // unfiltered process totals; expanding a group must not count it twice.
        const auto& s = *frame.snapshot;
        double disk = 0, net = 0;
        for (auto& p : s.processes) {
            disk += std::max(0., p.disk);
            net += std::max(0., p.net);
        }
        for (auto& row : rows) {
            if (percentages[0]) row.denominators[0] = s.totalMemory ? double(s.totalMemory) : -1;
            if (percentages[1]) row.denominators[1] = disk > 0 ? disk : 1;
            if (percentages[2]) row.denominators[2] = net > 0 ? net : 1;
        }
    }
    if (index() < 0) layout().selection.clear();
}
int Table::index() const {
    auto& key = layouts[page].selection;
    if (!key.empty())
        for (int i = 0; i < int(rows.size()); ++i)
            if (rows[i].key == key) return i;
    return -1;
}
Row* Table::selected() {
    int i = index();
    return i < 0 ? nullptr : &rows[i];
}
void Table::select(int i) {
    layout().selection = i >= 0 && i < int(rows.size()) ? rows[i].key : Str{};
}
void Table::order(Field id) {
    auto& l = layout();
    l.descending = l.sort == id ? !l.descending : numeric(id) && id != Pid;
    l.sort = id;
    l.scroll = 0;
    rebuild();
}
void Table::toggle(const Str& key) {
    if (!expanded.erase(key)) expanded.insert(key);
    rebuild();
}
void Table::expandAll(bool open) {
    for (auto& r : rows)
        if (r.count && r.kind != Section) {
            if (open)
                expanded.insert(r.key);
            else
                expanded.erase(r.key);
        }
    rebuild();
}
std::vector<Target> descendants(const Snapshot& s, const Process& p) {
    std::vector<Target> out{{p.pid, p.created}};
    for (size_t i = 0; i < out.size(); ++i)
        for (auto& c : s.processes)
            if (c.parent == out[i].pid && c.created > out[i].created) out.push_back({c.pid, c.created});
    std::reverse(out.begin(), out.end());
    out.pop_back();
    return out;
}
} // namespace tmgr
