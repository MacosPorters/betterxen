/*
 * Pipeline states on the Xbox-layout device (ADR 0009), and the opt-in null-render mode.
 *
 * Every pipeline creation goes through the M2 shader format gate (shader_gate.h, ADR 0008), so
 * each stage writes a `shader_gate` record, and the title's root signature is unwrapped before
 * the description reaches the host. The Xbox *X variants take extended descriptions
 * (D3D12XBOX_EXTENDED_*_PIPELINE_STATE_DESC) that have no host equivalent; their count is logged
 * and the base description is created.
 *
 * Null-render mode (BX_NULL_RENDER=1, off by default): a pipeline the host refuses, for example
 * one whose shaders are console-only, becomes a BetterXen null pipeline instead of a failure.
 * Binding it is recorded per command list, and draws and dispatches recorded while it is bound
 * are skipped. Everything else still runs, so fences complete and frames present, with the
 * skipped work missing from them. Each refusal and each skip is logged: the mode exists to see
 * how far a title gets, not to hide what it cannot run.
 *
 * Console pipelines (BX_CONSOLE_SHADERS=1, console_pipelines.cpp, #720): a refused stream
 * pipeline that is a vertex/pixel pair is returned as a null pipeline that carries the pair. A
 * draw with it bound asks for its translated host pipeline, binds that and draws; when there is
 * none (not translatable yet), the draw is skipped and logged like any null pipeline's.
 */
#include "xbox_facade.h"

#include "console_pipelines.h"
#include "proxy.h"
#include "shader_gate.h"

#include <array>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>
#include <mutex>
#include <wrl/client.h>

namespace {

bool null_render_enabled() {
    static const bool enabled = [] {
        char value[8] = {};
        const DWORD n = GetEnvironmentVariableA("BX_NULL_RENDER", value, sizeof(value));
        const bool on = n > 0 && n < sizeof(value) && value[0] == '1';
        if (on) bx_log_emit(BX_LOG_WARN, "d3d12_xs", "null_render", "enabled: refused pipelines become null pipelines");
        return on;
    }();
    return enabled;
}

/* A pipeline-state object with no host pipeline behind it. */
class NullPipelineState final : public ID3D12PipelineState {
public:
    explicit NullPipelineState(ID3D12Device* device) : device_(device) { device_->AddRef(); }

    std::shared_ptr<BxConsolePipeline> console;   // the console pair to translate at first draw, if any

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
            riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12PipelineState)) {
            *ppv = static_cast<ID3D12PipelineState*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left = --refs_;
        if (!left) {
            device_->Release();
            delete this;
        }
        return left;
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT* size, void*) override {
        if (size) *size = 0;
        return DXGI_ERROR_NOT_FOUND;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** ppv) override { return device_->QueryInterface(riid, ppv); }
    HRESULT STDMETHODCALLTYPE GetCachedBlob(ID3DBlob** blob) override {
        if (blob) *blob = nullptr;
        return E_NOTIMPL;
    }

private:
    ID3D12Device* device_;
    std::atomic<ULONG> refs_{1};
};

std::mutex g_lock;
NullPipelineState** g_nulls = nullptr;   // live null pipelines, so they can be recognised
size_t g_null_count = 0;
size_t g_null_capacity = 0;
ID3D12GraphicsCommandList** g_lists = nullptr;   // lists whose bound pipeline is a null pipeline
size_t g_list_count = 0;
size_t g_list_capacity = 0;
std::unordered_map<const void*, std::shared_ptr<BxConsolePipeline>> g_list_console;   // its console pair, if any

void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    list->ResourceBarrier(1, &barrier);
}

using Microsoft::WRL::ComPtr;

// A recording has private scratch. The submission fence keeps it alive after a list reset.
struct MeshIndirect {
    ComPtr<ID3D12CommandSignature> signature;
    ComPtr<ID3D12Resource> args;
    ComPtr<ID3D12Resource> yz;
};

std::mutex g_mesh_indirect_lock;
std::unordered_map<const void*, MeshIndirect> g_mesh_indirect;

void forget_mesh_indirect(const void* list) {
    std::lock_guard<std::mutex> guard(g_mesh_indirect_lock);
    g_mesh_indirect.erase(list);
}

HRESULT create_mesh_indirect(ID3D12GraphicsCommandList* list, MeshIndirect& out) {
    ComPtr<ID3D12Device> device;
    HRESULT hr = list->GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
    if (FAILED(hr)) return hr;

    D3D12_INDIRECT_ARGUMENT_DESC argument{};
    argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
    const D3D12_COMMAND_SIGNATURE_DESC signature{sizeof(D3D12_DISPATCH_MESH_ARGUMENTS), 1, &argument, 0};
    hr = device->CreateCommandSignature(&signature, nullptr, IID_PPV_ARGS(out.signature.GetAddressOf()));
    if (FAILED(hr)) return hr;

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = sizeof(D3D12_DISPATCH_MESH_ARGUMENTS);
    buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COMMON,
                                         nullptr, IID_PPV_ARGS(out.args.GetAddressOf()));
    if (FAILED(hr)) return hr;

    constexpr UINT yz[] = {1, 1};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    buffer.Width = sizeof(yz);
    hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ,
                                         nullptr, IID_PPV_ARGS(out.yz.GetAddressOf()));
    if (FAILED(hr)) return hr;

    void* data = nullptr;
    constexpr D3D12_RANGE no_read{0, 0};
    hr = out.yz->Map(0, &no_read, &data);
    if (FAILED(hr)) return hr;
    std::memcpy(data, yz, sizeof(yz));
    out.yz->Unmap(0, nullptr);
    return S_OK;
}

MeshIndirect* mesh_indirect_for(ID3D12GraphicsCommandList* list) {
    {
        std::lock_guard<std::mutex> guard(g_mesh_indirect_lock);
        auto it = g_mesh_indirect.find(list);
        if (it != g_mesh_indirect.end()) return &it->second;
    }
    MeshIndirect state;
    const HRESULT hr = create_mesh_indirect(list, state);
    if (FAILED(hr)) {
        bx_xbox_log_host_failure("XboxGraphicsCommandList", "DispatchMeshX(indirect setup)", hr);
        return nullptr;
    }
    bx_xbox_list_hold(list, state.signature.Get());
    bx_xbox_list_hold(list, state.args.Get());
    bx_xbox_list_hold(list, state.yz.Get());
    std::lock_guard<std::mutex> guard(g_mesh_indirect_lock);
    return &g_mesh_indirect.emplace(list, std::move(state)).first->second;
}

void dispatch_mesh_indirect(ID3D12GraphicsCommandList* list, UINT64 address) {
    constexpr UINT kXboxArgumentBytes = 4 * sizeof(UINT);
    UINT64 offset = 0;
    ComPtr<ID3D12Resource> source;
    if (address % sizeof(UINT) == 0) {
        source.Attach(bx_xbox_title_buffer_for_read(address, kXboxArgumentBytes, &offset));
    }
    if (!source) {
        bx_xbox_log_unresolved_buffer("DispatchMeshX(indirect arguments) skipped");
        return;
    }
    MeshIndirect* state = mesh_indirect_for(list);
    if (!state) return;
    bx_xbox_list_hold(list, source.Get());
    if (bx_xbox_alias_barriers()) bx_xbox_record_alias_barrier(list, BxAliasSite::BeforeIndirectCopy);

    // Only the first Xbox word is a group count. Copy it in list order so GPU producers
    // feed the draw. Y/Z are 1. Reserved and payload words have no host dispatch equivalent.
    auto* args = state->args.Get();
    list->CopyBufferRegion(args, 0, source.Get(), offset, sizeof(UINT));
    list->CopyBufferRegion(args, sizeof(UINT), state->yz.Get(), 0, 2 * sizeof(UINT));
    transition(list, args, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    list->ExecuteIndirect(state->signature.Get(), 1, args, 0, nullptr, 0);
    transition(list, args, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COMMON);
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) {
        bx_log_emit(BX_LOG_INFO, "d3d12_xs", "dispatch_mesh_x_indirect",
                    "indirect group count copied on the GPU; console payload fields are ignored");
    }
}

