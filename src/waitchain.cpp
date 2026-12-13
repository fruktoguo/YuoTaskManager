#include "model.h"
#include <wct.h>
#include <bit>
#include <unordered_set>

#pragma comment(lib, "Advapi32.lib")

namespace tmgr {
namespace {
using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;
using WctSession = std::unique_ptr<void, decltype(&CloseThreadWaitChainSession)>;
using std::to_wstring;

constexpr size_t maxThreads = 256;
constexpr size_t maxLines = 6;
constexpr DWORD maxShownNodes = 7;
constexpr ULONGLONG scanBudgetMs = 1500;

DWORD failure() {
    const DWORD error = GetLastError();
    return error ? error : ERROR_GEN_FAILURE;
}

DWORD live(HANDLE handle) {
    const DWORD status = WaitForSingleObject(handle, 0);
    if (status == WAIT_TIMEOUT) return ERROR_SUCCESS;
    return status == WAIT_OBJECT_0 ? ERROR_NOT_FOUND : failure();
}

DWORD checkProcess(HANDLE handle, const Process& p) {
    if (GetProcessId(handle) != p.pid) return ERROR_NOT_FOUND;
    FILETIME created{}, exit{}, kernel{}, user{};
    if (!GetProcessTimes(handle, &created, &exit, &kernel, &user)) return failure();
    if (std::bit_cast<U64>(created) != p.created) return ERROR_NOT_FOUND;
    return live(handle);
}

DWORD checkThread(HANDLE handle, DWORD tid, const Process& p, U64 cutoff, U64& birth) {
    if (GetThreadId(handle) != tid || GetProcessIdOfThread(handle) != p.pid) return ERROR_NOT_FOUND;
    FILETIME created{}, exit{}, kernel{}, user{};
    if (!GetThreadTimes(handle, &created, &exit, &kernel, &user)) return failure();
    const U64 time = std::bit_cast<U64>(created);
    if (time < p.created || time > cutoff || (birth && time != birth)) return ERROR_NOT_FOUND;
    birth = time;
    return live(handle);
}

// WCT returns numeric IDs for other nodes. Never attach a recycled ID to a chain.
bool verifyOwner(const Snapshot& snap, const Process& selected, DWORD pid, DWORD tid, U64 cutoff) {
    if (!pid || !tid) return false;
    const Process* owner = &selected;
    Handle process(nullptr, CloseHandle);
    if (pid != selected.pid) {
        auto it = std::find_if(snap.processes.begin(), snap.processes.end(),
                               [pid](const Process& p) { return p.pid == pid; });
        if (it == snap.processes.end() || !it->created) return false;
        owner = &*it;
        process.reset(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid));
        if (!process || checkProcess(process.get(), *owner)) return false;
    }
    Handle thread(OpenThread(THREAD_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, tid), CloseHandle);
    U64 birth{};
    return thread && !checkThread(thread.get(), tid, *owner, cutoff, birth);
}

const wchar_t* objectLabel(WCT_OBJECT_TYPE type) {
    switch (type) {
    case WctCriticalSectionType: return L"临界区";
    case WctSendMessageType: return L"窗口消息";
    case WctMutexType: return L"互斥体";
    case WctAlpcType: return L"ALPC 调用";
    case WctComType: return L"COM 调用";
    case WctComActivationType: return L"COM 激活";
    case WctThreadWaitType: return L"等待线程结束";
    case WctProcessWaitType: return L"等待进程结束";
    case WctSocketIoType: return L"套接字 I/O";
    case WctSmbIoType: return L"SMB I/O";
    default: return L"未知等待对象";
    }
}

struct Report {
    size_t inspected{}, partial{}, skipped{}, waiting{}, cycles{};
    DWORD error{};
    std::vector<Str> lines;

    void skip(DWORD code) {
        ++skipped;
        if (!error || code == ERROR_ACCESS_DENIED) error = code;
    }

