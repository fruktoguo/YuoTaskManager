#pragma once
#include "model.h"
#include <evntrace.h>
#include <evntcons.h>
#include <mutex>
#include <thread>

namespace tmgr {
// Realtime only. Do not write trace files, store endpoints, change ETW permissions,
// attach to another logger, or stop an existing session if our name is taken.
class Traffic {
    struct Properties {
        EVENT_TRACE_PROPERTIES p{};
        wchar_t logger[96]{}, file[1024]{};
    } props;
    wchar_t name[96] = L"Vibe.TaskManager.ResourceCounters";
    CONTROLTRACE_ID session{};
    PROCESSTRACE_HANDLE input = INVALID_PROCESSTRACE_HANDLE;
    std::thread consumer;
    std::mutex lock;
    std::unordered_map<DWORD, U64> network, disk;
    U64 last{};
    static void WINAPI event(EVENT_RECORD* record) {
        const auto& hdr = record->EventHeader;
        const auto op = hdr.EventDescriptor.Opcode;
        if (op != 10 && op != 11 && op != 26 && op != 27) return;
        constexpr GUID tcp{0x9a280ac0, 0xc8e0, 0x11d1, {0x84, 0xe2, 0x00, 0xc0, 0x4f, 0xb9, 0x98, 0xa2}};
        constexpr GUID udp{0xbf3a50c5, 0xa9c9, 0x4988, {0xa0, 0x05, 0x2d, 0xf0, 0xb7, 0xc8, 0x0f, 0x80}};
        constexpr GUID io{0x3d6fa8d4, 0xfe05, 0x11d0, {0x9d, 0xda, 0x00, 0xc0, 0x4f, 0xd7, 0xba, 0x7c}};
        auto& self = *static_cast<Traffic*>(record->UserContext);
        auto data = static_cast<const BYTE*>(record->UserData);
        auto field = [&](size_t at) {
            DWORD value;
            memcpy(&value, data + at, 4);
            return value;
        };
        if (!data) return;
        if (hdr.ProviderId == tcp || hdr.ProviderId == udp) {
            if (record->UserDataLength < 8 || hdr.EventDescriptor.Version != 2) return;
            std::lock_guard guard(self.lock);
            self.network[field(0)] += field(4);
        } else if (hdr.ProviderId == io && op < 12 && hdr.EventDescriptor.Version == 3) {
            const int pos = (hdr.Flags & EVENT_HEADER_FLAG_32_BIT_HEADER) ? 40 : 48;
            if (record->UserDataLength < pos + 4) return;
            std::lock_guard guard(self.lock);
            self.disk[field(pos)] += field(8);
        }
    }

  public:
    Traffic() {
        auto& p = props.p;
        p.Wnode.BufferSize = sizeof(props);
        p.Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        p.Wnode.ClientContext = 1;
        p.Wnode.Guid = {0x504ed006, 0x548e, 0x4c60, {0xb2, 0xca, 0x60, 0x50, 0x1a, 0x72, 0xcd, 0x8c}};
        p.LogFileMode = EVENT_TRACE_REAL_TIME_MODE | EVENT_TRACE_SYSTEM_LOGGER_MODE;
        p.FlushTimer = 1;
        p.EnableFlags = EVENT_TRACE_FLAG_NETWORK_TCPIP | EVENT_TRACE_FLAG_DISK_IO;
        p.LoggerNameOffset = offsetof(Properties, logger);
        if (StartTraceW(&session, name, &p) != ERROR_SUCCESS) {
            session = 0;
            return;
        }
        EVENT_TRACE_LOGFILEW trace{};
        trace.LoggerName = name;
        trace.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD;
        trace.Context = this;
        trace.EventRecordCallback = event;
        input = OpenTraceW(&trace);
        if (input == INVALID_PROCESSTRACE_HANDLE) {
            stop();
            return;
        }
        try {
            consumer = std::thread([this] { ProcessTrace(&input, 1, nullptr, nullptr); });
        } catch (...) {
            stop();
        }
    }
    ~Traffic() { stop(); }
    void stop() {
        if (session) ControlTraceW(session, nullptr, &props.p, EVENT_TRACE_CONTROL_STOP);
        session = 0;
        if (input != INVALID_PROCESSTRACE_HANDLE) CloseTrace(input);
        if (consumer.joinable()) consumer.join();
        input = INVALID_PROCESSTRACE_HANDLE;
    }
    void merge(Snapshot& s);
};
} // namespace tmgr