template <typename T>
bool push(T**& items, size_t& count, size_t& capacity, T* item) {
    if (count == capacity) {
        const size_t grown_capacity = capacity ? capacity * 2 : 16;
        auto** grown = new (std::nothrow) T*[grown_capacity];
        if (!grown) return false;
        for (size_t i = 0; i < count; ++i) grown[i] = items[i];
        delete[] items;
        items = grown;
        capacity = grown_capacity;
    }
    items[count++] = item;
    return true;
}

template <typename T>
bool erase(T** items, size_t& count, const T* item) {
    for (size_t i = 0; i < count; ++i) {
        if (items[i] == item) {
            items[i] = items[--count];
            return true;
        }
    }
    return false;
}

template <typename T>
bool contains(T* const* items, size_t count, const T* item) {
    for (size_t i = 0; i < count; ++i) {
        if (items[i] == item) return true;
    }
    return false;
}

/* Returns the host pipeline for a title pipeline, or nullptr for a null pipeline. */
ID3D12PipelineState* host_pipeline(ID3D12PipelineState* title, bool* is_null,
                                   std::shared_ptr<BxConsolePipeline>* console = nullptr) {
    ID3D12PipelineState* host = bx_xbox_unwrap_as(title);
    std::lock_guard<std::mutex> guard(g_lock);
    auto* as_null = static_cast<NullPipelineState*>(static_cast<void*>(host));
    *is_null = host && contains(g_nulls, g_null_count, as_null);
    if (console && *is_null) *console = as_null->console;
    return *is_null ? nullptr : host;
}

void set_list_null(ID3D12GraphicsCommandList* list, bool null_bound, std::shared_ptr<BxConsolePipeline> console = nullptr) {
    std::lock_guard<std::mutex> guard(g_lock);
    const bool present = contains(g_lists, g_list_count, list);
    if (null_bound && !present) push(g_lists, g_list_count, g_list_capacity, list);
    if (!null_bound && present) erase(g_lists, g_list_count, list);
    if (console) {
        g_list_console[list] = std::move(console);
    } else {
        g_list_console.erase(list);
    }
}

/* Forward declaration for g_threads_lock / g_pipeline_threads / g_list_pipeline used in list_skips. */
std::mutex g_threads_lock;
std::unordered_map<const void*, std::array<UINT, 3>> g_pipeline_threads;   // host compute pipeline -> numthreads
std::unordered_map<const void*, const void*> g_list_pipeline;               // host list -> bound host pipeline

/* True when the work must be skipped. A draw (`draw`) or dispatch (`dispatch`) with a console
   pipeline bound translates, binds its host pipeline, and runs instead, when translatable. */
bool list_skips(ID3D12GraphicsCommandList* list, const char* what, bool draw = false, bool dispatch = false) {
    std::shared_ptr<BxConsolePipeline> console;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        if (!contains(g_lists, g_list_count, list)) return false;
        if (draw || dispatch) {
            auto it = g_list_console.find(list);
            if (it != g_list_console.end()) console = it->second;
        }
    }
    if (console) {
        if (dispatch && bx_console_pipeline_is_compute(console.get())) {
            std::array<UINT, 3> threads{};
            ID3D12PipelineState* host = bx_console_pipeline_for_dispatch(console.get(), &threads);
            if (host && bx_console_dispatch_bound(list, console)) {
                bx_console_record_dispatch(list, console);
                bx_console_set_buffer_formats(list, console, true);
                const UINT heap_param = bx_console_pipeline_heap_param(console.get());
                if (heap_param != UINT_MAX) {
                    UINT counts[2];
                    bx_xbox_list_heap_counts(list, counts);
                    list->SetComputeRoot32BitConstants(heap_param, 2, counts, 0);
                }
                list->SetPipelineState(host);
                {
                    std::lock_guard<std::mutex> guard(g_threads_lock);
                    g_list_pipeline[list] = host;
                    if (threads[0] && threads[1] && threads[2]) g_pipeline_threads[host] = threads;
                }
                static std::atomic<uint64_t> dispatched{0};
                const uint64_t k = ++dispatched;
                if ((k & (k - 1)) == 0) {
                    char detail[96];
                    std::snprintf(detail, sizeof(detail), "%s with a translated console compute pipeline; total=%llu", what,
                                  static_cast<unsigned long long>(k));
                    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "console_dispatch", detail);
                }
                return false;
            }
        } else if (draw && !bx_console_pipeline_is_compute(console.get())) {
            if (ID3D12PipelineState* host = bx_console_pipeline_for_draw(console.get(), list)) {
                bx_console_record_draw(list, console);
                bx_console_set_buffer_formats(list, console, false);
                const UINT heap_param = bx_console_pipeline_heap_param(console.get());
                if (heap_param != UINT_MAX) {
                    UINT counts[2];
                    bx_xbox_list_heap_counts(list, counts);
                    list->SetGraphicsRoot32BitConstants(heap_param, 2, counts, 0);
                }
                list->SetPipelineState(host);
                bx_xbox_rect_note_pipeline(list, host);
                static std::atomic<uint64_t> drawn{0};
                const uint64_t k = ++drawn;
                if ((k & (k - 1)) == 0) {
                    char detail[96];
                    std::snprintf(detail, sizeof(detail), "%s with a translated console pipeline; total=%llu", what,
                                  static_cast<unsigned long long>(k));
                    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "console_draw", detail);
                }
                return false;
            }
        }
    }
    static std::atomic<uint64_t> skipped{0};
    const uint64_t n = ++skipped;
    if ((n & (n - 1)) == 0) {   // 1, 2, 4, 8, ...: enough to follow without flooding the log
        char detail[96];
        std::snprintf(detail, sizeof(detail), "%s with a null pipeline bound; total skipped=%llu", what,
                      static_cast<unsigned long long>(n));
        bx_log_emit(BX_LOG_WARN, "d3d12_xs", "null_render_skip", detail);
    }
    return true;
}

/* `placeholder`: return the null pipeline whatever BX_NULL_RENDER says (refused compute pipelines,
   see create_compute). */
HRESULT refused(ID3D12Device* device, HRESULT hr, const char* kind, REFIID riid, void** ppv,
                std::shared_ptr<BxConsolePipeline> console = nullptr, bool placeholder = false) {
    char detail[128];
    std::snprintf(detail, sizeof(detail), "%s pipeline refused hr=0x%08lx%s", kind, static_cast<unsigned long>(hr),
                  console ? "; kept for translation at first draw"
                          : null_render_enabled() || placeholder ? "; null pipeline returned" : "");
    bx_log_emit(BX_LOG_WARN, "d3d12_xs", "pipeline_refused", detail);
    if ((!null_render_enabled() && !console && !placeholder) || !ppv) return hr;
    auto* null_pso = new (std::nothrow) NullPipelineState(device);
    if (!null_pso) return E_OUTOFMEMORY;
    null_pso->console = std::move(console);
    {
        std::lock_guard<std::mutex> guard(g_lock);
        if (!push(g_nulls, g_null_count, g_null_capacity, null_pso)) {
            null_pso->Release();
            return E_OUTOFMEMORY;
        }
    }
    *ppv = static_cast<ID3D12PipelineState*>(null_pso);
    return bx_xbox_wrap_result(S_OK, riid, ppv);
}

HRESULT refused_always_fail(HRESULT hr, const char* kind) {
    char detail[128];
    std::snprintf(detail, sizeof(detail), "%s pipeline refused hr=0x%08lx", kind, static_cast<unsigned long>(hr));
    bx_log_emit(BX_LOG_WARN, "d3d12_xs", "pipeline_refused", detail);
    return hr;
}

