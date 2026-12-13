#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <commctrl.h>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <unordered_map>
#include <algorithm>
#include <cmath>
#include <functional>

namespace tmgr {
using Str = std::wstring;
using U64 = std::uint64_t;
using Icon = std::shared_ptr<HICON__>;
inline Icon ownIcon(HICON h) {
    return Icon(h, [](HICON i) {
        if (i) DestroyIcon(i);
    });
}
struct Process {
    DWORD pid{}, parent{}, session{}, threads{}, handles{}, priority{};
    U64 created{}, cpuTicks{}, workingSet{}, privateBytes{}, peakWorkingSet{}, privateWorkingSet{};
    U64 readBytes{}, writeBytes{}, cycles{}, faults{};
    double cpu = -1, disk = -1, net = -1, gpu = -1; // % or bytes/s. Negative indicates no sample.
    U64 gpuMemory{};
    Str exe, name, path, company, user, arch, title, engine;
    HWND window{};
    Icon icon;
    bool system{}, hung{}, eco{}, suspended{}, elevated{}, critical{};
};
struct Session {
    DWORD id{};
    Str user, state, client, station;
};
struct Service {
    Str name, display, group;
    DWORD pid{}, state{}, controls{};
};
struct Startup {
    Str key, name, publisher, command, path, impact;
    Icon icon;
    bool enabled{}, canChange{};
};
struct AppUsage {
    Str key, name, path;
    Icon icon;
    U64 cpuTicks{}, readBytes{}, writeBytes{}, netBytes{};
    bool netKnown{};
};
struct Snapshot {
    ULONGLONG tick{};
    std::vector<Process> processes;
    std::vector<std::pair<DWORD, DWORD>> threadOwners;
    double cpu = -1, memory = -1, disk = -1, net = -1, gpu = -1; // system percentages
    U64 totalMemory{}, availableMemory{};
    DWORD threadCount{}, handleCount{};
    Str error;
};
struct Chart {
    Str label, unit;
    double ceiling = 100;
    std::vector<double> values, secondary; // oldest first, gap < 0
};
struct Device {
    Str key, name, model, summary;
    COLORREF color{};
    std::vector<Chart> charts;
    std::vector<std::pair<Str, Str>> stats, details;
};
struct Hardware {
    double disk = -1, net = -1, gpu = -1;
    std::vector<Device> devices;
    struct Gpu {
        double usage{};
        U64 bytes{};
        Str engine;
    };
    std::unordered_map<DWORD, Gpu> gpuByPid;
};
struct Catalog {
    std::vector<Startup> startup;
    std::vector<Service> services;
    std::vector<Session> sessions;
    Str startupError, serviceError, sessionError;
};
class ProcessSource {
  public:
    virtual ~ProcessSource() = default;
    virtual Snapshot sample() = 0;
};
std::unique_ptr<ProcessSource> makeProcessSource();
class HardwareSource {
  public:
    virtual ~HardwareSource() = default;
    virtual Hardware sample(const Snapshot& snapshot) = 0;
};
std::unique_ptr<HardwareSource> makeHardwareSource();
Catalog readCatalog(bool startup, bool services, bool sessions);
DWORD changeStartup(const Startup&, bool enable);
enum class ServiceAction {
    Start,
    Stop,
    Restart,
    Pause,
    Resume
};
DWORD controlService(const Service&, ServiceAction action);
DWORD disconnectUser(const Session&, bool logoff);

enum class Action {
    End,
    EndTree,
    Switch,
    Minimize,
    Maximize,
    Restore,
    Efficiency,
    Priority,
    Affinity,
    Location,
    Properties,
    Search,
    RestartExplorer
};
struct Target {
    DWORD pid;
    U64 created;
};
struct Result {
    DWORD error{};
    Str detail;
};
Result processAction(Action action, const Process& process, const std::vector<Target>& descendants = {},
                     DWORD_PTR value = 0);
DWORD getAffinity(const Process& process, DWORD_PTR& current, DWORD_PTR& available);
void runDialog(HWND owner);
void affinityDialog(HWND owner, const Process& process);
void showError(HWND owner, const Str& text, DWORD error);
void searchWeb(const Str& name);
void fileLocation(const Str& path);
void fileProperties(const Str& path);
} // namespace tmgr
