#include <windows.h>
#include <unknwn.h>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>

#include "bx_log.h"

extern "C" void* WINAPI ApuMapApuAddress(uint32_t address);

namespace {
// IAcpHal (authorized GDK documentation; slot order derived from it): not a COM interface. Its
// six methods are Connect(numCommands, numMessages), Disconnect(), SubmitCommand(command,
// commandId, audioFrame, data, notification), PopMessage(ACP_MESSAGE*), GetNumMessages() and
// Release().
//
// BetterXen has no audio control processor. Every command completes at once and is
// acknowledged the way titles wait for: message registrations take effect, a flowgraph load is
// reported complete, a command submitted with an id gets a command-completed message, and a
// notification word in the APU heap is set. SHAPE processing itself (XMA decoding, rate
// conversion, mixing) is not done, so SHAPE voices stay silent; each command kind is logged once.
// The acknowledgement behaviour, the command and message numbers and the 28-byte message layout
// follow VIctory's audio module (GPL-3.0-or-later; see docs/research/upstream-registry.md).
constexpr UINT32 kLoadFlowgraph = 1;
constexpr UINT32 kRegisterMessages = 2;
constexpr UINT32 kUnregisterMessages = 3;
constexpr UINT32 kMessageFlowgraphCompleted = 0x02;
constexpr UINT32 kMessageCommandCompleted = 0x10;
constexpr UINT32 kMessageDisconnected = 0x80;
constexpr UINT64 kAudioFramesPerSecond = 375;   // 128-sample frames at 48 kHz

#pragma pack(push, 1)
struct AcpMessage {
    UINT32 kind;
    UINT32 dropped;
    UINT32 usec;
    UINT8 data[16];
};
#pragma pack(pop)
static_assert(sizeof(AcpMessage) == 28, "ACP_MESSAGE size");

class AcpHal {
    std::mutex lock_;
    bool connected_ = false;
    UINT32 mask_ = 0;
    UINT32 capacity_ = 0;
    UINT32 dropped_ = 0;
    UINT32 count_ = 0, head_ = 0;
    AcpMessage* queue_ = nullptr;
    LARGE_INTEGER start_{}, frequency_{};

    UINT64 usec() const {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        return static_cast<UINT64>(now.QuadPart - start_.QuadPart) * 1000000ull / static_cast<UINT64>(frequency_.QuadPart);
    }
    // Queues a registered message; a full queue drops it and counts it in the next one that fits.
    void post(UINT32 kind, const void* data, size_t size) {
        if (!(mask_ & kind) || !queue_) return;
        if (count_ >= capacity_) {
            if (dropped_ != UINT32_MAX) ++dropped_;
            return;
        }
        AcpMessage& m = queue_[(head_ + count_) % capacity_];
        m = {};
        m.kind = kind;
        m.dropped = dropped_;
        dropped_ = 0;
        m.usec = static_cast<UINT32>(usec());
        if (data && size) std::memcpy(m.data, data, size > sizeof(m.data) ? sizeof(m.data) : size);
        ++count_;
    }

public:
    virtual HRESULT WINAPI Connect(UINT32 num_commands, UINT32 num_messages) {
        if (num_commands == 0) return E_INVALIDARG;
        std::lock_guard<std::mutex> guard(lock_);
        if (connected_) return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
        delete[] queue_;
        queue_ = num_messages ? new (std::nothrow) AcpMessage[num_messages] : nullptr;
        if (num_messages && !queue_) return E_OUTOFMEMORY;
        capacity_ = num_messages;
        count_ = head_ = dropped_ = 0;
        QueryPerformanceFrequency(&frequency_);
        QueryPerformanceCounter(&start_);
        connected_ = true;
        char detail[128];
        std::snprintf(detail, sizeof(detail), "commands=%u messages=%u (commands are acknowledged, SHAPE is not processed)",
                      num_commands, num_messages);
        bx_log_emit(BX_LOG_INFO, "acphal", "connect", detail);
        return S_OK;
    }
    virtual HRESULT WINAPI Disconnect() {
        std::lock_guard<std::mutex> guard(lock_);
        if (!connected_) return E_FAIL;
        post(kMessageDisconnected, nullptr, 0);
        connected_ = false;
        return S_OK;
    }
    virtual HRESULT WINAPI SubmitCommand(UINT32 command, UINT64 id, UINT32, const void* data, UINT32 notification) {
        static LONG64 seen = 0;
        if (command < 64 && !(InterlockedOr64(&seen, 1ll << command) & (1ll << command))) {
            char detail[112];
            std::snprintf(detail, sizeof(detail), "first command of type %u: acknowledged%s", command,
                          command >= 1 && command <= 3 ? "" : ", not carried out (no SHAPE processing)");
            bx_log_emit(command >= 1 && command <= 3 ? BX_LOG_INFO : BX_LOG_WARN, "acphal", "submit_command", detail);
        }
        std::lock_guard<std::mutex> guard(lock_);
        if (!connected_) return E_UNEXPECTED;
        auto word = [data](size_t at) {
            UINT32 value = 0;
            if (data) std::memcpy(&value, static_cast<const UINT8*>(data) + at * 4, sizeof(value));
            return value;
        };
        if (command == kRegisterMessages) mask_ |= word(0);
        else if (command == kUnregisterMessages) mask_ &= ~word(0);
        else if (command == kLoadFlowgraph) {
            const UINT32 flowgraph = word(1);
            post(kMessageFlowgraphCompleted, &flowgraph, sizeof(flowgraph));
        }
        if (id != 0) {
            UINT8 done[16];
            const UINT32 frame = static_cast<UINT32>(usec() * kAudioFramesPerSecond / 1000000ull);
            std::memcpy(done, &command, 4);
            std::memcpy(done + 4, &id, 8);
            std::memcpy(done + 12, &frame, 4);
            post(kMessageCommandCompleted, done, sizeof(done));
        }
        if (notification != 0) {
            if (void* target = ApuMapApuAddress(notification)) {
                const UINT32 one = 1;
                std::memcpy(target, &one, sizeof(one));
            }
        }
        return S_OK;
    }
    virtual bool WINAPI PopMessage(void* out) {
        std::lock_guard<std::mutex> guard(lock_);
        if (!count_) return false;
        if (out) std::memcpy(out, &queue_[head_], sizeof(AcpMessage));
        head_ = (head_ + 1) % capacity_;
        --count_;
        return true;
    }
    virtual UINT32 WINAPI GetNumMessages() {
        std::lock_guard<std::mutex> guard(lock_);
        return count_;
    }
    virtual void WINAPI Release() { delete this; }
    virtual ~AcpHal() { delete[] queue_; }
};

// Sorted synthetic address ranges. Zero is reserved for failed lookups.
struct Allocation {
    uintptr_t va;
    uint32_t base, size;
    Allocation* next;
};
Allocation* allocations;
std::mutex heap_lock;
uint64_t capacity = 0;
uint64_t used = 0;
bool heap_created = false;
}

