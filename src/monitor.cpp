#include "monitor.h"
#include "traffic.h"
#include <objbase.h>
#include <bit>

namespace tmgr {
using namespace std::chrono;

void Traffic::merge(Snapshot& s) {
    if (!session) return;
    std::unordered_map<DWORD, U64> bytes, byThread, byProcess;
    {
        std::lock_guard guard(lock);
        network.swap(bytes);
        diskByTid.swap(byThread);
        diskByPid.swap(byProcess);
    }
    auto prior = last;
    last = s.tick;
    if (!prior || prior >= last) return;
    const double scale = 1000.0 / (last - prior);
    if (!byThread.empty()) {
        for (auto [tid, pid] : s.threadOwners) {
            auto it = byThread.find(tid);
            if (it != byThread.end()) byProcess[pid] += it->second;
        }
    }
    for (auto& p : s.processes) {
        if (p.cpu < 0) continue; // new or recycled PID
        auto it = bytes.find(p.pid), dt = byProcess.find(p.pid);
        p.net = it == bytes.end() ? 0 : it->second * scale;
        p.disk = dt == byProcess.end() ? 0 : dt->second * scale;
    }
}

UsageTracker::UsageTracker() {
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    startTime = std::bit_cast<U64>(now);
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t text[48];
    swprintf_s(text, L"%u/%u/%u %02u:%02u:%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    since = text;
}
void UsageTracker::record(const Snapshot& s) {
    if (!s.error.empty()) return;
    std::unordered_map<DWORD, Prior> next;
    for (auto& p : s.processes) {
        if (p.session != session || p.system || !p.created || p.exe.empty()) continue;
        const auto& key = p.path.empty() ? p.exe : p.path;
        next[p.pid] = {p.created, p.cpuTicks, p.readBytes, p.writeBytes};
        if (apps.size() >= 4096 && !apps.contains(key)) continue;
        auto& data = apps[key];
        data.key = key;
        data.path = p.path;
        data.name = p.name;
        if (p.icon) data.icon = p.icon;
        Prior base{};
        if (auto it = previous.find(p.pid); it != previous.end() && it->second.created == p.created)
            base = it->second;
        else if (p.created < startTime)
            continue;
        if (p.cpuTicks >= base.cpu) data.cpuTicks += p.cpuTicks - base.cpu;
        if (p.readBytes >= base.read) data.readBytes += p.readBytes - base.read;
        if (p.writeBytes >= base.write) data.writeBytes += p.writeBytes - base.write;
        if (last && s.tick > last && p.net >= 0) {
            data.netKnown = true;
            data.netBytes += U64(std::round(p.net * (s.tick - last) / 1000.));
        }
    }
    previous.swap(next);
    last = s.tick;
}
std::shared_ptr<std::vector<AppUsage>> UsageTracker::get() const {
    auto out = std::make_shared<std::vector<AppUsage>>();
    out->reserve(apps.size());
    for (auto& entry : apps)
        out->push_back(entry.second);
    return out;
}

void Monitor::publish() {
    if (!published && !stopping) published = !!PostMessageW(window, DataReady, 0, 0);
}
void Monitor::start(HWND hwnd, Page initial, int speed) {
    window = hwnd;
    page = initial;
    rate = speed;
    samples = std::thread([this] { sampleLoop(); });
    inventories = std::thread([this] { catalogLoop(); });
}
void Monitor::configure(Page p, int r, bool minimized) {
    std::lock_guard guard(lock);
    if (page == p && rate == r && hidden == minimized) return;
    if (page != p || rate != r || (hidden && !minimized)) ++catalogGeneration;
    if (rate != r || hidden != minimized) ++generation;
    if (p == History && page != p) requested = true;
    page = p;
    rate = r;
    hidden = minimized;
    wake.notify_all();
}
void Monitor::refresh(bool reset) {
    std::lock_guard guard(lock);
    requested = true;
    clear |= reset;
    ++catalogGeneration;
    wake.notify_all();
}
Frame Monitor::take() {
    std::lock_guard guard(lock);
    published = false;
    return latest;
}
void Monitor::sampleLoop() {
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        auto hardware = makeHardwareSource();
        auto processes = makeProcessSource();
        UsageTracker history;
        std::unique_ptr<Traffic> traffic;
        std::shared_ptr<Hardware> hw;
        bool first = true;
        std::unique_lock guard(lock);
        for (;;) {
            if (stopping) break;
            auto started = steady_clock::now();
            bool reset = clear, needHistory = page == History || first || reset;
            clear = requested = false;
            const auto current = generation;
            guard.unlock();
            if (reset) history = UsageTracker();
            auto s = std::make_shared<Snapshot>(processes->sample());
            // Publish the process list before PDH/DXGI cold initialization.
            if (first) {
                std::lock_guard hold(lock);
                latest.snapshot = std::make_shared<Snapshot>(*s);
                latest.since = history.since;
                publish();
                first = false;
            }
            if (!traffic) {
                traffic = std::make_unique<Traffic>();
            } else if (!traffic->active() && traffic->lastError() != ERROR_ACCESS_DENIED &&
                       (requested || reset || (s->tick / 5000 != (s->tick - 1000) / 5000))) {
                traffic->start();
            }
            traffic->merge(*s);
            hw = std::make_shared<Hardware>(hardware->sample(*s));
            s->disk = hw->disk;
            s->net = hw->net;
            s->gpu = hw->gpu;
            for (auto& p : s->processes) {
                auto it = hw->gpuByPid.find(p.pid);
                if (it != hw->gpuByPid.end()) {
                    p.gpu = it->second.usage;
                    p.engine = it->second.engine;
                    p.gpuMemory = it->second.bytes;
                } else if (hw->gpu >= 0 && p.cpu >= 0)
                    p.gpu = 0;
            }
            history.record(*s);
            auto usage = needHistory ? history.get() : nullptr;
            guard.lock();
            latest.snapshot = std::move(s);
            latest.hardware = hw;
            if (usage) latest.usage = std::move(usage);
            latest.since = history.since;
            publish();
            if (stopping) break;
            if (!rates[rate]) {
                guard.unlock();
                traffic.reset();
                guard.lock();
            }
            auto ready = [&] { return stopping || requested || current != generation; };
            if (!rates[rate])
                wake.wait(guard, ready);
            else
                wake.wait_until(guard, started + milliseconds(hidden ? std::max(2000, rates[rate]) : rates[rate]),
                                ready);
        }
    }
    if (SUCCEEDED(co)) CoUninitialize();
}
void Monitor::catalogLoop() {
    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    std::unique_lock guard(lock);
    while (!stopping) {
        Page target = page;
        unsigned revision = catalogGeneration;
        auto ready = [&] { return stopping || revision != catalogGeneration; };
        if (target != Startups && target != Services && target != Users) {
            wake.wait(guard, ready);
            continue;
        }
        guard.unlock();
        auto catalog =
            std::make_shared<Catalog>(readCatalog(target == Startups, target == Services, target == Users));
        guard.lock();
        if (ready()) continue;
        latest.catalog = std::move(catalog);
        publish();
        if (!rates[rate] || hidden)
            wake.wait(guard, ready);
        else
            wake.wait_for(guard, milliseconds(target == Startups ? 15000 : std::max(2000, rates[rate])), ready);
    }
    guard.unlock();
    if (SUCCEEDED(co)) CoUninitialize();
}
void Monitor::stop() {
    {
        std::lock_guard guard(lock);
        if (stopping) return;
        stopping = true;
        wake.notify_all();
    }
    if (samples.joinable()) samples.join();
    if (inventories.joinable()) inventories.join();
}
Monitor::~Monitor() {
    stop();
}
} // namespace tmgr