void log_extended(const char* kind, UINT count) {
    if (!count) return;
    char detail[96];
    std::snprintf(detail, sizeof(detail), "%s: %u extended description(s) not applied", kind, count);
    bx_log_emit(BX_LOG_WARN, "d3d12_xs", "pipeline_extended_desc", detail);
}

/*
 * A compute pipeline the host cannot make (console compute shaders are not translated yet, #746)
 * comes back as the null pipeline, logged, not as a failure: on the console the call does not fail,
 * and the target build keeps the shader program it was making for the pipeline even when it does,
 * with no pipeline in it; its next dispatch through that program reads inside the missing pipeline
 * and the title exits (#722). Dispatches with the null pipeline are skipped and logged
 * (null_render_skip), as every dispatch of untranslated compute is today. Serialized and derived
 * pipelines still fail (refused_always_fail), so a title creates them from shaders instead.
 */
/*
 * [numthreads] of compute pipelines, for DispatchX with USE_THREAD_DIMENSIONS (thread counts, not
 * group counts). A DXIL container's PSV0 part carries it: a uint32 size, then PSVRuntimeInfo, whose
 * version 2 adds NumThreadsX/Y/Z at byte 36 (after the 36 bytes of PSVRuntimeInfo1; public DXC
 * DxilPipelineStateValidation.h, MIT; noted for console containers on #755).
 */
bool psv0_numthreads(const void* bytes, size_t len, std::array<UINT, 3>* out) {
    const auto* b = static_cast<const uint8_t*>(bytes);
    auto u32 = [&](size_t at) {
        uint32_t v = 0;
        std::memcpy(&v, b + at, 4);
        return v;
    };
    if (!b || len < 32 || std::memcmp(b, "DXBC", 4) != 0) return false;
    const uint32_t count = u32(28);
    if (count > 64 || 32 + 4ull * count > len) return false;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t at = u32(32 + 4 * i);
        if (at + 8ull > len || std::memcmp(b + at, "PSV0", 4) != 0) continue;
        const uint32_t size = u32(at + 4);
        if (at + 8ull + size > len || size < 4) return false;
        const uint32_t info = u32(at + 8);
        if (info < 48 || 4ull + 48 > size) return false;
        const size_t base = at + 12;
        (*out)[0] = u32(base + 36);
        (*out)[1] = u32(base + 40);
        (*out)[2] = u32(base + 44);
        return (*out)[0] && (*out)[1] && (*out)[2];
    }
    return false;
}