extern "C" {

HRESULT WINAPI AcpHalCreate(void** out) {
    if (!out) return E_POINTER;
    *out = new (std::nothrow) AcpHal;
    return *out ? S_OK : E_OUTOFMEMORY;
}

HRESULT WINAPI ApuAlloc(void** va, uint32_t* apu, uint32_t size, uint32_t alignment);
HRESULT WINAPI ApuFree(void* va);

// AcpHalAllocateShapeContexts(SHAPE_CONTEXTS*) / AcpHalReleaseShapeContexts() (authorized GDK
// documentation; layout and element sizes derived from it, no header text): the caller fills six
// counts, the call allocates each array from the APU heap and returns its CPU pointer and APU
// address. Allocating twice without a release fails with ACP_E_ALREADY_ALLOCATED.
struct ShapeContexts {
    uint32_t counts[6];      // SRC, EQ/Comp, Filt/Vol, DMA, XMA, PCM
    void* arrays[6];         // CPU pointers, same order
    uint32_t apu[6];         // APU addresses, same order
};
static_assert(sizeof(ShapeContexts) == 96, "SHAPE_CONTEXTS is 96 bytes");
static_assert(offsetof(ShapeContexts, arrays) == 24 && offsetof(ShapeContexts, apu) == 72, "SHAPE_CONTEXTS layout");
constexpr uint32_t kShapeElementBytes[6] = {32, 160, 32, 16, 64, 32};
constexpr HRESULT kAcpAlreadyAllocated = static_cast<HRESULT>(0x8AC80001);
constexpr uint32_t kDefaultApuHeapBytes = 64u << 20;

void* shape_arrays[6];
bool shape_allocated = false;

HRESULT WINAPI AcpHalAllocateShapeContexts(void* argument) {
    auto* contexts = static_cast<ShapeContexts*>(argument);
    if (!contexts) return E_INVALIDARG;
    if (shape_allocated) return kAcpAlreadyAllocated;
    for (int i = 0; i < 6; ++i) {
        if (contexts->counts[i] > (0xFFFFFFFFu / kShapeElementBytes[i])) return E_INVALIDARG;
    }
    {
        // The console has a default non-cached APU heap; create one when the title made none.
        std::lock_guard guard(heap_lock);
        if (!heap_created) {
            capacity = kDefaultApuHeapBytes;
            used = 0;
            heap_created = true;
            bx_log_emit(BX_LOG_INFO, "acphal", "apu_default_heap", "no ApuCreateHeap before shape contexts: 64 MB default heap");
        }
    }
    void* arrays[6] = {};
    uint32_t apu[6] = {};
    for (int i = 0; i < 6; ++i) {
        if (!contexts->counts[i]) continue;
        const uint32_t bytes = contexts->counts[i] * kShapeElementBytes[i];
        const HRESULT hr = ApuAlloc(&arrays[i], &apu[i], bytes, 64);
        if (FAILED(hr)) {
            for (int j = 0; j < i; ++j) ApuFree(arrays[j]);
            return E_OUTOFMEMORY;
        }
        std::memset(arrays[i], 0, bytes);
    }
    for (int i = 0; i < 6; ++i) {
        contexts->arrays[i] = arrays[i];
        contexts->apu[i] = apu[i];
        shape_arrays[i] = arrays[i];
    }
    shape_allocated = true;
    char detail[160];
    std::snprintf(detail, sizeof(detail), "src=%u eqcomp=%u filtvol=%u dma=%u xma=%u pcm=%u", contexts->counts[0],
                  contexts->counts[1], contexts->counts[2], contexts->counts[3], contexts->counts[4], contexts->counts[5]);
    bx_log_emit(BX_LOG_INFO, "acphal", "shape_contexts_allocated", detail);
    return S_OK;
}

HRESULT WINAPI AcpHalReleaseShapeContexts(void) {
    if (!shape_allocated) return S_OK;
    for (void*& array : shape_arrays) {
        ApuFree(array);
        array = nullptr;
    }
    shape_allocated = false;
    return S_OK;
}

HRESULT WINAPI ApuCreateHeap(uint32_t cached, uint32_t non_cached) {
    std::lock_guard guard(heap_lock);
    if (allocations) return HRESULT_FROM_WIN32(ERROR_BUSY);
    // A zero-capacity heap must not report S_OK: it can never satisfy an
    // allocation, so creating it is a caller error (#580). ApuAlloc already
    // refused such requests with E_OUTOFMEMORY.
    if (uint64_t(cached) + non_cached == 0) return E_INVALIDARG;
    // Invariant: allocations == nullptr implies used == 0; reset explicitly.
    used = 0;
    capacity = uint64_t(cached) + non_cached;
    heap_created = true;
    return S_OK;
}

HRESULT WINAPI ApuAlloc(void** va, uint32_t* apu, uint32_t size, uint32_t alignment) {
    if (va) *va = nullptr;
    if (apu) *apu = 0;
    if (!va && !apu) return E_POINTER;
    if (alignment && (alignment & (alignment - 1))) return E_INVALIDARG;
    if (alignment < 64) alignment = 64;
    if (!size) size = 64;
    std::lock_guard guard(heap_lock);
    if (!heap_created || size > capacity - used) return E_OUTOFMEMORY;
    uint64_t base = alignment;
    Allocation** link = &allocations;
    while (*link && base + size > (*link)->base) {
        const uint64_t end = uint64_t((*link)->base) + (*link)->size;
        base = (end + alignment - 1) & ~(uint64_t(alignment) - 1);
        link = &(*link)->next;
    }
    if (base + size > (uint64_t{1} << 32)) return E_OUTOFMEMORY;
    void* ptr = _aligned_malloc(size, alignment);
    if (!ptr) return E_OUTOFMEMORY;
    auto* entry = new (std::nothrow) Allocation{reinterpret_cast<uintptr_t>(ptr),
                                                static_cast<uint32_t>(base), size, *link};
    if (!entry) {
        _aligned_free(ptr);
        return E_OUTOFMEMORY;
    }
    *link = entry;
    used += size;
    if (va) *va = ptr;
    if (apu) *apu = entry->base;
    return S_OK;
}

HRESULT WINAPI ApuFree(void* va) {
    if (!va) return S_OK;
    std::lock_guard guard(heap_lock);
    for (auto** link = &allocations; *link; link = &(*link)->next) {
        auto* entry = *link;
        if (entry->va != reinterpret_cast<uintptr_t>(va)) continue;
        *link = entry->next;
        used -= entry->size;
        _aligned_free(va);
        delete entry;
        return S_OK;
    }
    return E_INVALIDARG;
}

static uint32_t lookup_va(const void* va, uint32_t size) {
    const auto address = reinterpret_cast<uintptr_t>(va);
    std::lock_guard guard(heap_lock);
    for (auto* entry = allocations; entry; entry = entry->next) {
        const auto offset = address - entry->va;
        if (offset < entry->size && size <= entry->size - offset)
            return entry->base + static_cast<uint32_t>(offset);
    }
    return 0;
}

BOOL WINAPI ApuIsVirtualAddressValid(const void* va, uint32_t size) {
    return lookup_va(va, size) != 0;
}

void* WINAPI ApuMapApuAddress(uint32_t address) {
    std::lock_guard guard(heap_lock);
    for (auto* entry = allocations; entry && entry->base <= address; entry = entry->next) {
        const auto offset = address - entry->base;
        if (offset < entry->size) return reinterpret_cast<void*>(entry->va + offset);
    }
    return nullptr;
}

uint32_t WINAPI ApuMapVirtualAddress(const void* va) { return lookup_va(va, 1); }
}
