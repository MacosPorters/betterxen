/*
 * Xbox frame pacing on the host (ADR 0009): ID3D12Device::SetFrameIntervalX, ScheduleFrameEventX
 * and WaitFrameEventX, as the authorized GDK documentation describes them.
 *
 * On the console, display hardware signals the frame events. Here one thread emulates them
 * from the recorded frame interval: at the start of each interval it signals the VBLANK and
 * FLIP events, and IntervalOffsetInMicroseconds later the ORIGIN event, which also produces a
 * new frame pipeline token. Each signal also sets the ancillary events given to
 * ScheduleFrameEventX. Timing follows the host's Sleep granularity; no display is involved.
 */
#include "xbox_facade.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

namespace {

constexpr UINT kEventTypes = 3;                // ORIGIN, DISPLAY_VBLANK, DISPLAY_FLIP
constexpr UINT kOrigin = 0;
constexpr UINT kMaxAncillarySignals = 7;
constexpr UINT kMaxAncillaryWaits = 63;
constexpr UINT kScheduleDisableSignal = 0x1;
constexpr UINT kWaitAll = 0x1;
constexpr UINT kWaitProcessTokenOnTimeout = 0x2;
constexpr UINT kIntervalFlag60FpsPlus = 0x1;
constexpr UINT kSignaledNone = 0xFFFFFFFF;
constexpr UINT kInfinite = 0xFFFFFFFF;

struct Scheduled {
    bool active = false;
    UINT offset_us = 0;
    HANDLE ancillary[kMaxAncillarySignals] = {};
    UINT ancillary_count = 0;
};

std::mutex g_lock;
UINT g_interval_us = 0;
UINT g_period = 0;
Scheduled g_events[kEventTypes];
HANDLE g_signal[kEventTypes] = {};             // auto-reset, set at each occurrence
UINT64 g_next_token = 1;
UINT64 g_last_origin_token = 0;
bool g_thread_started = false;

/* Origin occurrences by token, for GetFrameStatisticsX (host QueryPerformanceCounter ticks). */
struct OriginRecord {
    UINT64 token = 0;
    UINT64 signal_qpc = 0;
    UINT64 wait_call_qpc = 0;
    UINT64 wait_return_qpc = 0;
};
constexpr size_t kOriginRing = 256;
OriginRecord g_origins[kOriginRing];

UINT64 qpc_now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return static_cast<UINT64>(t.QuadPart);
}

void close_ancillary(Scheduled& e) {
    for (UINT i = 0; i < e.ancillary_count; ++i) CloseHandle(e.ancillary[i]);
    e.ancillary_count = 0;
}

void signal(UINT type) {
    std::lock_guard<std::mutex> guard(g_lock);
    const Scheduled& e = g_events[type];
    if (!e.active) return;
    if (type == kOrigin) {
        g_last_origin_token = g_next_token++;
        OriginRecord& r = g_origins[g_last_origin_token % kOriginRing];
        r = {};
        r.token = g_last_origin_token;
        r.signal_qpc = qpc_now();
    }
    SetEvent(g_signal[type]);
    for (UINT i = 0; i < e.ancillary_count; ++i) SetEvent(e.ancillary[i]);
}

void pacing_thread() {
    LARGE_INTEGER frequency, start;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);
    const auto now_us = [&] {
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        return static_cast<UINT64>((t.QuadPart - start.QuadPart) * 1000000 / frequency.QuadPart);
    };
    const auto sleep_until = [&](UINT64 target_us) {
        for (UINT64 t = now_us(); t < target_us; t = now_us()) {
            const UINT64 ms = (target_us - t) / 1000;
            Sleep(ms ? static_cast<DWORD>(ms) : 0);
        }
    };
    UINT64 interval_start = 0;
    for (;;) {
        UINT interval, origin_offset;
        {
            std::lock_guard<std::mutex> guard(g_lock);
            interval = g_interval_us;
            origin_offset = g_events[kOrigin].offset_us;
        }
        signal(1);
        signal(2);
        sleep_until(interval_start + (origin_offset < interval ? origin_offset : 0));
        signal(kOrigin);
        interval_start += interval;
        sleep_until(interval_start);
    }
}

void log_pacing(const char* event, const char* fmt, UINT a, UINT b, UINT c) {
    char detail[160];
    std::snprintf(detail, sizeof(detail), fmt, a, b, c);
    bx_log_emit(BX_LOG_INFO, "d3d12_xs", event, detail);
}

} // namespace

