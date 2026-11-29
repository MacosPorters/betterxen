/*
 * GPU value writes into title memory (ADR 0009): Write32/64BitValueBottomOfPipeX and
 * ...TopOfPipeX record "when the GPU reaches this point, store this value at this address".
 * On the console the address is title memory that the CPU polls. The host GPU cannot write
 * title memory, so each command list keeps its writes in recording order, and when a queue
 * executes lists that carry writes, it waits for the host GPU (an internal fence) and stores the
 * values from the CPU, in submission order, before the Execute call returns. Executes with
 * writes are therefore synchronous (logged once); executes without writes are not changed.
 */
#include "xbox_facade.h"
#include "console_translate.h"

#include <atomic>
#include <cstdio>
#include <mutex>
#include <vector>

namespace {

struct Write {
    uint64_t address;
    uint64_t value;
    bool wide;
    bool wait = false;                  // Wait*BitValueX: value is the reference
    D3D12_COMPARISON_FUNC compare = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    uint64_t mask = ~0ull;
};

struct ListWrites {
    ID3D12GraphicsCommandList* list;
    std::vector<Write> writes;
};

std::mutex g_lock;
std::vector<ListWrites> g_lists;

ListWrites* find_locked(ID3D12GraphicsCommandList* list) {
    for (ListWrites& entry : g_lists) {
        if (entry.list == list) return &entry;
    }
    return nullptr;
}

bool writable(uint64_t address, size_t size) {
    MEMORY_BASIC_INFORMATION region{};
    if (!VirtualQuery(reinterpret_cast<void*>(address), &region, sizeof(region)) || region.State != MEM_COMMIT) return false;
    constexpr DWORD kWritable = PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return (region.Protect & kWritable) && address + size <= reinterpret_cast<uint64_t>(region.BaseAddress) + region.RegionSize;
}

void record(void* self, const Write& op) {
    auto* list = bx_xbox_host<ID3D12GraphicsCommandList>(self);
    std::lock_guard<std::mutex> guard(g_lock);
    ListWrites* entry = find_locked(list);
    if (!entry) {
        g_lists.push_back({list, {}});
        entry = &g_lists.back();
    }
    entry->writes.push_back(op);
}

void record(void* self, uint64_t address, uint64_t value, bool wide) { record(self, Write{address, value, wide}); }

bool satisfied(const Write& w) {
    const uint64_t raw = w.wide ? reinterpret_cast<const std::atomic<uint64_t>*>(w.address)->load()
                                : reinterpret_cast<const std::atomic<uint32_t>*>(w.address)->load();
    const uint64_t v = raw & w.mask;
    switch (w.compare) {
    case D3D12_COMPARISON_FUNC_NEVER: return false;
    case D3D12_COMPARISON_FUNC_LESS: return v < w.value;
    case D3D12_COMPARISON_FUNC_EQUAL: return v == w.value;
    case D3D12_COMPARISON_FUNC_LESS_EQUAL: return v <= w.value;
    case D3D12_COMPARISON_FUNC_GREATER: return v > w.value;
    case D3D12_COMPARISON_FUNC_NOT_EQUAL: return v != w.value;
    case D3D12_COMPARISON_FUNC_GREATER_EQUAL: return v >= w.value;
    default: return true;
    }
}

// A GPU wait on memory becomes a host queue Wait when the memory is a fence slot and the
// comparison is >=; otherwise the CPU polls the memory before submitting (10 s limit, logged).
void apply_wait(ID3D12CommandQueue* queue, const Write& w) {
    ID3D12Fence* fence = nullptr;
    if (w.wide && w.compare == D3D12_COMPARISON_FUNC_GREATER_EQUAL && w.mask == ~0ull && bx_xbox_fence_slot(w.address, &fence)) {
        queue->Wait(fence, w.value);
        return;
    }
    if (!writable(w.address, w.wide ? 8 : 4)) {
        bx_log_emit(BX_LOG_WARN, "d3d12_xs", "gpu_value_wait", "wait address is not title memory; wait skipped");
        return;
    }
    const ULONGLONG start = GetTickCount64();
    while (!satisfied(w)) {
        if (GetTickCount64() - start > 10000) {
            char detail[128];
            std::snprintf(detail, sizeof(detail), "wait on 0x%llx not satisfied after 10 s; submitting anyway",
                          static_cast<unsigned long long>(w.address));
            bx_log_emit(BX_LOG_WARN, "d3d12_xs", "gpu_value_wait", detail);
            return;
        }
        SwitchToThread();
    }
}


struct QueueFence {
    ID3D12CommandQueue* queue;
    ID3D12Fence* fence;
    uint64_t value;
};
std::vector<QueueFence> g_fences;   // guarded by g_lock

HRESULT wait_for_queue(ID3D12CommandQueue* queue) {
    ID3D12Fence* fence = nullptr;
    uint64_t value = 0;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        for (QueueFence& q : g_fences) {
            if (q.queue == queue) {
                fence = q.fence;
                value = ++q.value;
            }
        }
        if (!fence) {
            ID3D12Device* device = nullptr;
            if (FAILED(queue->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device)))) return E_FAIL;
            const HRESULT hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence));
            device->Release();
            if (FAILED(hr)) return hr;
            value = 1;
            g_fences.push_back({queue, fence, value});
        }
    }
    HRESULT hr = queue->Signal(fence, value);
    if (FAILED(hr)) return hr;
    if (fence->GetCompletedValue() >= value) return S_OK;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event) return E_OUTOFMEMORY;
    hr = fence->SetEventOnCompletion(value, event);
    if (SUCCEEDED(hr) && WaitForSingleObject(event, 10000) != WAIT_OBJECT_0) hr = HRESULT_FROM_WIN32(WAIT_TIMEOUT);
    CloseHandle(event);
    return hr;
}

