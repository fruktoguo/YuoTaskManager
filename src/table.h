#pragma once
#include "monitor.h"
#include <unordered_set>
#include <array>

namespace tmgr {
enum Field {
    Name,
    Status,
    Pid,
    CPU,
    Memory,
    Disk,
    Network,
    GPU,
    Engine,
    Company,
    Description,
    User,
    Architecture,
    Path,
    SessionId,
    Priority,
    Threads,
    Handles,
    Working,
    Peak,
    Commit,
    CpuTime,
    Read,
    Written,
    PageFaults,
    Elevated,
    GpuBytes,
    Parent,
    Started,
    Group,
    Impact,
    NetTotal,
    Client,
    Station,
    Image,
    FieldCount
};
struct Column {
    Field id;
    const wchar_t* label;
    int width;
    bool visible = true;
};
struct Layout {
    std::vector<Column> columns;
    Field sort = Name;
    bool descending = false;
    int scroll{}, x{};
    Str selection;
};
enum Kind {
    Section,
    Task,
    UserSession,
    ServiceItem,
    StartupItem,
    UsageItem
};
struct Row {
    Kind kind = Task;
    Str key, name, status;
    const Process* process{};
    const Session* session{};
    const Service* service{};
    const Startup* startup{};
    const AppUsage* usage{};
    double cpu = -1, disk = -1, net = -1, gpu = -1;
    U64 memory{}, gpuBytes{};
    std::array<double, 3> denominators{};
    int count = 0, indent = 0;
    bool expanded = false;
    std::vector<const Process*> members;
    void add(const Process& p);
    Str cell(Field id) const;
    double value(Field id) const;
    Str path() const;
    HICON icon() const;
};
struct Table {
    std::array<Layout, PageCount> layouts;
    Page page = Processes;
    Frame frame;
    std::vector<Row> rows;
    Str filter, empty;
    bool grouped = true, allHistory = false;
    std::array<bool, 3> percentages{};
    std::unordered_set<Str> expanded;
    Layout& layout() { return layouts[page]; }
    Table();
    void rebuild();
    void order(Field id);
    void select(int i);
    int index() const;
    Row* selected();
    void toggle(const Str& key);
    void expandAll(bool open);
    void append(std::vector<Row>& items, const Str& group = {});
    void tasks();
    void users();
};
Str amount(double value, int decimals = 1);
Str priorityName(DWORD value);
Str processKey(const Process& p);
std::vector<Target> descendants(const Snapshot& s, const Process& p);
inline bool hasResources(Page page) {
    return page == Processes || page == Users;
}
inline bool resource(Field f) {
    return f >= CPU && f <= GPU;
}
inline constexpr DWORD priorities[] = {REALTIME_PRIORITY_CLASS,     HIGH_PRIORITY_CLASS,
                                       ABOVE_NORMAL_PRIORITY_CLASS, NORMAL_PRIORITY_CLASS,
                                       BELOW_NORMAL_PRIORITY_CLASS, IDLE_PRIORITY_CLASS};
} // namespace tmgr