extern "C" {

HRESULT STDMETHODCALLTYPE bx_xbox_device_set_frame_interval_x(void*, IDXGIOutput*, UINT length_us, UINT period,
                                                              UINT flags) {
    BX_D3D_TRACE("XboxDevice", "SetFrameIntervalX");
    if (length_us == 0 || period < 1 || period > 4 || (flags & ~kIntervalFlag60FpsPlus) != 0) return E_INVALIDARG;
    std::lock_guard<std::mutex> guard(g_lock);
    g_interval_us = length_us;
    g_period = period;
    log_pacing("frame_interval", "length_us=%u period=%u flags=0x%x (host timer, no display sync)", length_us, period, flags);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE bx_xbox_device_schedule_frame_event_x(void*, UINT type, UINT offset_us,
                                                                const BxXboxFrameObjectList* signals, UINT flags) {
    BX_D3D_TRACE("XboxDevice", "ScheduleFrameEventX");
    if (type >= kEventTypes || (flags & ~kScheduleDisableSignal) != 0) return E_INVALIDARG;
    if (signals && (signals->Count > kMaxAncillarySignals || (signals->Count && !signals->pObjects))) return E_INVALIDARG;
    std::lock_guard<std::mutex> guard(g_lock);
    if (g_interval_us == 0) return E_INVALIDARG;   // documented: an interval must be established first
    if (offset_us >= g_interval_us) return E_INVALIDARG;
    for (UINT i = 0; i < kEventTypes; ++i) {
        if (!g_signal[i] && !(g_signal[i] = CreateEventW(nullptr, FALSE, FALSE, nullptr))) return E_OUTOFMEMORY;
    }
    Scheduled& e = g_events[type];
    close_ancillary(e);
    e.active = !(flags & kScheduleDisableSignal);
    e.offset_us = offset_us;
    for (UINT i = 0; signals && i < signals->Count; ++i) {
        // The title may close its handle; the scheduled signal keeps its own copy.
        if (!DuplicateHandle(GetCurrentProcess(), signals->pObjects[i], GetCurrentProcess(), &e.ancillary[e.ancillary_count],
                             0, FALSE, DUPLICATE_SAME_ACCESS)) {
            close_ancillary(e);
            return E_INVALIDARG;
        }
        ++e.ancillary_count;
    }
    log_pacing("frame_event_scheduled", "type=%u offset_us=%u ancillary=%u", type, offset_us, e.ancillary_count);
    if (!g_thread_started) {
        std::thread(pacing_thread).detach();
        g_thread_started = true;
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE bx_xbox_device_wait_frame_event_x(void*, UINT type, UINT timeout_ms,
                                                            const BxXboxFrameWaitList* waits, UINT flags,
                                                            UINT64* token) {
    BX_D3D_TRACE("XboxDevice", "WaitFrameEventX");
    if (type >= kEventTypes || (flags & ~(kWaitAll | kWaitProcessTokenOnTimeout)) != 0) return E_INVALIDARG;
    if (waits && (waits->Count > kMaxAncillaryWaits || (waits->Count && !waits->pObjects))) return E_INVALIDARG;
    HANDLE handles[1 + kMaxAncillaryWaits];
    {
        std::lock_guard<std::mutex> guard(g_lock);
        if (!g_events[type].active) return E_INVALIDARG;   // documented: the event must be scheduled
        handles[0] = g_signal[type];
    }
    const UINT ancillary = waits ? waits->Count : 0;
    for (UINT i = 0; i < ancillary; ++i) handles[1 + i] = waits->pObjects[i];
    const UINT64 wait_call = qpc_now();
    const DWORD result = WaitForMultipleObjects(1 + ancillary, handles, (flags & kWaitAll) != 0,
                                                timeout_ms == kInfinite ? INFINITE : timeout_ms);
    const bool satisfied = result < WAIT_OBJECT_0 + 1 + ancillary;
    if (waits && waits->pSignaledObjectIndex) {
        *waits->pSignaledObjectIndex = satisfied && !(flags & kWaitAll) && result > WAIT_OBJECT_0
            ? result - WAIT_OBJECT_0 - 1 : kSignaledNone;
    }
    if (type == kOrigin && token && (satisfied || (flags & kWaitProcessTokenOnTimeout))) {
        std::lock_guard<std::mutex> guard(g_lock);
        *token = satisfied ? g_last_origin_token : g_next_token++;
        OriginRecord& r = g_origins[*token % kOriginRing];
        if (r.token != *token) {
            r = {};
            r.token = *token;
            r.signal_qpc = wait_call;
        }
        r.wait_call_qpc = wait_call;
        r.wait_return_qpc = qpc_now();
    }
    return satisfied ? S_OK : S_FALSE;
}

/*
 * GetFrameStatisticsX (structures from the authorized GDK header; semantics inferred, there is
 * no documentation text for this call): one D3D12XBOX_FRAME_STATISTICS element per requested
 * type, at most *pCount, with host QueryPerformanceCounter ticks for every time. There is no
 * display here: the vertical sync and flip are reported one frame interval after the origin,
 * and GPU durations as half an interval. Each first request per type set is logged.
 */
struct BxFrameStatistics {
    UINT type;
    UINT pad;
    union {
        struct { UINT length_us, period, flags; } interval;
        struct { UINT event_type; UINT pad; UINT64 wait_call, signal, wait_return; UINT offset_us, signal_flags, stat_flags; } event;
        struct { UINT64 context, origin, available, query; } input;
        struct { UINT8 plane; UINT8 pad[7]; UINT64 write_complete, busy; } render;
        struct { UINT8 plane, plane_count, view_count; UINT8 pad[5]; UINT64 call, queue, ret, gpu; UINT8 queued; UINT8 pad2;
                 UINT16 swap_mask; UINT flags; } present;
        struct { UINT8 plane; UINT8 pad[7]; UINT64 vsync, flip; FLOAT scanned; } display;
        struct { UINT8 plane; UINT8 pad[7]; UINT64 busy_scaled; double factor; } power;
    };
};
static_assert(sizeof(BxFrameStatistics) == 56, "D3D12XBOX_FRAME_STATISTICS size");

HRESULT STDMETHODCALLTYPE bx_xbox_device_get_frame_statistics_x(void*, UINT64 token, UINT type_set, UINT* count,
                                                                BxFrameStatistics* stats) {
    BX_D3D_TRACE("XboxDevice", "GetFrameStatisticsX");
    if (!count) return E_INVALIDARG;
    const UINT capacity = *count;
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    OriginRecord origin;
    UINT interval_us, period;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        origin = g_origins[token % kOriginRing];
        interval_us = g_interval_us ? g_interval_us : 16667;
        period = g_period ? g_period : 1;
    }
    const UINT64 now = qpc_now();
    if (origin.token != token || !origin.signal_qpc) {
        origin = {};
        origin.token = token;
        origin.signal_qpc = origin.wait_call_qpc = origin.wait_return_qpc = now;
    }
    const UINT64 frame_ticks = static_cast<UINT64>(freq.QuadPart) * interval_us * period / 1000000ull;
    UINT written = 0;
    auto next = [&](UINT type) -> BxFrameStatistics* {
        if (!(type_set & type) || written >= capacity || !stats) return nullptr;
        BxFrameStatistics* s = &stats[written++];
        std::memset(s, 0, sizeof(*s));
        s->type = type;
        return s;
    };
    if (BxFrameStatistics* s = next(0x1)) {
        s->interval.length_us = interval_us;
        s->interval.period = period;
    }
    if (BxFrameStatistics* s = next(0x2)) {
        s->event.event_type = kOrigin;
        s->event.wait_call = origin.wait_call_qpc ? origin.wait_call_qpc : origin.signal_qpc;
        s->event.signal = origin.signal_qpc;
        s->event.wait_return = origin.wait_return_qpc ? origin.wait_return_qpc : origin.signal_qpc;
    }
    if (BxFrameStatistics* s = next(0x4)) {
        s->power.busy_scaled = frame_ticks / 2;
        s->power.factor = 1.0;
    }
    if (BxFrameStatistics* s = next(0x100)) {
        s->render.write_complete = origin.signal_qpc + frame_ticks / 2;
        s->render.busy = frame_ticks / 2;
    }
    if (BxFrameStatistics* s = next(0x1000)) {
        s->present.plane_count = 1;
        s->present.view_count = 1;
        s->present.call = s->present.queue = s->present.ret = origin.signal_qpc + frame_ticks / 2;
        s->present.gpu = frame_ticks / 2;
        s->present.swap_mask = 1;
    }
    if (BxFrameStatistics* s = next(0x10000)) {
        s->display.vsync = origin.signal_qpc + frame_ticks;
        s->display.flip = origin.signal_qpc + frame_ticks;
        s->display.scanned = 0.0f;
    }
    if (BxFrameStatistics* s = next(0x100000)) {
        s->input.origin = origin.signal_qpc;
        s->input.available = origin.signal_qpc;
        s->input.query = origin.wait_return_qpc ? origin.wait_return_qpc : origin.signal_qpc;
    }
    *count = written;
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 6) {
        char detail[160];
        std::snprintf(detail, sizeof(detail), "token=%llu type_set=0x%x capacity=%u written=%u (host clock, no display)",
                      static_cast<unsigned long long>(token), type_set, capacity, written);
        bx_log_emit(BX_LOG_INFO, "d3d12_xs", "frame_statistics", detail);
    }
    return S_OK;
}

} // extern "C"