HRESULT create_compute(void* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID riid, void** ppv) {
    if (!desc || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    auto* device = bx_xbox_host<ID3D12Device>(self);
    BxShaderGate gate;
    D3D12_COMPUTE_PIPELINE_STATE_DESC admitted = *desc;
    admitted.pRootSignature = bx_xbox_unwrap_as(desc->pRootSignature);
    HRESULT hr = gate.admit("compute", "CS", desc->CS, admitted.CS);
    if (SUCCEEDED(hr)) hr = device->CreateComputePipelineState(&admitted, riid, ppv);
    if (FAILED(hr)) {
        return refused(device, hr, "compute", riid, ppv,
                       bx_console_compute_pipeline_create(device, admitted.pRootSignature, desc->CS), true);
    }
    std::array<UINT, 3> threads{};
    if (*ppv && psv0_numthreads(desc->CS.pShaderBytecode, desc->CS.BytecodeLength, &threads)) {
        std::lock_guard<std::mutex> guard(g_threads_lock);
        g_pipeline_threads[*ppv] = threads;
    }
    return bx_xbox_wrap_result(hr, riid, ppv);
}

/* The console's pipeline topology types for rectangle and quad lists
   (D3D12XBOX_PRIMITIVE_TOPOLOGY_TYPE_RECT = 19, _QUAD = 32) are drawn with triangles on the host. */
D3D12_PRIMITIVE_TOPOLOGY_TYPE host_topology_type(D3D12_PRIMITIVE_TOPOLOGY_TYPE type) {
    return type > D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE : type;
}

/* Console-only formats in a pipeline's vertex input (console_formats.h). When one is present the
   elements are copied into `host` and `layout` points at the copy, which must outlive the host call. */
void host_input_layout(D3D12_INPUT_LAYOUT_DESC& layout, std::vector<D3D12_INPUT_ELEMENT_DESC>& host, const char* where) {
    if (!layout.pInputElementDescs) return;
    bool console = false;
    for (UINT k = 0; k < layout.NumElements && !console; ++k) console = bx_is_console_only_format(layout.pInputElementDescs[k].Format);
    if (!console) return;
    host.assign(layout.pInputElementDescs, layout.pInputElementDescs + layout.NumElements);
    for (D3D12_INPUT_ELEMENT_DESC& e : host) e.Format = bx_host_format(e.Format, where);
    layout.pInputElementDescs = host.data();
}

/* Console-only formats in a stream's render-target, depth-stencil and vertex-input subobjects. */
void host_stream_formats(std::vector<uint8_t>& stream, std::vector<D3D12_INPUT_ELEMENT_DESC>& elements) {
    constexpr const char* kWhere = "CreatePipelineState";
    const size_t rt_at = bx_stream_payload(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS);
    if (rt_at != SIZE_MAX) {
        D3D12_RT_FORMAT_ARRAY formats{};
        std::memcpy(&formats, &stream[rt_at], sizeof(formats));
        for (DXGI_FORMAT& f : formats.RTFormats) f = bx_host_rt_format(f);
        std::memcpy(&stream[rt_at], &formats, sizeof(formats));
    }
    const size_t ds_at = bx_stream_payload(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT);
    if (ds_at != SIZE_MAX) {
        DXGI_FORMAT depth{};
        std::memcpy(&depth, &stream[ds_at], sizeof(depth));
        depth = bx_host_format(depth, kWhere);
        std::memcpy(&stream[ds_at], &depth, sizeof(depth));
    }
    const size_t layout_at = bx_stream_payload(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT);
    if (layout_at != SIZE_MAX) {
        D3D12_INPUT_LAYOUT_DESC layout{};
        std::memcpy(&layout, &stream[layout_at], sizeof(layout));
        host_input_layout(layout, elements, kWhere);
        std::memcpy(&stream[layout_at], &layout, sizeof(layout));
    }
}

HRESULT create_graphics(void* self, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** ppv) {
    if (!desc || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    auto* device = bx_xbox_host<ID3D12Device>(self);
    BxShaderGate gate;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC admitted = *desc;
    admitted.pRootSignature = bx_xbox_unwrap_as(desc->pRootSignature);
    HRESULT hr = gate.admit("graphics", "VS", desc->VS, admitted.VS);
    if (SUCCEEDED(hr)) hr = gate.admit("graphics", "PS", desc->PS, admitted.PS);
    if (SUCCEEDED(hr)) hr = gate.admit("graphics", "DS", desc->DS, admitted.DS);
    if (SUCCEEDED(hr)) hr = gate.admit("graphics", "HS", desc->HS, admitted.HS);
    if (SUCCEEDED(hr)) hr = gate.admit("graphics", "GS", desc->GS, admitted.GS);
    admitted.PrimitiveTopologyType = host_topology_type(desc->PrimitiveTopologyType);
    bx_host_rasterizer(device, admitted.RasterizerState, "CreateGraphicsPipelineState");
    for (DXGI_FORMAT& f : admitted.RTVFormats) f = bx_host_rt_format(f);
    admitted.DSVFormat = bx_host_format(admitted.DSVFormat, "CreateGraphicsPipelineState");
    std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
    host_input_layout(admitted.InputLayout, elements, "CreateGraphicsPipelineState");
    if (SUCCEEDED(hr)) hr = device->CreateGraphicsPipelineState(&admitted, riid, ppv);
    if (FAILED(hr)) return refused(device, hr, "graphics", riid, ppv);
    bx_xbox_rect_pipeline_created(static_cast<ID3D12PipelineState*>(*ppv), desc->InputLayout.pInputElementDescs,
                                  desc->InputLayout.NumElements);
    return bx_xbox_wrap_result(hr, riid, ppv);
}

HRESULT create_stream(void* self, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** ppv) {
    if (!desc || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    auto* device = bx_xbox_host<ID3D12Device2>(self);
    std::vector<uint8_t> stream;
    std::vector<size_t> offsets;
    std::vector<const char*> names;
    size_t root_offset = SIZE_MAX;
    HRESULT hr = copy_stream(*desc, stream, offsets, names, &root_offset);
    if (FAILED(hr)) {
        char detail[96];
        std::snprintf(detail, sizeof(detail), "stream of %llu bytes not parsed (unknown or console subobject?)",
                      static_cast<unsigned long long>(desc->SizeInBytes));
        bx_log_emit(BX_LOG_WARN, "d3d12_xs", "pso_stream", detail);
        return refused(device, hr, "stream", riid, ppv);
    }
    if (root_offset != SIZE_MAX) {
        ID3D12RootSignature* root = nullptr;
        std::memcpy(&root, &stream[root_offset], sizeof(root));
        root = bx_xbox_unwrap_as(root);
        std::memcpy(&stream[root_offset], &root, sizeof(root));
    }
    BxShaderGate gate;
    for (size_t i = 0; i < offsets.size() && SUCCEEDED(hr); ++i) {
        D3D12_SHADER_BYTECODE in{};
        std::memcpy(&in, &stream[offsets[i]], sizeof(in));
        D3D12_SHADER_BYTECODE out = in;
        hr = gate.admit("stream", names[i], in, out);
        if (SUCCEEDED(hr)) std::memcpy(&stream[offsets[i]], &out, sizeof(out));
    }
    const size_t topology_at = bx_stream_payload(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY);
    if (topology_at != SIZE_MAX) {
        D3D12_PRIMITIVE_TOPOLOGY_TYPE type{};
        std::memcpy(&type, &stream[topology_at], sizeof(type));
        type = host_topology_type(type);
        std::memcpy(&stream[topology_at], &type, sizeof(type));
    }
    std::vector<D3D12_INPUT_ELEMENT_DESC> elements;   // the host vertex input, when it had console formats
    host_stream_formats(stream, elements);
    const size_t rast_at = bx_stream_payload(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER);
    if (rast_at != SIZE_MAX) {
        D3D12_RASTERIZER_DESC rast{};
        std::memcpy(&rast, &stream[rast_at], sizeof(rast));
        bx_host_rasterizer(device, rast, "CreatePipelineState");
        std::memcpy(&stream[rast_at], &rast, sizeof(rast));
    }
    // copy_stream renumbered the stream for the host and may have dropped Xbox-only records.
    const D3D12_PIPELINE_STATE_STREAM_DESC admitted{stream.size(), stream.data()};
    // The shader gate refused a stage: console code. The pair is kept for its first draw.
    if (FAILED(hr)) return refused(device, hr, "stream", riid, ppv, bx_console_pipeline_create(device, stream, offsets, names, root_offset));
    hr = device->CreatePipelineState(&admitted, riid, ppv);
    if (FAILED(hr)) return refused(device, hr, "stream", riid, ppv);
    {
        D3D12_INPUT_LAYOUT_DESC layout{};
        const size_t layout_at = bx_stream_payload(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT);
        if (layout_at != SIZE_MAX) std::memcpy(&layout, &stream[layout_at], sizeof(layout));
        bx_xbox_rect_pipeline_created(static_cast<ID3D12PipelineState*>(*ppv), layout.pInputElementDescs, layout.NumElements);
    }
    return bx_xbox_wrap_result(hr, riid, ppv);
}

} // namespace

extern "C" HRESULT STDMETHODCALLTYPE bx_xbox_device_create_pipeline_state(void* self, const D3D12_PIPELINE_STATE_STREAM_DESC* desc,
                                                                         REFIID riid, void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreatePipelineState");
    return create_stream(self, desc, riid, ppv);
}

bool bx_xbox_pipeline_is_null(ID3D12PipelineState* title) {
    bool is_null = false;
    host_pipeline(title, &is_null);
    return is_null;
}

void bx_xbox_pipeline_forget(IUnknown* host) {
    {
        std::lock_guard<std::mutex> threads(g_threads_lock);
        g_pipeline_threads.erase(host);
    }
    std::lock_guard<std::mutex> guard(g_lock);
    erase(g_nulls, g_null_count, static_cast<NullPipelineState*>(static_cast<void*>(host)));
}

void bx_xbox_list_forget(IUnknown* host) {
    forget_mesh_indirect(host);
    {
        std::lock_guard<std::mutex> threads(g_threads_lock);
        g_list_pipeline.erase(host);
    }
    bx_xbox_rect_list_forget(static_cast<ID3D12GraphicsCommandList*>(static_cast<void*>(host)));
    bx_console_list_forget(static_cast<ID3D12GraphicsCommandList*>(static_cast<void*>(host)));
    bx_console_descriptors_reset(static_cast<ID3D12GraphicsCommandList*>(static_cast<void*>(host)));
    bx_xbox_list_heaps_forget(static_cast<ID3D12GraphicsCommandList*>(static_cast<void*>(host)));
    std::lock_guard<std::mutex> guard(g_lock);
    g_list_console.erase(host);
    erase(g_lists, g_list_count, static_cast<ID3D12GraphicsCommandList*>(static_cast<void*>(host)));
}

extern "C" {

void STDMETHODCALLTYPE bx_xbox_list_ia_set_primitive_topology(void* self, D3D12_PRIMITIVE_TOPOLOGY topology) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "IASetPrimitiveTopology");
    auto* list = bx_xbox_host<ID3D12GraphicsCommandList>(self);
    list->IASetPrimitiveTopology(bx_xbox_rect_note_topology(list, topology));
}

void STDMETHODCALLTYPE bx_xbox_list_set_graphics_root_descriptor_table(void* self, UINT param, D3D12_GPU_DESCRIPTOR_HANDLE base) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "SetGraphicsRootDescriptorTable");
    auto* list = bx_xbox_host<ID3D12GraphicsCommandList>(self);
    bx_console_note_table(list, param, base.ptr);
    list->SetGraphicsRootDescriptorTable(param, bx_xbox_host_gpu_handle(base));
}

void STDMETHODCALLTYPE bx_xbox_list_set_compute_root_descriptor_table(void* self, UINT param, D3D12_GPU_DESCRIPTOR_HANDLE base) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "SetComputeRootDescriptorTable");
    auto* list = bx_xbox_host<ID3D12GraphicsCommandList>(self);
    bx_console_note_compute_table(list, param, base.ptr);
    list->SetComputeRootDescriptorTable(param, bx_xbox_host_gpu_handle(base));
}

HRESULT STDMETHODCALLTYPE bx_xbox_device_create_compute_pipeline_state(void* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,
                                                                       REFIID riid, void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreateComputePipelineState");
    return create_compute(self, desc, riid, ppv);
}

HRESULT STDMETHODCALLTYPE bx_xbox_device_create_graphics_pipeline_state(void* self, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc,
                                                                        REFIID riid, void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreateGraphicsPipelineState");
    return create_graphics(self, desc, riid, ppv);
}

HRESULT STDMETHODCALLTYPE bx_xbox_device_create_compute_pipeline_state_x(void* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,
                                                                         UINT extended_count, const void*, REFIID riid,
                                                                         void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreateComputePipelineStateX");
    log_extended("CreateComputePipelineStateX", extended_count);
    return create_compute(self, desc, riid, ppv);
}