    void record(const Snapshot& snap, const Process& p, U64 cutoff,
                const WAITCHAIN_NODE_INFO* nodes, DWORD count, BOOL cycle, bool incomplete) {
        ++inspected;
        if (count == 1 || nodes[0].ObjectStatus != WctStatusBlocked) {
            if (incomplete || nodes[0].ObjectStatus != WctStatusRunning || count != 1) ++partial;
            return;
        }
        ++waiting;
        Str line = L"线程 " + to_wstring(nodes[0].ThreadObject.ThreadId);
        // Read only the type and status of synchronization objects, never their names.
        for (DWORD i = 1; i < count; ++i) {
            const auto& node = nodes[i];
            if (node.ObjectStatus == WctStatusNoAccess || node.ObjectStatus == WctStatusError ||
                node.ObjectStatus == WctStatusUnknown || node.ObjectType == WctUnknownType ||
                (node.ObjectType == WctThreadType) != (i % 2 == 0)) {
                incomplete = true;
                break;
            }
            if (node.ObjectType == WctThreadType) {
                const auto& t = node.ThreadObject;
                if ((node.ObjectStatus != WctStatusRunning && node.ObjectStatus != WctStatusBlocked) ||
                    !verifyOwner(snap, p, t.ProcessId, t.ThreadId, cutoff)) {
                    incomplete = true;
                    break;
                }
                if (i < maxShownNodes) {
                    line += L" → ";
                    if (t.ProcessId != p.pid) line += L"PID " + to_wstring(t.ProcessId) + L" 的";
                    line += L"线程 " + to_wstring(t.ThreadId);
                }
            } else if (i < maxShownNodes) {
                line += L" → ";
                line += objectLabel(node.ObjectType);
            }
        }
        if (count > maxShownNodes) line += L" …";
        if (incomplete) {
            ++partial;
            line += L"（后续信息不完整）";
        }
        if (cycle && !incomplete && count >= 3) {
            ++cycles;
            if (cycles <= maxLines) {
                if (lines.size() == maxLines) lines.pop_back();
                lines.insert(lines.begin(), L"[循环等待] " + line);
            }
        } else if (lines.size() < maxLines) {
            lines.push_back(std::move(line));
        }
    }
};

void inspect(HWCT session, const Snapshot& snap, const Process& p, DWORD tid, U64 cutoff, Report& report) {
    Handle thread(OpenThread(THREAD_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, tid), CloseHandle);
    if (!thread) return report.skip(failure());
    U64 birth{};
    if (DWORD error = checkThread(thread.get(), tid, p, cutoff, birth)) return report.skip(error);

    WAITCHAIN_NODE_INFO nodes[WCT_MAX_NODE_COUNT]{};
    DWORD count = WCT_MAX_NODE_COUNT;
    BOOL cycle = FALSE;
    constexpr DWORD flags = WCT_OUT_OF_PROC_FLAG | WCT_OUT_OF_PROC_CS_FLAG;
    const BOOL ok = GetThreadWaitChain(session, 0, flags, tid, &count, nodes, &cycle);
    const DWORD error = ok ? ERROR_SUCCESS : failure();
    if (DWORD changed = checkThread(thread.get(), tid, p, cutoff, birth)) return report.skip(changed);
    if (!ok && error != ERROR_MORE_DATA && error != ERROR_TOO_MANY_THREADS) return report.skip(error);
    if (!count || nodes[0].ObjectType != WctThreadType || nodes[0].ThreadObject.ThreadId != tid ||
        nodes[0].ThreadObject.ProcessId != p.pid) return report.skip(ERROR_NOT_FOUND);
    if (nodes[0].ObjectStatus == WctStatusNoAccess) return report.skip(ERROR_ACCESS_DENIED);
    if (nodes[0].ObjectStatus != WctStatusRunning && nodes[0].ObjectStatus != WctStatusBlocked)
        return report.skip(ERROR_INVALID_DATA);
    report.record(snap, p, cutoff, nodes, std::min<DWORD>(count, WCT_MAX_NODE_COUNT), cycle,
                  !ok || count > WCT_MAX_NODE_COUNT);
}
} // namespace

