#pragma once
#include "model.h"
#include <evntrace.h>
#include <evntcons.h>
#include <mutex>
#include <thread>

namespace tmgr {
// Realtime-only SystemTraceProvider ETW consumer for per-process physical disk & TCP/UDP traffic.
// Never writes trace files, never stores endpoints, and only manages its own named session
// (cleaning up orphaned sessions left behind after an abrupt exit or legacy rename).
class Traffic {
    struct Properties {
        EVENT_TRACE_PROPERTIES p{};
        wchar_t logger[96]{}, file[1024]{};
    } props;
    static constexpr const wchar_t* sessionName = L"YuoTaskManager.ResourceCounters";
    static constexpr const wchar_t* legacySessionName = L"Vibe.TaskManager.ResourceCounters";
    CONTROLTRACE_ID session{};
    PROCESSTRACE_HANDLE input = INVALID_PROCESSTRACE_HANDLE;
    std::thread consumer;
    std::mutex lock;
    std::unordered_map<DWORD, U64> network, diskByTid, diskByPid;
    U64 last{};
    ULONG startError{};

    static void stopNamedSession(const wchar_t* targetName) {
        Properties stopProps{};
        stopProps.p.Wnode.BufferSize = sizeof(stopProps);
        stopProps.p.LoggerNameOffset = offsetof(Properties, logger);
        ControlTraceW(0, targetName, &stopProps.p, EVENT_TRACE_CONTROL_STOP);
    }

    static void WINAPI event(EVENT_RECORD* record) {
        const auto& hdr = record->EventHeader;
        const auto op = hdr.EventDescriptor.Opcode;
        if (op != 10 && op != 11 && op != 26 && op != 27) return;
        constexpr GUID tcp{0x9a280ac0, 0xc8e0, 0x11d1, {0x84, 0xe2, 0x00, 0xc0, 0x4f, 0xb9, 0x98, 0xa2}};
        constexpr GUID udp{0xbf3a50c5, 0xa9c9, 0x4988, {0xa0, 0x05, 0x2d, 0xf0, 0xb7, 0xc8, 0x0f, 0x80}};
        constexpr GUID io{0x3d6fa8d4, 0xfe05, 0x11d0, {0x9d, 0xda, 0x00, 0xc0, 0x4f, 0xd7, 0xba, 0x7c}};
        auto& self = *static_cast<Traffic*>(record->UserContext);
        auto data = static_cast<const BYTE*>(record->UserData);
        if (!data) return;
        auto field = [&](size_t at) {
            DWORD value = 0;
            memcpy(&value, data + at, 4);
            return value;
        };
        if (hdr.ProviderId == tcp || hdr.ProviderId == udp) {
            // TcpIp / UdpIp V2 & V3 TypeGroup1 (IPv4 op 10/11) & TypeGroup2 (IPv6 op 26/27):
            // offset 0 = PID (uint32), offset 4 = size in bytes (uint32).
            if (record->UserDataLength < 8 || hdr.EventDescriptor.Version < 2) return;
            std::lock_guard guard(self.lock);
            self.network[field(0)] += field(4);
        } else if (hdr.ProviderId == io && op < 12 && hdr.EventDescriptor.Version >= 2) {
            // DiskIo TypeGroup1 (Read=10, Write=11):
            // offset 8 = TransferSize (uint32), offset 48 (64-bit) / 40 (32-bit) = IssuingThreadId (uint32).
            const size_t pos = (hdr.Flags & EVENT_HEADER_FLAG_32_BIT_HEADER) ? 40 : 48;
            if (record->UserDataLength < pos + 4) return;
            const DWORD tid = field(pos);
            const U64 bytes = field(8);
            std::lock_guard guard(self.lock);
            if (tid)
                self.diskByTid[tid] += bytes;
            else if (hdr.ProcessId && hdr.ProcessId != 0xFFFFFFFFu)
                self.diskByPid[hdr.ProcessId] += bytes;
        }
    }

    void initProps() {
        props = {};
        auto& p = props.p;
        p.Wnode.BufferSize = sizeof(props);
        p.Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        p.Wnode.ClientContext = 1;
        p.Wnode.Guid = {0x6e3a8f12, 0x4b91, 0x4e7c, {0xa8, 0x2d, 0x7c, 0x91, 0x05, 0x44, 0xb2, 0xe9}};
        p.BufferSize = 64;
        p.LogFileMode = EVENT_TRACE_REAL_TIME_MODE | EVENT_TRACE_SYSTEM_LOGGER_MODE;
        p.FlushTimer = 1;
        p.EnableFlags = EVENT_TRACE_FLAG_NETWORK_TCPIP | EVENT_TRACE_FLAG_DISK_IO;
        p.LoggerNameOffset = offsetof(Properties, logger);
    }

  public:
    Traffic() { start(); }
    ~Traffic() { stop(); }

    bool active() const { return session != 0; }
    ULONG lastError() const { return startError; }

    bool start() {
        if (session) return true;
        // Clean up any legacy Vibe.TaskManager.ResourceCounters session left behind before rename.
        stopNamedSession(legacySessionName);

        initProps();
        ULONG err = StartTraceW(&session, sessionName, &props.p);
        if (err == ERROR_ALREADY_EXISTS) {
            // Reclaim our own orphaned session left behind after a crash or forced termination.
            stopNamedSession(sessionName);
            Sleep(40);
            initProps();
            err = StartTraceW(&session, sessionName, &props.p);
        }
        startError = err;
        if (err != ERROR_SUCCESS) {
            session = 0;
            return false;
        }

        EVENT_TRACE_LOGFILEW trace{};
        trace.LoggerName = const_cast<LPWSTR>(sessionName);
        trace.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD;
        trace.Context = this;
        trace.EventRecordCallback = event;
        input = OpenTraceW(&trace);
        if (input == INVALID_PROCESSTRACE_HANDLE) {
            startError = GetLastError();
            stop();
            return false;
        }
        try {
            consumer = std::thread([this] { ProcessTrace(&input, 1, nullptr, nullptr); });
        } catch (...) {
            startError = ERROR_OUTOFMEMORY;
            stop();
            return false;
        }
        return true;
    }

    void stop() {
        if (session) {
            stopNamedSession(sessionName);
            session = 0;
        }
        if (input != INVALID_PROCESSTRACE_HANDLE) CloseTrace(input);
        if (consumer.joinable()) consumer.join();
        input = INVALID_PROCESSTRACE_HANDLE;
    }
    void merge(Snapshot& s);
};
} // namespace tmgr