HRESULT STDMETHODCALLTYPE bx_xbox_device_create_graphics_pipeline_state_x(void* self, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc,
                                                                          UINT extended_count, const void*, REFIID riid,
                                                                          void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreateGraphicsPipelineStateX");
    log_extended("CreateGraphicsPipelineStateX", extended_count);
    return create_graphics(self, desc, riid, ppv);
}

void STDMETHODCALLTYPE bx_xbox_list_set_pipeline_state(void* self, ID3D12PipelineState* pso) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "SetPipelineState");
    auto* list = bx_xbox_host<ID3D12GraphicsCommandList>(self);
    bool is_null = false;
    std::shared_ptr<BxConsolePipeline> console;
    ID3D12PipelineState* host = host_pipeline(pso, &is_null, &console);
    set_list_null(list, is_null, std::move(console));
    bx_xbox_rect_note_pipeline(list, host);
    {
        std::lock_guard<std::mutex> guard(g_threads_lock);
        g_list_pipeline[list] = is_null ? nullptr : host;
    }
    if (!is_null) list->SetPipelineState(host);
}

HRESULT STDMETHODCALLTYPE bx_xbox_list_reset(void* self, ID3D12CommandAllocator* allocator, ID3D12PipelineState* pso) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "Reset");
    auto* list = bx_xbox_host<ID3D12GraphicsCommandList>(self);
    bool is_null = false;
    std::shared_ptr<BxConsolePipeline> console;
    ID3D12PipelineState* host = host_pipeline(pso, &is_null, &console);
    set_list_null(list, is_null, std::move(console));
    bx_console_descriptors_reset(list);
    bx_xbox_list_heaps_forget(list);
    bx_xbox_bound_memory_reset(list);
    bx_xbox_rect_list_reset(list, host);
    bx_xbox_list_note_allocator(list, bx_xbox_unwrap_as(allocator));
    const HRESULT hr = list->Reset(bx_xbox_unwrap_as(allocator), host);
    if (SUCCEEDED(hr)) {
        forget_mesh_indirect(list);
        bx_xbox_gpu_writes_reset(list);
    }
    return hr;
}

void STDMETHODCALLTYPE bx_xbox_list_draw_instanced(void* self, UINT vertices, UINT instances, UINT first_vertex,
                                                   UINT first_instance) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "DrawInstanced");
    auto* list = bx_xbox_host<ID3D12GraphicsCommandList>(self);
    if (list_skips(list, "DrawInstanced", true)) return;
    if (!bx_xbox_draw_rect_list(list, vertices, instances, first_vertex, first_instance)) {
        list->DrawInstanced(vertices, instances, first_vertex, first_instance);
    }
}

void STDMETHODCALLTYPE bx_xbox_list_draw_indexed_instanced(void* self, UINT indices, UINT instances, UINT first_index,
                                                           INT base_vertex, UINT first_instance) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "DrawIndexedInstanced");
    auto* list = bx_xbox_host<ID3D12GraphicsCommandList>(self);
    if (list_skips(list, "DrawIndexedInstanced", true)) return;
    if (bx_xbox_rect_list_bound(list)) {
        BX_STUB_LOG("d3d12_xs.dll", "DrawIndexedInstanced(rectangle list)");
        return;
    }
    list->DrawIndexedInstanced(indices, instances, first_index, base_vertex, first_instance);
}

void STDMETHODCALLTYPE bx_xbox_list_dispatch(void* self, UINT x, UINT y, UINT z) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "Dispatch");
    auto* list = bx_xbox_host<ID3D12GraphicsCommandList>(self);
    if (!list_skips(list, "Dispatch", false, true)) list->Dispatch(x, y, z);
}

/* DispatchX (GDK d3d12_xs.h): Dispatch plus D3D12XBOX_DISPATCH_FLAGS. Most flags steer the
   console's wave launch (start at 0,0,0, ordered append, out-of-order waves, vector L1), which the
   host does not have, so the dispatch is the PC one. USE_THREAD_DIMENSIONS (0x20) makes the counts
   thread counts; turning them into group counts needs the bound shader's [numthreads], which this
   layer does not know, so such a dispatch is skipped and logged rather than run with the wrong size. */
void STDMETHODCALLTYPE bx_xbox_list_dispatch_x(void* self, UINT x, UINT y, UINT z, UINT flags) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "DispatchX");
    auto* list = bx_xbox_host<ID3D12GraphicsCommandList>(self);
    if (list_skips(list, "DispatchX", false, true)) return;
    constexpr UINT kUseThreadDimensions = 0x20;
    if (flags & kUseThreadDimensions) {
        // Thread counts: groups = ceil(threads / [numthreads]) of the bound pipeline.
        std::array<UINT, 3> n{};
        bool known = false;
        {
            std::lock_guard<std::mutex> guard(g_threads_lock);
            auto bound = g_list_pipeline.find(list);
            if (bound != g_list_pipeline.end() && bound->second) {
                auto t = g_pipeline_threads.find(bound->second);
                if (t != g_pipeline_threads.end()) {
                    n = t->second;
                    known = true;
                }
            }
        }
        if (!known) {
            BX_STUB_LOG("d3d12_xs.dll", "DispatchX(thread dimensions, [numthreads] unknown)");
            return;
        }
        x = (x + n[0] - 1) / n[0];
        y = (y + n[1] - 1) / n[1];
        z = (z + n[2] - 1) / n[2];
        // A partial last group runs whole: its extra threads are not masked (the shader's own bounds
        // checks, if any, apply).
    }
    // Every flag the GDK header defines. Other than the thread dimensions they tune how the console
    // GPU launches and caches waves (ordering, ordered append, volatile L1 lines, wave size) and have
    // no host equivalent.
    constexpr UINT kKnown = 0x04 | 0x08 | 0x10 | kUseThreadDimensions | 0x40 | 0x80 | 0x200 | 0x400 | 0x800 | 0x8000;
    if (flags & ~kKnown) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) {
            char detail[96];
            std::snprintf(detail, sizeof(detail), "DispatchX flags 0x%x include bits this layer does not know; dispatched as Dispatch", flags);
            bx_log_emit(BX_LOG_WARN, "d3d12_xs", "dispatch_x", detail);
        }
    }
    list->Dispatch(x, y, z);
}

/* DispatchMesh on an Xbox-layout list. A console mesh pipeline bound to the list is translated
   and its host pipeline bound first, as for a draw (#814). */
void STDMETHODCALLTYPE bx_xbox_list_dispatch_mesh(void* self, UINT x, UINT y, UINT z) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "DispatchMesh");
    auto* list = bx_xbox_host<ID3D12GraphicsCommandList>(self);
    if (list_skips(list, "DispatchMesh", true)) return;
    bx_xbox_host<ID3D12GraphicsCommandList6>(self)->DispatchMesh(x, y, z);
}

/* DispatchMeshX (GDK d3d12_xs.h, Xbox slot 100). An indirect record supplies X
   at execution time. Without one, X comes from the call. */
void STDMETHODCALLTYPE bx_xbox_list_dispatch_mesh_x(void* self, UINT groups_x, UINT64 flags, UINT64 indirect_args,
                                                    UINT64 payload) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "DispatchMeshX");
    auto* list = bx_xbox_host<ID3D12GraphicsCommandList>(self);
    constexpr UINT kMaxGroups = 65535;   // D3D12: ThreadGroupCountX of DispatchMesh
    if (!indirect_args && groups_x > kMaxGroups) {
        BX_STUB_LOG("d3d12_xs.dll", "DispatchMeshX(more than 65535 groups)");
        return;
    }
    if (list_skips(list, "DispatchMeshX", true)) return;
    if (flags || payload) {
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 4) {
            char detail[160];
            std::snprintf(detail, sizeof(detail),
                          "DispatchMeshX flags 0x%llx, payload address %s: not applied",
                          static_cast<unsigned long long>(flags), payload ? "set" : "none");
            bx_log_emit(BX_LOG_WARN, "d3d12_xs", "dispatch_mesh_x", detail);
        }
    }
    if (indirect_args) {
        dispatch_mesh_indirect(list, indirect_args);
    } else if (groups_x) {
        bx_xbox_host<ID3D12GraphicsCommandList6>(self)->DispatchMesh(groups_x, 1, 1);
    }
}