void execute(void* self, UINT count, ID3D12CommandList* const* lists) {
    auto* queue = bx_xbox_host<ID3D12CommandQueue>(self);
    BxXboxUnwrapArray<ID3D12CommandList> host(lists, count);
    if (!host.ok()) return;
    std::vector<Write> pending;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        for (UINT i = 0; i < count; ++i) {
            if (ListWrites* entry = find_locked(static_cast<ID3D12GraphicsCommandList*>(static_cast<void*>(host.data()[i])))) {
                pending.insert(pending.end(), entry->writes.begin(), entry->writes.end());
            }
        }
    }
    bx_xbox_sync_mapped_buffers();
    bx_xbox_refresh_bound_memory(host.data(), count);
    for (const Write& w : pending) {
        if (w.wait) apply_wait(queue, w);
    }
    bx_console_submit(host.data(), count);
    queue->ExecuteCommandLists(count, host.data());
    bool any_write = false;
    for (const Write& w : pending) any_write = any_write || !w.wait;
    if (!any_write) return;
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) {
        bx_log_emit(BX_LOG_INFO, "d3d12_xs", "gpu_value_writes",
                    "executes carrying Write*BitValue*X wait for the host GPU, then store the values in title memory");
    }
    const HRESULT hr = wait_for_queue(queue);
    if (FAILED(hr)) {
        char detail[96];
        std::snprintf(detail, sizeof(detail), "waiting for the host GPU failed hr=0x%08lx; values still written",
                      static_cast<unsigned long>(hr));
        bx_log_emit(BX_LOG_WARN, "d3d12_xs", "gpu_value_writes", detail);
    }
    for (const Write& w : pending) {
        if (w.wait) continue;
        if (!writable(w.address, w.wide ? 8 : 4)) {
            static std::atomic<int> bad{0};
            if (bad.fetch_add(1) < 8) {
                char detail[96];
                std::snprintf(detail, sizeof(detail), "address 0x%llx is not writable title memory; value dropped",
                              static_cast<unsigned long long>(w.address));
                bx_log_emit(BX_LOG_WARN, "d3d12_xs", "gpu_value_writes", detail);
            }
            continue;
        }
        if (w.wide) {
            reinterpret_cast<std::atomic<uint64_t>*>(w.address)->store(w.value, std::memory_order_release);
        } else {
            reinterpret_cast<std::atomic<uint32_t>*>(w.address)->store(static_cast<uint32_t>(w.value), std::memory_order_release);
        }
        ID3D12Fence* fence = nullptr;
        if (w.wide && bx_xbox_fence_slot(w.address, &fence)) fence->Signal(w.value);
    }
}

} // namespace

