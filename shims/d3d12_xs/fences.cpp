/*
 * Fences with a title-visible value (ADR 0009). ID3D12Fence1::GetGpuAddressX returns the GPU
 * address of a fence's 64-bit value (authorized GDK documentation); titles read it from the CPU
 * and target it with Write*BitValue*X and Wait*BitValueX. Each fence that is asked for its
 * address gets an 8-byte slot in memory this layer owns, kept equal to the host fence's value:
 *  - a CPU Signal stores the value at once;
 *  - a queue Signal stores it when the host fence completes (a one-shot threadpool wait);
 *  - a GPU value write to the slot (gpu_writes.cpp) also signals the host fence.
 */
#include "xbox_facade.h"

#include <atomic>
#include <mutex>
#include <vector>

namespace {

struct Slot {
    ID3D12Fence* host;
    std::atomic<uint64_t>* value;
};

std::mutex g_lock;
std::vector<Slot> g_slots;
std::atomic<uint64_t>* g_page = nullptr;
size_t g_used = 0;
constexpr size_t kSlotsPerPage = 4096 / sizeof(uint64_t);

std::atomic<uint64_t>* allocate_locked() {
    if (!g_page || g_used == kSlotsPerPage) {
        g_page = static_cast<std::atomic<uint64_t>*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        g_used = 0;
        if (!g_page) return nullptr;
    }
    return &g_page[g_used++];
}

std::atomic<uint64_t>* slot_of(ID3D12Fence* host) {
    std::lock_guard<std::mutex> guard(g_lock);
    for (const Slot& s : g_slots) {
        if (s.host == host) return s.value;
    }
    return nullptr;
}

void store_max(std::atomic<uint64_t>* slot, uint64_t value) {
    uint64_t current = slot->load();
    while (current < value && !slot->compare_exchange_weak(current, value)) {
    }
}

struct Pending {
    std::atomic<uint64_t>* slot;
    uint64_t value;
    HANDLE event;
    HANDLE wait;
};

void CALLBACK on_completed(void* context, BOOLEAN) {
    auto* p = static_cast<Pending*>(context);
    store_max(p->slot, p->value);
    // The wait cannot be unregistered from its own callback with a blocking call; hand it off.
    UnregisterWaitEx(p->wait, nullptr);
    CloseHandle(p->event);
    delete p;
}

} // namespace

bool bx_xbox_fence_slot(uint64_t address, ID3D12Fence** host) {
    std::lock_guard<std::mutex> guard(g_lock);
    for (const Slot& s : g_slots) {
        if (reinterpret_cast<uint64_t>(s.value) == address) {
            if (host) *host = s.host;
            return true;
        }
    }
    return false;
}

void bx_xbox_fence_forget(IUnknown* host) {
    std::lock_guard<std::mutex> guard(g_lock);
    for (size_t i = 0; i < g_slots.size(); ++i) {
        if (static_cast<IUnknown*>(g_slots[i].host) == host) {   // the slot memory is not reused
            g_slots[i] = g_slots.back();
            g_slots.pop_back();
            return;
        }
    }
}

extern "C" {

D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE bx_xbox_fence_get_gpu_address_x(void* self) {
    BX_D3D_TRACE("XboxFence", "GetGpuAddressX");
    auto* host = bx_xbox_host<ID3D12Fence>(self);
    if (auto* existing = slot_of(host)) return reinterpret_cast<D3D12_GPU_VIRTUAL_ADDRESS>(existing);
    std::lock_guard<std::mutex> guard(g_lock);
    std::atomic<uint64_t>* slot = allocate_locked();
    if (!slot) return 0;
    slot->store(host->GetCompletedValue());
    g_slots.push_back({host, slot});
    return reinterpret_cast<D3D12_GPU_VIRTUAL_ADDRESS>(slot);
}

D3D12_FENCE_FLAGS STDMETHODCALLTYPE bx_xbox_fence_get_creation_flags(void* self) {
    BX_D3D_TRACE("XboxFence", "GetCreationFlags");
    ID3D12Fence1* fence1 = nullptr;
    if (FAILED(bx_xbox_host<ID3D12Fence>(self)->QueryInterface(__uuidof(ID3D12Fence1), reinterpret_cast<void**>(&fence1))) ||
        !fence1) {
        static std::atomic<bool> noted{false};
        if (!noted.exchange(true)) {
            bx_log_emit(BX_LOG_WARN, "d3d12_xs", "fence_creation_flags",
                        "the host fence has no ID3D12Fence1; GetCreationFlags returns D3D12_FENCE_FLAG_NONE");
        }
        return D3D12_FENCE_FLAG_NONE;
    }
    const D3D12_FENCE_FLAGS flags = fence1->GetCreationFlags();
    fence1->Release();
    return flags;
}

HRESULT STDMETHODCALLTYPE bx_xbox_fence_signal(void* self, UINT64 value) {
    BX_D3D_TRACE("XboxFence", "Signal");
    auto* host = bx_xbox_host<ID3D12Fence>(self);
    const HRESULT hr = host->Signal(value);
    if (SUCCEEDED(hr)) {
        if (auto* slot = slot_of(host)) slot->store(value);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE bx_xbox_queue_signal(void* self, ID3D12Fence* fence, UINT64 value) {
    BX_D3D_TRACE("XboxCommandQueue", "Signal");
    ID3D12Fence* host_fence = bx_xbox_unwrap_as(fence);
    const HRESULT hr = bx_xbox_host<ID3D12CommandQueue>(self)->Signal(host_fence, value);
    std::atomic<uint64_t>* slot = SUCCEEDED(hr) && host_fence ? slot_of(host_fence) : nullptr;
    if (!slot) return hr;
    if (host_fence->GetCompletedValue() >= value) {
        store_max(slot, value);
        return hr;
    }
    auto* p = new (std::nothrow) Pending{slot, value, CreateEventW(nullptr, TRUE, FALSE, nullptr), nullptr};
    if (!p || !p->event) {
        delete p;
        return hr;
    }
    if (FAILED(host_fence->SetEventOnCompletion(value, p->event)) ||
        !RegisterWaitForSingleObject(&p->wait, p->event, on_completed, p, INFINITE, WT_EXECUTEONLYONCE)) {
        CloseHandle(p->event);
        delete p;
        bx_log_emit(BX_LOG_WARN, "d3d12_xs", "fence_slot", "could not arm the completion mirror for a queue Signal");
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE bx_xbox_queue_wait(void* self, ID3D12Fence* fence, UINT64 value) {
    BX_D3D_TRACE("XboxCommandQueue", "Wait");
    return bx_xbox_host<ID3D12CommandQueue>(self)->Wait(bx_xbox_unwrap_as(fence), value);
}

} // extern "C"