/* CopyResourceX (GDK d3d12_xs.h): CopyResource plus D3D12XBOX_COPY_FLAGS, which steer the console's
   compression metadata only, as for CopyTextureRegionX. */
void STDMETHODCALLTYPE bx_xbox_list_copy_resource_x(void* self, ID3D12Resource* dst, ID3D12Resource* src, UINT flags) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "CopyResourceX");
    if (flags) {
        // D3D12XBOX_COPY_FLAGS ask for console-side decompression, resummarizing or sample-to-red
        // copies, which a plain host copy does not perform.
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 4) {
            char detail[96];
            std::snprintf(detail, sizeof(detail), "CopyResourceX flags 0x%x are not applied; copied as CopyResource", flags);
            bx_log_emit(BX_LOG_WARN, "d3d12_xs", "copy_resource_x", detail);
        }
    }
    if (bx_xbox_copy_unified_buffers(bx_xbox_host<ID3D12GraphicsCommandList>(self), bx_xbox_unwrap_as<ID3D12Resource>(dst),
                                     bx_xbox_unwrap_as<ID3D12Resource>(src))) {
        return;
    }
    bx_xbox_host<ID3D12GraphicsCommandList>(self)->CopyResource(bx_xbox_unwrap_as<ID3D12Resource>(dst),
                                                                bx_xbox_unwrap_as<ID3D12Resource>(src));
}

namespace {

/* Indirect arguments in title memory (#824).
 *
 * On the console the GPU reads an ExecuteIndirect's arguments (and its count) from the title's
 * memory when the command executes. With unified title memory (unified_memory.h) the argument
 * buffer is that memory, so the contract holds by itself. But a host GPU that reads indirect
 * arguments straight from a buffer over imported memory was observed not to finish the list
 * (Mullion, target build: a 16-group dispatch whose arguments read (16, 1, 1) never completed;
 * the same work as a direct Dispatch did). So the list first copies the argument range, and the
 * count, into a buffer of this layer's own, on the GPU and in the same list, and the host reads
 * them from there. The copy executes where the title's command does, so arguments written by
 * earlier GPU work are the ones read, as on the console.
 *
 * The buffer is a ring of 256-byte-aligned slots. A slot is reused after the ring wraps (4 MiB,
 * 16,384 single dispatches); work that old is assumed finished. */
std::mutex g_signature_lock;
std::unordered_map<const void*, UINT> g_signature_strides;   // host command signature -> ByteStride

constexpr uint64_t kIndirectRingBytes = 4ull << 20;
constexpr uint64_t kIndirectSlotAlign = 256;
std::mutex g_ring_lock;
ID3D12Resource* g_ring = nullptr;   // never released: lists recorded against it may still run
uint64_t g_ring_next = 0;

UINT signature_stride(ID3D12CommandSignature* host) {
    std::lock_guard<std::mutex> guard(g_signature_lock);
    auto it = g_signature_strides.find(host);
    return it == g_signature_strides.end() ? 0 : it->second;
}

/* A slot of `bytes` in the ring, or false (no device, no ring, or too large for it). */
bool ring_slot(ID3D12GraphicsCommandList* list, uint64_t bytes, ID3D12Resource** ring, uint64_t* offset) {
    const uint64_t size = (bytes + kIndirectSlotAlign - 1) & ~(kIndirectSlotAlign - 1);
    if (!size || size > kIndirectRingBytes / 8) return false;
    std::lock_guard<std::mutex> guard(g_ring_lock);
    if (!g_ring) {
        ID3D12Device* device = nullptr;
        if (FAILED(list->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device))) || !device) return false;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = kIndirectRingBytes;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        const HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                           __uuidof(ID3D12Resource), reinterpret_cast<void**>(&g_ring));
        device->Release();
        if (FAILED(hr) || !g_ring) {
            g_ring = nullptr;
            bx_xbox_log_host_failure("XboxGraphicsCommandList", "ExecuteIndirect(argument buffer)", hr);
            return false;
        }
    }
    if (g_ring_next + size > kIndirectRingBytes) g_ring_next = 0;
    *ring = g_ring;
    *offset = g_ring_next;
    g_ring_next += size;
    return true;
}

/* ExecuteIndirect with its arguments (and count) copied into the ring first, when either lies in
   a buffer that is title memory. False when it does not apply; the caller then forwards as is. */
bool execute_indirect_from_ring(ID3D12GraphicsCommandList* list, ID3D12CommandSignature* signature, UINT max_commands,
                                ID3D12Resource* arguments, UINT64 arguments_offset, ID3D12Resource* count, UINT64 count_offset) {
    if (!arguments || !max_commands) return false;
    const bool shared = bx_xbox_unified_buffer(arguments, nullptr, nullptr, nullptr) ||
                        (count && bx_xbox_unified_buffer(count, nullptr, nullptr, nullptr));
    if (!shared) return false;
    // BX_INDIRECT_COPY=0 lets the host read the arguments where they are, to measure the host's own
    // behaviour for a report upstream (#824). Not for runs: the target build stalls without the copy.
    static const bool copy = [] {
        char v[4] = {};
        const bool off = GetEnvironmentVariableA("BX_INDIRECT_COPY", v, sizeof(v)) > 0 && v[0] == '0';
        if (off) bx_log_emit(BX_LOG_WARN, "d3d12_xs", "indirect_arguments", "BX_INDIRECT_COPY=0: the host reads arguments in title memory directly");
        return !off;
    }();
    if (!copy) return false;
    const UINT stride = signature_stride(signature);
    if (!stride) return false;
    const uint64_t bytes = static_cast<uint64_t>(stride) * max_commands;
    const uint64_t count_at = (bytes + kIndirectSlotAlign - 1) & ~(kIndirectSlotAlign - 1);
    ID3D12Resource* ring = nullptr;
    uint64_t base = 0;
    if (!ring_slot(list, count ? count_at + sizeof(UINT) : bytes, &ring, &base)) return false;
    // Both buffers are resolved where their pages are now (#866); the copy of the arguments stops
    // at the end of the title's buffer (a count may limit the commands to those it holds).
    UINT64 copied = bytes;
    D3D12_RESOURCE_DESC desc{};
    if (bx_xbox_unified_buffer(arguments, nullptr, &desc, nullptr) && arguments_offset < desc.Width &&
        copied > desc.Width - arguments_offset) {
        copied = desc.Width - arguments_offset;
    }
    if (!bx_xbox_resolve_buffer(arguments, arguments_offset, copied) ||
        (count && !bx_xbox_resolve_buffer(count, count_offset, sizeof(UINT)))) {
        bx_xbox_log_unresolved_buffer("ExecuteIndirect skipped");
        return true;
    }
    // The arguments may have been written through another host buffer over the same title memory
    // since the title's last barrier (xbox_facade.h, bx_xbox_alias_barriers).
    if (bx_xbox_alias_barriers()) bx_xbox_record_alias_barrier(list, BxAliasSite::BeforeIndirectCopy);
    // The ring is COMMON between commands: the copies promote it to COPY_DEST.
    list->CopyBufferRegion(ring, base, arguments, arguments_offset, copied);
    if (count) list->CopyBufferRegion(ring, base + count_at, count, count_offset, sizeof(UINT));
    transition(list, ring, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    // Only whole commands that were copied run: the rest of the slot holds an earlier call's
    // arguments (a title naming commands past its buffer is invalid input; review of #871).
    const UINT commands = static_cast<UINT>(std::min<uint64_t>(max_commands, copied / stride));
    list->ExecuteIndirect(signature, commands, ring, base, count ? ring : nullptr, count ? base + count_at : 0);
    transition(list, ring, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COMMON);
    static std::atomic<uint64_t> n{0};
    const uint64_t k = ++n;
    if ((k & (k - 1)) == 0) {
        char detail[160];
        std::snprintf(detail, sizeof(detail),
                      "arguments in title memory (%llu bytes%s) are copied into this layer's buffer before the host reads them; total=%llu",
                      static_cast<unsigned long long>(bytes), count ? " and a count" : "", static_cast<unsigned long long>(k));
        bx_log_emit(BX_LOG_INFO, "d3d12_xs", "indirect_arguments", detail);
    }
    return true;
}

} // namespace

