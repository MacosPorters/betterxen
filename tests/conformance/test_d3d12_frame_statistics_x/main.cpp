/*
 * GetFrameStatisticsX (Xbox device table slot 81), against the authorized GDK documentation:
 *   GetFrameStatisticsX(Token, TypeSet, pCount, pStatistics) returns S_OK when one or more sets of
 *   the requested types are available (written subject to list space, *pCount updated to the
 *   number written), S_FALSE when none is available yet, and E_INVALIDARG for unknown frame
 *   pipeline tokens, invalid type sets and invalid list arrangements. The runtime keeps the last
 *   17 frames. Times are QueryPerformanceCounter values.
 * D3D12XBOX_FRAME_STATISTICS is written out below from the header's field list: a 32-bit Type,
 * then (8 bytes in) a union whose largest members are 48 bytes. Tokens come from WaitFrameEventX
 * on the ORIGIN event; PresentX gets the token through its plane parameters.
 */
#include <windows.h>
#include <d3d12.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

extern "C" __declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(PVOID adapter, const void* params, REFIID riid,
                                                                      void** ppv);

namespace {

constexpr UINT kTypeFrameEvent = 0x2, kTypeRender = 0x100, kTypePresent = 0x1000;
constexpr UINT kOrigin = 0;

struct FrameEventStatistics {
    UINT32 EventType;
    UINT64 WaitCallTime;
    UINT64 SignalTime;
    UINT64 WaitReturnTime;
    UINT32 IntervalOffsetInMicroseconds;
    UINT32 SignalFlags;
    UINT32 StatisticsFlags;
};
struct PresentStatistics {
    UINT8 PlaneIndex;
    UINT8 PlaneCount;
    UINT8 ViewCount;
    UINT64 PresentCallTime;
    UINT64 PresentQueueTime;
    UINT64 PresentReturnTime;
    UINT64 GPUProcessTime;
    UINT8 QueuedFrameCount;
    UINT16 PlaneSwapMask;
    UINT32 Flags;
};
struct FrameStatistics {
    UINT32 Type;
    union {
        FrameEventStatistics Event;
        PresentStatistics Present;
        UINT8 Bytes[48];
    };
};
static_assert(sizeof(FrameStatistics) == 56 && offsetof(FrameStatistics, Event) == 8, "D3D12XBOX_FRAME_STATISTICS");

struct PlaneParameters {   // D3D12XBOX_PRESENT_PLANE_PARAMETERS
    UINT64 Token;
    UINT ResourceCount;
    void** ppResources;
    D3D12_RECT* pSrcViewRects;
    void* pDestPlacementBase;
    UINT ColorSpace;
    UINT ScaleFilter;
    UINT ExtendedDescCount;
    void* pExtendedDescs;
    UINT Flags;
};

constexpr int kRelease = 2, kDevCreateCommandQueue = 8, kDevCreateCommittedResource = 27;
constexpr int kDevSetFrameIntervalX = 78, kDevScheduleFrameEventX = 79, kDevWaitFrameEventX = 80;
constexpr int kDevGetFrameStatisticsX = 81, kQueuePresentX = 32;

template <typename Fn>
Fn slot(void* object, int index) {
    return reinterpret_cast<Fn>((*static_cast<void* const* const*>(object))[index]);
}
using ReleaseFn = ULONG(STDMETHODCALLTYPE*)(void*);
using CreateQueueFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
using CreateCommittedFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                      const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                      const D3D12_CLEAR_VALUE*, REFIID, void**);
using SetIntervalFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, UINT, UINT, UINT);
using ScheduleFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, UINT, const void*, UINT);
using WaitFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, UINT, const void*, UINT, UINT64*);
using StatsFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, UINT, UINT*, FrameStatistics*);
using PresentFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const PlaneParameters*, const void*);

int g_failed = 0, g_checks = 0;
#define CHECK(cond, ...)                                                                  \
    do {                                                                                  \
        ++g_checks;                                                                       \
        if (!(cond)) {                                                                    \
            ++g_failed;                                                                   \
            std::fprintf(stderr, "FAIL: test_d3d12_frame_statistics_x:%d: ", __LINE__);   \
            std::fprintf(stderr, __VA_ARGS__);                                            \
            std::fprintf(stderr, "\n");                                                   \
        }                                                                                 \
    } while (0)

}  // namespace