void bx_xbox_gpu_writes_reset(IUnknown* host_list) {
    std::lock_guard<std::mutex> guard(g_lock);
    for (size_t i = 0; i < g_lists.size(); ++i) {
        if (static_cast<IUnknown*>(g_lists[i].list) == host_list) {
            g_lists[i] = std::move(g_lists.back());
            g_lists.pop_back();
            return;
        }
    }
}

extern "C" {

void STDMETHODCALLTYPE bx_xbox_list_write32_bop_x(void* self, D3D12_GPU_VIRTUAL_ADDRESS address, UINT value, UINT, UINT) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "Write32BitValueBottomOfPipeX");
    record(self, address, value, false);
}
void STDMETHODCALLTYPE bx_xbox_list_write64_bop_x(void* self, D3D12_GPU_VIRTUAL_ADDRESS address, UINT64 value, UINT, UINT) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "Write64BitValueBottomOfPipeX");
    record(self, address, value, true);
}
void STDMETHODCALLTYPE bx_xbox_list_write32_top_x(void* self, D3D12_GPU_VIRTUAL_ADDRESS address, UINT value, UINT) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "Write32BitValueTopOfPipeX");
    record(self, address, value, false);
}
void STDMETHODCALLTYPE bx_xbox_list_write64_top_x(void* self, D3D12_GPU_VIRTUAL_ADDRESS address, UINT64 value, UINT) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "Write64BitValueTopOfPipeX");
    record(self, address, value, true);
}

void STDMETHODCALLTYPE bx_xbox_list_wait64_x(void* self, D3D12_GPU_VIRTUAL_ADDRESS address, D3D12_COMPARISON_FUNC compare,
                                              UINT64 reference, UINT) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "Wait64BitValueX");
    Write op{address, reference, true};
    op.wait = true;
    op.compare = compare;
    record(self, op);
}
void STDMETHODCALLTYPE bx_xbox_list_wait32_x(void* self, D3D12_GPU_VIRTUAL_ADDRESS address, D3D12_COMPARISON_FUNC compare,
                                              UINT reference, UINT mask, UINT) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "Wait32BitValueX");
    Write op{address, reference, false};
    op.wait = true;
    op.compare = compare;
    op.mask = mask;
    record(self, op);
}

void STDMETHODCALLTYPE bx_xbox_queue_execute_command_lists(void* self, UINT count, ID3D12CommandList* const* lists) {
    BX_D3D_TRACE("XboxCommandQueue", "ExecuteCommandLists");
    execute(self, count, lists);
}

void STDMETHODCALLTYPE bx_xbox_queue_execute_command_lists2_x(void* self, UINT count, ID3D12CommandList* const* lists,
                                                              UINT64 token, UINT flags) {
    BX_D3D_TRACE("XboxCommandQueue", "ExecuteCommandLists2X");
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) {
        char detail[128];
        std::snprintf(detail, sizeof(detail), "frame token and kickoff flags (first: token=%llu flags=0x%x) not used by the host",
                      static_cast<unsigned long long>(token), flags);
        bx_log_emit(BX_LOG_INFO, "d3d12_xs", "execute_command_lists2_x", detail);
    }
    execute(self, count, lists);
}

} // extern "C"