void STDMETHODCALLTYPE bx_xbox_list_execute_indirect(void* self, ID3D12CommandSignature* signature, UINT max_commands,
                                                     ID3D12Resource* arguments, UINT64 arguments_offset,
                                                     ID3D12Resource* count, UINT64 count_offset) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "ExecuteIndirect");
    auto* list = bx_xbox_host<ID3D12GraphicsCommandList>(self);
    if (list_skips(list, "ExecuteIndirect", true, true)) return;
    ID3D12Resource* host_arguments = bx_xbox_unwrap_as(arguments);
    ID3D12Resource* host_count = bx_xbox_unwrap_as(count);
    ID3D12CommandSignature* host_signature = bx_xbox_unwrap_as(signature);
    if (execute_indirect_from_ring(list, host_signature, max_commands, host_arguments, arguments_offset, host_count, count_offset)) {
        return;
    }
    list->ExecuteIndirect(bx_xbox_unwrap_as(signature), max_commands, host_arguments,
                          arguments_offset + bx_xbox_buffer_bias(host_arguments), host_count,
                          count_offset + bx_xbox_buffer_bias(host_count));
}

} // extern "C"

extern "C" HRESULT STDMETHODCALLTYPE bx_xbox_device_create_root_signature(void* self, UINT node_mask, const void* blob, SIZE_T size,
                                                                         REFIID riid, void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreateRootSignature");
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    const HRESULT hr = bx_console_create_root_signature(bx_xbox_host<ID3D12Device>(self), node_mask, blob, size, riid, ppv);
    if (FAILED(hr)) bx_xbox_log_host_failure("XboxDevice", "CreateRootSignature", hr);
    return bx_xbox_wrap_result(hr, riid, ppv);
}

extern "C" HRESULT STDMETHODCALLTYPE bx_xbox_device_create_command_signature(void* self, const D3D12_COMMAND_SIGNATURE_DESC* desc,
                                                                            ID3D12RootSignature* root, REFIID riid, void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreateCommandSignature");
    if (!desc || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    // D3D12XBOX_INDIRECT_ARGUMENT_TYPE_* values start at 100 and have no PC equivalent, except
    // DISPATCH_SINGLE / DISPATCH_L2 (105): a dispatch whose arguments are D3D12_DISPATCH_ARGUMENTS
    // and whose D3D12XBOX_DISPATCH_FLAGS are a direct parameter (authorized GDK documentation), so
    // the host gets D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH. The flags are cache hints and are dropped.
    constexpr int kFirstXboxArgument = 100;
    constexpr int kXboxDispatchSingle = 105;
    constexpr UINT kMaxArguments = 32;
    D3D12_INDIRECT_ARGUMENT_DESC host_args[kMaxArguments] = {};
    char types[160] = {};
    size_t used = 0;
    bool console_only = desc->NumArgumentDescs > kMaxArguments;
    for (UINT i = 0; i < desc->NumArgumentDescs && i < kMaxArguments && desc->pArgumentDescs; ++i) {
        const int type = static_cast<int>(desc->pArgumentDescs[i].Type);
        host_args[i] = desc->pArgumentDescs[i];
        if (type == kXboxDispatchSingle) {
            host_args[i] = {};
            host_args[i].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        } else if (type >= kFirstXboxArgument) {
            console_only = true;
        }
        if (used < sizeof(types) - 8) used += std::snprintf(types + used, sizeof(types) - used, "%s%d", i ? "," : "", type);
    }
    D3D12_COMMAND_SIGNATURE_DESC host_desc = *desc;
    host_desc.pArgumentDescs = host_args;
    auto* device = bx_xbox_host<ID3D12Device>(self);
    HRESULT hr = console_only ? E_NOTIMPL
                              : device->CreateCommandSignature(&host_desc, bx_xbox_unwrap_as(root), riid, ppv);
    char detail[256];
    std::snprintf(detail, sizeof(detail), "stride=%u args=[%s] root_signature=%d hr=0x%08lx%s", desc->ByteStride, types,
                  root ? 1 : 0, static_cast<unsigned long>(hr), console_only ? " (console argument types)" : "");
    bx_log_emit(FAILED(hr) ? BX_LOG_WARN : BX_LOG_INFO, "d3d12_xs", "command_signature", detail);
    if (SUCCEEDED(hr) && *ppv) {
        std::lock_guard<std::mutex> guard(g_signature_lock);
        g_signature_strides[*ppv] = desc->ByteStride;   // a title makes a handful; never erased
    }
    return SUCCEEDED(hr) ? bx_xbox_wrap_result(hr, riid, ppv) : hr;
}

namespace {
void log_once(std::atomic<bool>& flag, const char* event, const char* detail) {
    if (!flag.exchange(true)) bx_log_emit(BX_LOG_INFO, "d3d12_xs", event, detail);
}
} // namespace

extern "C" {

HRESULT STDMETHODCALLTYPE bx_xbox_list_reset_x(void* self, ID3D12CommandAllocator* allocator, ID3D12PipelineState* pso,
                                                UINT flags) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "ResetX");
    static std::atomic<bool> logged{false};
    if (flags) log_once(logged, "reset_x_flags", "D3D12XBOX_COMMAND_LIST_RESET_FLAGS have no host meaning; ignored");
    return bx_xbox_list_reset(self, allocator, pso);
}

// Console cache synchronisation points. The closest host D3D12 operation is a global UAV
// barrier: all prior UAV work completes before later work starts.
void STDMETHODCALLTYPE bx_xbox_list_sync_x(void* self, UINT, UINT, D3D12_GPU_VIRTUAL_ADDRESS, SIZE_T) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "SyncTopOfPipeX/SyncBottomOfPipeX");
    static std::atomic<bool> logged{false};
    log_once(logged, "sync_x", "SyncTopOfPipeX/SyncBottomOfPipeX recorded as a global UAV barrier");
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    bx_xbox_host<ID3D12GraphicsCommandList>(self)->ResourceBarrier(1, &barrier);
}

} // extern "C"

/*
 * Memory from a command allocator (#806). AllocateFromCommandAllocatorX (GDK d3d12_xs.h,
 * ID3D12GraphicsCommandList8) returns memory "with the same lifetime as the associated command
 * list" whose address "is a valid GPU pointer and may be cast to D3D12_GPU_VIRTUAL_ADDRESS"; null
 * only when memory is unavailable. The target build's ray-tracing BVH builder (the GDK's XDXR
 * builder) takes its upload buffer from it and throws when it gets null, which ended the process.
 *
 * Here the memory is plain CPU memory, carved from chunks owned by the list's command allocator.
 * Its address reaches the GPU the way any title memory does: a root buffer in plain title memory
 * gets a host buffer filled at submission (descriptor_heaps.cpp). A command allocator may only be
 * reset once the GPU has finished its lists, so its chunks are reused then, and freed with it. A
 * list whose allocator this layer did not see keeps a pool of its own until it is released.
 */