int main() {
    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;
    std::memcpy(title_params, &version, sizeof(version));
    void* dev = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_frame_statistics_x: host lacks the Xbox-layout device interface\n");
        return 77;
    }
    if (FAILED(hr) || !dev) {
        std::fprintf(stderr, "FAIL: device creation hr=0x%08lx\n", static_cast<unsigned long>(hr));
        return 1;
    }
    auto stats = slot<StatsFn>(dev, kDevGetFrameStatisticsX);
    FrameStatistics out[4]{};
    UINT count = 4;

    // Invalid arrangements, type sets and tokens.
    CHECK(stats(dev, 1, kTypeFrameEvent, nullptr, out) == E_INVALIDARG, "null pCount");
    CHECK(stats(dev, 1, 0, &count, out) == E_INVALIDARG, "empty type set");
    count = 4;
    CHECK(stats(dev, 1, 0x8, &count, out) == E_INVALIDARG, "unknown type bit");
    count = 4;
    CHECK(stats(dev, 1, kTypeFrameEvent, &count, nullptr) == E_INVALIDARG, "entries but no list");
    count = 4;
    CHECK(stats(dev, 0, kTypeFrameEvent, &count, out) == E_INVALIDARG, "token 0");
    count = 4;
    CHECK(stats(dev, 1ull << 40, kTypeFrameEvent, &count, out) == E_INVALIDARG, "token never issued");

    // One frame: the ORIGIN event gives a token.
    CHECK(slot<SetIntervalFn>(dev, kDevSetFrameIntervalX)(dev, nullptr, 16667, 1, 0) == S_OK, "SetFrameIntervalX");
    CHECK(slot<ScheduleFn>(dev, kDevScheduleFrameEventX)(dev, kOrigin, 0, nullptr, 0) == S_OK, "ScheduleFrameEventX");
    auto wait = slot<WaitFn>(dev, kDevWaitFrameEventX);
    UINT64 token = 0;
    hr = wait(dev, kOrigin, 2000, nullptr, 0, &token);
    CHECK(hr == S_OK && token != 0, "WaitFrameEventX(ORIGIN) hr=0x%08lx token=%llu", static_cast<unsigned long>(hr),
          static_cast<unsigned long long>(token));

    count = 4;
    hr = stats(dev, token, kTypeFrameEvent, &count, out);
    CHECK(hr == S_OK && count == 1, "FRAME_EVENT: hr=0x%08lx count=%u", static_cast<unsigned long>(hr), count);
    if (hr == S_OK && count == 1) {
        const FrameEventStatistics& e = out[0].Event;
        CHECK(out[0].Type == kTypeFrameEvent && e.EventType == kOrigin, "FRAME_EVENT type %u event %u", out[0].Type,
              e.EventType);
        CHECK(e.SignalTime && e.WaitCallTime && e.WaitReturnTime >= e.SignalTime && e.WaitReturnTime >= e.WaitCallTime,
              "FRAME_EVENT times wait=%llu signal=%llu return=%llu", static_cast<unsigned long long>(e.WaitCallTime),
              static_cast<unsigned long long>(e.SignalTime), static_cast<unsigned long long>(e.WaitReturnTime));
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        CHECK(e.WaitReturnTime <= static_cast<UINT64>(now.QuadPart), "times are QueryPerformanceCounter values");
    }
    count = 4;
    CHECK(stats(dev, token, kTypePresent, &count, out) == S_FALSE && count == 0, "PRESENT before PresentX: S_FALSE");
    count = 4;
    CHECK(stats(dev, token, kTypeRender, &count, out) == S_FALSE && count == 0, "RENDER (no host source): S_FALSE");

    // PresentX with that token records the present.
    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    void* queue = nullptr;
    hr = slot<CreateQueueFn>(dev, kDevCreateCommandQueue)(dev, &queue_desc, __uuidof(ID3D12CommandQueue), &queue);
    CHECK(hr == S_OK && queue, "CreateCommandQueue hr=0x%08lx", static_cast<unsigned long>(hr));
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rt{};
    rt.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rt.Width = 64;
    rt.Height = 64;
    rt.DepthOrArraySize = 1;
    rt.MipLevels = 1;
    rt.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rt.SampleDesc.Count = 1;
    rt.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    void* target = nullptr;
    hr = slot<CreateCommittedFn>(dev, kDevCreateCommittedResource)(dev, &heap, D3D12_HEAP_FLAG_NONE, &rt,
                                                                   D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                                   __uuidof(ID3D12Resource), &target);
    CHECK(hr == S_OK && target, "render target hr=0x%08lx", static_cast<unsigned long>(hr));
    if (queue && target) {
        PlaneParameters plane{};
        plane.Token = token;
        plane.ResourceCount = 1;
        plane.ppResources = &target;
        slot<PresentFn>(queue, kQueuePresentX)(queue, 1, &plane, nullptr);
        count = 4;
        hr = stats(dev, token, kTypeFrameEvent | kTypePresent, &count, out);
        CHECK(hr == S_OK && count == 2, "FRAME_EVENT|PRESENT after PresentX: hr=0x%08lx count=%u",
              static_cast<unsigned long>(hr), count);
        for (UINT i = 0; i < count; ++i) {
            if (out[i].Type != kTypePresent) continue;
            const PresentStatistics& p = out[i].Present;
            CHECK(p.PresentCallTime && p.PresentReturnTime >= p.PresentCallTime && p.PlaneCount == 1,
                  "PRESENT call=%llu return=%llu planes=%u", static_cast<unsigned long long>(p.PresentCallTime),
                  static_cast<unsigned long long>(p.PresentReturnTime), p.PlaneCount);
        }
        // A size query (no list) reports how many are available; a short list gets what fits.
        count = 0;
        CHECK(stats(dev, token, kTypeFrameEvent | kTypePresent, &count, nullptr) == S_OK && count == 2, "size query: %u",
              count);
        count = 1;
        CHECK(stats(dev, token, kTypeFrameEvent | kTypePresent, &count, out) == S_OK && count == 1, "short list: %u",
              count);
    }

    // Seventeen frames later the token has no statistics left.
    UINT64 later = token;
    for (int i = 0; i < 18; ++i) wait(dev, kOrigin, 2000, nullptr, 0, &later);
    count = 4;
    CHECK(stats(dev, token, kTypeFrameEvent, &count, out) == S_FALSE && count == 0, "token 18 frames old: S_FALSE");
    count = 4;
    CHECK(stats(dev, later, kTypeFrameEvent, &count, out) == S_OK && count == 1, "latest token: S_OK");

    if (target) slot<ReleaseFn>(target, kRelease)(target);
    if (queue) slot<ReleaseFn>(queue, kRelease)(queue);
    slot<ReleaseFn>(dev, kRelease)(dev);
    if (g_failed) {
        std::printf("FAIL: test_d3d12_frame_statistics_x (%d of %d checks failed)\n", g_failed, g_checks);
        return 1;
    }
    std::printf("PASS: test_d3d12_frame_statistics_x (%d checks)\n", g_checks);
    return 0;
}
