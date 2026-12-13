#pragma once
#include "model.h"
#include <condition_variable>
#include <thread>
#include <mutex>
#include <chrono>

namespace tmgr {
enum Page {
    Processes,
    Performance,
    History,
    Startups,
    Users,
    Details,
    Services,
    Registry,
    Settings,
    PageCount
};
inline constexpr const wchar_t* titles[] = {L"进程", L"性能",     L"应用历史记录", L"启动应用", L"用户",
                                            L"详细信息", L"服务", L"注册表",       L"设置"};
inline constexpr int rates[] = {500, 1000, 4000, 0};
inline constexpr const wchar_t* ratesText[] = {L"高", L"正常", L"低", L"已暂停"};
inline constexpr UINT DataReady = WM_APP + 1, JobDone = WM_APP + 2;
struct Frame {
    std::shared_ptr<const Snapshot> snapshot;
    std::shared_ptr<const Hardware> hardware;
    std::shared_ptr<const Catalog> catalog;
    std::shared_ptr<const std::vector<AppUsage>> usage;
    Str since;
};
class UsageTracker {
    std::unordered_map<Str, AppUsage> apps;
    struct Prior {
        U64 created, cpu, read, write;
    };
    std::unordered_map<DWORD, Prior> previous;
    U64 last{}, startTime{};
    DWORD session{};

  public:
    Str since;
    UsageTracker();
    void record(const Snapshot&);
    std::shared_ptr<std::vector<AppUsage>> get() const;
};
class Monitor {
    std::mutex lock;
    std::condition_variable wake;
    Frame latest;
    HWND window{};
    bool stopping{}, requested{}, published{}, clear{}, hidden{};
    Page page = Processes;
    int rate = 1;
    unsigned catalogGeneration{}, generation{};
    std::thread samples, inventories;
    void publish();
    void sampleLoop();
    void catalogLoop();

  public:
    void start(HWND, Page, int);
    void stop();
    void configure(Page, int, bool minimized = false);
    void refresh(bool clearUsage = false);
    Frame take();
    ~Monitor();
};
} // namespace tmgr