namespace {

struct AllocatorChunk {
    uint8_t* base;
    size_t size;
    size_t used;
};
std::mutex g_allocator_memory_lock;
std::unordered_map<const void*, std::vector<AllocatorChunk>> g_allocator_memory;   // allocator (or list) -> chunks
std::unordered_map<const void*, const void*> g_list_allocator;                    // host list -> host allocator
constexpr size_t kAllocatorChunkBytes = 1u << 20;
std::atomic<uint64_t> g_allocator_bytes{0};

void free_chunks_locked(const void* owner) {
    auto it = g_allocator_memory.find(owner);
    if (it == g_allocator_memory.end()) return;
    for (const AllocatorChunk& c : it->second) {
        g_allocator_bytes -= c.size;
        VirtualFree(c.base, 0, MEM_RELEASE);
    }
    g_allocator_memory.erase(it);
}

} // namespace

void bx_xbox_list_note_allocator(const void* host_list, const void* host_allocator) {
    if (!host_list || !host_allocator) return;
    std::lock_guard<std::mutex> guard(g_allocator_memory_lock);
    g_list_allocator[host_list] = host_allocator;
}

void bx_xbox_command_memory_forget(const void* host) {
    std::lock_guard<std::mutex> guard(g_allocator_memory_lock);
    free_chunks_locked(host);
    g_list_allocator.erase(host);
}

extern "C" {

void* STDMETHODCALLTYPE bx_xbox_list_allocate_from_command_allocator_x(void* self, UINT size, UINT alignment) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "AllocateFromCommandAllocatorX");
    auto* list = bx_xbox_host<ID3D12GraphicsCommandList>(self);
    const size_t align = alignment ? alignment : 16;
    if ((align & (align - 1)) != 0 || align > kAllocatorChunkBytes) {
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 4) {
            char detail[128];
            std::snprintf(detail, sizeof(detail), "alignment %u is not a power of two up to 1 MiB; null returned", alignment);
            bx_log_emit(BX_LOG_WARN, "d3d12_xs", "allocate_from_allocator", detail);
        }
        return nullptr;
    }
    std::lock_guard<std::mutex> guard(g_allocator_memory_lock);
    auto owner_it = g_list_allocator.find(list);
    const void* owner = owner_it != g_list_allocator.end() ? owner_it->second : list;
    if (owner == list) {
        static std::atomic<bool> noted{false};
        if (!noted.exchange(true)) {
            bx_log_emit(BX_LOG_WARN, "d3d12_xs", "allocate_from_allocator",
                        "a list whose command allocator was not seen: its memory is kept until the list is released");
        }
    }
    std::vector<AllocatorChunk>& chunks = g_allocator_memory[owner];
    for (AllocatorChunk& c : chunks) {
        const size_t at = (reinterpret_cast<uintptr_t>(c.base) + c.used + align - 1) / align * align - reinterpret_cast<uintptr_t>(c.base);
        if (at + size <= c.size) {
            c.used = at + size;
            return c.base + at;
        }
    }
    const size_t bytes = size + align > kAllocatorChunkBytes ? (size + align + 0xFFFF) & ~static_cast<size_t>(0xFFFF)
                                                             : kAllocatorChunkBytes;
    auto* base = static_cast<uint8_t*>(VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!base) {
        bx_log_emit(BX_LOG_WARN, "d3d12_xs", "allocate_from_allocator", "VirtualAlloc failed; null returned");
        return nullptr;
    }
    const uint64_t total = g_allocator_bytes.fetch_add(bytes) + bytes;
    const size_t at = (reinterpret_cast<uintptr_t>(base) + align - 1) / align * align - reinterpret_cast<uintptr_t>(base);
    chunks.push_back(AllocatorChunk{base, bytes, at + size});
    static std::atomic<uint64_t> made{0};
    const uint64_t n = ++made;
    if ((n & (n - 1)) == 0) {
        char detail[160];
        std::snprintf(detail, sizeof(detail), "chunk of %zu bytes for a command allocator; chunks=%llu live_bytes=%llu", bytes,
                      static_cast<unsigned long long>(n), static_cast<unsigned long long>(total));
        bx_log_emit(BX_LOG_INFO, "d3d12_xs", "allocate_from_allocator", detail);
    }
    return base + at;
}

HRESULT STDMETHODCALLTYPE bx_xbox_allocator_reset(void* self) {
    BX_D3D_TRACE("XboxCommandAllocator", "Reset");
    auto* allocator = bx_xbox_host<ID3D12CommandAllocator>(self);
    const HRESULT hr = allocator->Reset();
    if (FAILED(hr)) {
        bx_xbox_log_host_failure("XboxCommandAllocator", "Reset", hr);
        return hr;
    }
    // The GPU has finished every list recorded with this allocator: its memory can be handed out again.
    std::lock_guard<std::mutex> guard(g_allocator_memory_lock);
    auto it = g_allocator_memory.find(allocator);
    if (it != g_allocator_memory.end()) {
        for (AllocatorChunk& c : it->second) c.used = 0;
    }
    return hr;
}

void STDMETHODCALLTYPE bx_xbox_allocator_set_callback_x(void*, void* callback, UINT64) {
    BX_D3D_TRACE("XboxCommandAllocator", "SetAllocatorCallbackX");
    static std::atomic<bool> logged{false};
    if (callback) {
        log_once(logged, "allocator_callback_x",
                 "SetAllocatorCallbackX accepted; host command lists do not allocate from title memory, so it is never called");
    }
}

} // extern "C"

/*
 * DeserializeGraphics/ComputePipelineStateX create a pipeline from a serialized console pipeline
 * (console shader code), which has no host form. They always fail with E_NOTIMPL and log
 * `pipeline_refused` — even in null-render mode — so a title falls back to creating its pipelines
 * from shader containers instead of receiving a null pipeline (#669).
 */
extern "C" HRESULT STDMETHODCALLTYPE bx_xbox_device_deserialize_graphics_pipeline_state_x(void*, const void*, REFIID,
                                                                                         void** ppv) {
    BX_D3D_TRACE("XboxDevice", "DeserializeGraphicsPipelineStateX");
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    return refused_always_fail(E_NOTIMPL, "deserialized graphics (console code)");
}

extern "C" HRESULT STDMETHODCALLTYPE bx_xbox_device_deserialize_compute_pipeline_state_x(void*, const void*, REFIID,
                                                                                        void** ppv) {
    BX_D3D_TRACE("XboxDevice", "DeserializeComputePipelineStateX");
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    return refused_always_fail(E_NOTIMPL, "deserialized compute (console code)");
}

/*
 * CreateDerived{Graphics,Compute}PipelineStateX: a pipeline equal to `source` with some state
 * groups replaced. Deriving from a host pipeline needs its creation description, which this layer
 * does not keep yet. Both calls always fail with E_NOTIMPL and log `pipeline_refused` — even in
 * null-render mode — so a title falls back to creating its pipelines from shader containers
 * instead of silently receiving null pipelines (#669).
 */
namespace {
HRESULT derived(ID3D12PipelineState* source, void** ppv, const char* kind) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    const bool from_null = bx_xbox_pipeline_is_null(source);
    if (!from_null) {
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 4) {
            bx_log_emit(BX_LOG_WARN, "d3d12_xs", "pipeline_derived",
                        "deriving from a host pipeline is not implemented (its creation description is not kept)");
        }
    }
    return refused_always_fail(E_NOTIMPL, kind);
}
} // namespace

extern "C" HRESULT STDMETHODCALLTYPE bx_xbox_device_create_derived_graphics_pipeline_state_x(void*, ID3D12PipelineState* source,
                                                                                            UINT, const void*, REFIID, void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreateDerivedGraphicsPipelineStateX");
    return derived(source, ppv, "derived graphics");
}

extern "C" HRESULT STDMETHODCALLTYPE bx_xbox_device_create_derived_compute_pipeline_state_x(void*, ID3D12PipelineState* source,
                                                                                           UINT, const void*, REFIID, void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreateDerivedComputePipelineStateX");
    return derived(source, ppv, "derived compute");
}