Result waitChain(const Process& p, const Snapshot& snap) {
    if (!p.pid || !p.created || !snap.tick)
        return {ERROR_INVALID_DATA, L"缺少进程身份或快照时间，请刷新列表后重试。"};
    const auto row = std::find_if(snap.processes.begin(), snap.processes.end(),
                                  [&](const Process& item) { return item.pid == p.pid; });
    if (row == snap.processes.end() || row->created != p.created)
        return {ERROR_NOT_FOUND, L"所选进程与快照不匹配，请刷新列表后重试。"};
    Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, p.pid), CloseHandle);
    if (!process) {
        const DWORD error = failure();
        if (error == ERROR_INVALID_PARAMETER) return {ERROR_NOT_FOUND, L"所选进程已退出。"};
        return {error, L"无法打开所选进程以分析等待链。"};
    }
    if (DWORD error = checkProcess(process.get(), p))
        return {error, L"无法确认进程身份，进程可能已退出或 PID 已被重用。"};

    // threadOwners stores only (TID, PID). Estimate a conservative creation-time
    // ceiling from the pre-capture tick, excluding the timer's coarse boundary.
    FILETIME now{};
    GetSystemTimePreciseAsFileTime(&now);
    const auto start = GetTickCount64();
    const U64 utc = std::bit_cast<U64>(now);
    if (snap.tick > start || start - snap.tick >= utc / 10000 - 16)
        return {ERROR_INVALID_DATA, L"快照时间无效，请刷新列表。"};
    const U64 cutoff = utc - (start - snap.tick + 16) * 10000;
    WctSession session(OpenThreadWaitChainSession(0, nullptr), CloseThreadWaitChainSession);
    if (!session) return {failure(), L"无法初始化 Windows 等待链分析。"};

    Report report;
    std::unordered_set<DWORD> seen;
    size_t omitted = 0;
    for (const auto& [tid, pid] : snap.threadOwners) {
        if (pid != p.pid || !tid || seen.contains(tid)) continue;
        // The synchronous WCT call itself cannot be cancelled. Bound work between calls.
        if (seen.size() >= maxThreads || GetTickCount64() - start >= scanBudgetMs) {
            ++omitted;
            continue;
        }
        seen.insert(tid);
        if (tid == GetCurrentThreadId()) { report.skip(ERROR_BUSY); continue; }
        inspect(session.get(), snap, p, tid, cutoff, report);
    }
    if (DWORD error = checkProcess(process.get(), p))
        return {error, L"分析期间所选进程已退出或身份发生变化，请刷新列表。"};
    if (!report.inspected) {
        if (!report.error && omitted) return {ERROR_TIMEOUT, L"等待链查询超时，请重试。"};
        if (!report.error) return {ERROR_NOT_FOUND, L"快照中没有可分析的线程，请刷新列表。"};
        if (report.error == ERROR_ACCESS_DENIED) return {report.error, L"当前权限无法读取所选进程的等待链。"};
        if (report.error == ERROR_NOT_SUPPORTED) return {report.error, L"系统不支持等待链分析。"};
        return {report.error, L"未能核实线程或读取等待链。线程可能已退出或被重用，请刷新列表。"};
    }

    Str text = L"进程 " + to_wstring(p.pid) + L"，已分析 " + to_wstring(report.inspected) + L" 个线程。";
    if (report.waiting) text += L"其中 " + to_wstring(report.waiting) + L" 个线程有可追踪的等待。";
    else text += L"本次未观察到可追踪的等待关系。";
    if (report.cycles) text += L"\n系统在 " + to_wstring(report.cycles) + L" 条等待链中检测到循环，可能存在死锁。";
    for (const auto& line : report.lines) text += L"\n" + line;
    if (report.waiting > report.lines.size()) text += L"\n另有 " + to_wstring(report.waiting - report.lines.size()) + L" 条等待链未展开。";
    if (report.partial) text += L"\n有 " + to_wstring(report.partial) + L" 个线程的等待信息不完整。";
    if (report.skipped) text += L"\n已跳过 " + to_wstring(report.skipped) + L" 个无法核实或读取的线程。";
    if (omitted) text += L"\n达到分析上限，另有 " + to_wstring(omitted) + L" 个线程未检查。";
    text += L"\n\n结果仅反映查询时的状态。正常运行也可能需要等待，部分等待类型无法由系统追踪。";
    return {0, std::move(text)};
}
} // namespace tmgr
