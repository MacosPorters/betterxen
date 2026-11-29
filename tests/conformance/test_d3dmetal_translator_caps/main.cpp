/*
 * #671: what D3DMetal does with the features translated console shaders need. Each check
 * ends in one result line, "RESULT: <check> runs-correctly | workaround | blocked", with the
 * observations it rests on:
 *
 *   1. heap_index   SM 6.6 dynamic resources: a UAV, a raw SRV, a typed SRV, a texture and a
 *                   sampler all fetched from the descriptor heaps by index. runs-correctly when
 *                   every value matches.
 *   2. wave64       A 64-lane console wave on host hardware: the host's wave width, then two
 *                   routes over a 64-thread group, through groupshared memory and through the
 *                   host's own wave operations merged across waves (ballot, prefix sum, read
 *                   lane, active sum). workaround when a route gives the 64-lane answers; the
 *                   [WaveSize(64)] attribute itself is measured by test_d3dmetal_gpu_limits.
 *   3. atomic64     Measured by test_d3dmetal_gpu_limits (typed 64-bit atomics, lock emulation);
 *                   not repeated here.
 *   4. mesh         Amplification -> mesh -> pixel into a 4x4 target: the reported mesh shader
 *                   tier, pipeline creation, and every pixel's value.
 *
 * Talks to the host d3d12.dll directly (no BetterXen shim in the path), so under
 * CrossOver/Wine with D3DMetal it measures D3DMetal. Expected values are computed here on
 * the CPU from the public HLSL/D3D12 semantics, never by the GPU.
 *
 * A check whose result is not runs-correctly is an observation, not a failure: the test exits
 * 0 when every result was reached, 1 when setup failed or the GPU hung, 77 without SM 6.6.
 */
#ifndef WIDL_EXPLICIT_AGGREGATE_RETURNS
#define WIDL_EXPLICIT_AGGREGATE_RETURNS /* call struct-returning COM methods with the real x64 ABI */
#endif
#include <windows.h>
#include <d3d12.h>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include "shaders/heap_index.h"
#include "shaders/mesh_as.h"
#include "shaders/mesh_ms.h"
#include "shaders/mesh_ps.h"
#include "shaders/wave64_emulation.h"

namespace {

constexpr uint32_t kSentinel = 0xA5A5A5A5u;
constexpr DWORD kGpuTimeoutMs = 10000;
int g_required = 0;
int g_failures = 0;

__attribute__((format(gnu_printf, 2, 3)))
bool require(bool ok, const char* fmt, ...) {
    g_required++;
    if (!ok) {
        g_failures++;
        char msg[320];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);
        std::fprintf(stderr, "FAIL: %s\n", msg);
        std::fflush(stderr);
    }
    return ok;
}

__attribute__((format(gnu_printf, 1, 2)))
void observed(const char* fmt, ...) {
    char msg[320];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    std::printf("OBSERVED: %s\n", msg);
    std::fflush(stdout);
}

unsigned long ul(HRESULT hr) { return static_cast<unsigned long>(hr); }

template <typename T>
void release(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

/* ---- D3D12 plumbing ---- */

using PFN_CreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
using PFN_Serialize = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**,
                                       ID3DBlob**);

struct Gpu {
    ID3D12Device* dev = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    UINT64 fence_value = 0;
    HANDLE event = nullptr;
    PFN_Serialize serialize = nullptr;
    bool lost = false; /* a submission timed out or the device was removed */
};

/* Close, submit, wait (bounded) and reopen the list. False on timeout or device removal. */
bool submit(Gpu& g, const char* what) {
    if (g.lost) return false;
    HRESULT hr = g.list->Close();
    if (FAILED(hr)) {
        observed("%s command list Close failed hr=0x%08lx", what, ul(hr));
        return false;
    }
    ID3D12CommandList* lists[] = {g.list};
    g.queue->ExecuteCommandLists(1, lists);
    hr = g.queue->Signal(g.fence, ++g.fence_value);
    if (FAILED(hr)) {
        observed("%s queue Signal failed hr=0x%08lx", what, ul(hr));
        g.lost = true;
        return false;
    }
    if (g.fence->GetCompletedValue() < g.fence_value) {
        hr = g.fence->SetEventOnCompletion(g.fence_value, g.event);
        if (FAILED(hr) || WaitForSingleObject(g.event, kGpuTimeoutMs) != WAIT_OBJECT_0) {
            observed("%s GPU work did not finish within %lu ms (queue considered hung; later checks skipped)", what,
                     static_cast<unsigned long>(kGpuTimeoutMs));
            g.lost = true;
            return false;
        }
    }
    if (g.fence->GetCompletedValue() == UINT64_MAX) {
        observed("%s device removed, reason hr=0x%08lx", what, ul(g.dev->GetDeviceRemovedReason()));
        g.lost = true;
        return false;
    }
    hr = g.alloc->Reset();
    if (SUCCEEDED(hr)) hr = g.list->Reset(g.alloc, nullptr);
    if (FAILED(hr)) {
        observed("%s allocator or command list Reset failed hr=0x%08lx", what, ul(hr));
        g.lost = true;
        return false;
    }
    return true;
}

/* Discards whatever is recorded in the open list without executing it (used when a
 * check fails partway through recording), so the next check starts from an empty list. */
void abandon(Gpu& g) {
    if (g.lost) return;
    g.list->Close();
    if (FAILED(g.alloc->Reset()) || FAILED(g.list->Reset(g.alloc, nullptr))) g.lost = true;
}

/* Releases a resource the GPU may have used. After a hung or removed queue the GPU may
 * still reference it, so it is deliberately leaked instead. */
template <typename T>
void drop(const Gpu& g, T*& p) {
    if (g.lost) {
        p = nullptr;
        return;
    }
    release(p);
}

ID3D12Resource* make_buffer(Gpu& g, D3D12_HEAP_TYPE heap, UINT64 size, D3D12_RESOURCE_STATES state,
                            D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = heap;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = size;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = flags;
    ID3D12Resource* r = nullptr;
    HRESULT hr = g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr,
                                                __uuidof(ID3D12Resource), reinterpret_cast<void**>(&r));
    return SUCCEEDED(hr) ? r : nullptr;
}

ID3D12Resource* make_texture(Gpu& g, UINT width, UINT height, DXGI_FORMAT format) {
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = width;
    rd.Height = height;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = format;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource* r = nullptr;
    HRESULT hr = g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&r));
    return SUCCEEDED(hr) ? r : nullptr;
}

void transition(Gpu& g, ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    g.list->ResourceBarrier(1, &b);
}

bool map_write(ID3D12Resource* r, const void* src, size_t n) {
    void* p = nullptr;
    if (FAILED(r->Map(0, nullptr, &p)) || !p) return false;
    std::memcpy(p, src, n);
    r->Unmap(0, nullptr);
    return true;
}

bool map_read(ID3D12Resource* r, void* dst, size_t n) {
    void* p = nullptr;
    D3D12_RANGE range = {0, n};
    if (FAILED(r->Map(0, &range, &p)) || !p) return false;
    std::memcpy(dst, p, n);
    D3D12_RANGE none = {0, 0};
    r->Unmap(0, &none);
    return true;
}

/* Root signature from parameters; logs and returns null on failure. */
ID3D12RootSignature* make_root(Gpu& g, const char* what, const D3D12_ROOT_PARAMETER* params, UINT count) {
    D3D12_ROOT_SIGNATURE_DESC desc = {};
    desc.NumParameters = count;
    desc.pParameters = params;
    ID3DBlob* blob = nullptr;
    ID3DBlob* err = nullptr;
    HRESULT hr = g.serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err);
    release(err);
    if (FAILED(hr)) {
        observed("%s root signature serialization failed hr=0x%08lx", what, ul(hr));
        return nullptr;
    }
    ID3D12RootSignature* rs = nullptr;
    hr = g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                    reinterpret_cast<void**>(&rs));
    release(blob);
    if (FAILED(hr)) {
        observed("%s CreateRootSignature failed hr=0x%08lx", what, ul(hr));
        return nullptr;
    }
    return rs;
}

ID3D12PipelineState* make_pipeline(Gpu& g, ID3D12RootSignature* rs, const unsigned char* code, size_t size,
                                   HRESULT* out_hr) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = rs;
    pd.CS.pShaderBytecode = code;
    pd.CS.BytecodeLength = size;
    ID3D12PipelineState* pso = nullptr;
    *out_hr = g.dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&pso));
    return SUCCEEDED(*out_hr) ? pso : nullptr;
}

D3D12_ROOT_PARAMETER root_uav(UINT reg) {
    D3D12_ROOT_PARAMETER p = {};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p.Descriptor.ShaderRegister = reg;
    p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    return p;
}

/* ---- buffer kernels: run one dispatch over a root-UAV buffer, return its words ---- */

bool run_buffer_kernel(Gpu& g, const char* what, ID3D12PipelineState* pso, ID3D12RootSignature* rs,
                       const std::vector<uint32_t>& init, UINT groups, std::vector<uint32_t>& out) {
    const UINT64 bytes = init.size() * sizeof(uint32_t);
    ID3D12Resource* up = make_buffer(g, D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource* buf = make_buffer(g, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COMMON,
                                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ID3D12Resource* rb = make_buffer(g, D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
    bool ok = up && buf && rb && map_write(up, init.data(), bytes);
    if (ok) {
        g.list->CopyBufferRegion(buf, 0, up, 0, bytes);
        transition(g, buf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        g.list->SetComputeRootSignature(rs);
        g.list->SetPipelineState(pso);
        g.list->SetComputeRootUnorderedAccessView(0, buf->GetGPUVirtualAddress());
        g.list->Dispatch(groups, 1, 1);
        transition(g, buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        g.list->CopyBufferRegion(rb, 0, buf, 0, bytes);
        ok = submit(g, what);
        out.assign(init.size(), 0);
        ok = ok && map_read(rb, out.data(), bytes);
    } else {
        observed("%s buffer creation or upload failed", what);
    }
    drop(g, up);
    drop(g, buf);
    drop(g, rb);
    return ok;
}

struct TexCopy {
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
    UINT64 total = 0;
};

TexCopy footprint(Gpu& g, ID3D12Resource* tex) {
    TexCopy t;
    D3D12_RESOURCE_DESC rd;
    tex->GetDesc(&rd);
    UINT rows = 0;
    UINT64 row_bytes = 0;
    g.dev->GetCopyableFootprints(&rd, 0, 1, 0, &t.fp, &rows, &row_bytes, &t.total);
    return t;
}

void copy_to_texture(Gpu& g, ID3D12Resource* tex, ID3D12Resource* up, const TexCopy& t) {
    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource = tex;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION src = {};
    src.pResource = up;
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint = t.fp;
    g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
}


void result(const char* check, const char* outcome, const char* why) {
    std::printf("RESULT: %s %s (%s)\n", check, outcome, why);
}

ID3D12RootSignature* make_root_flags(Gpu& g, const char* what, const D3D12_ROOT_PARAMETER* params, UINT count,
                                     D3D12_ROOT_SIGNATURE_FLAGS flags) {
    D3D12_ROOT_SIGNATURE_DESC desc = {};
    desc.NumParameters = count;
    desc.pParameters = params;
    desc.Flags = flags;
    ID3DBlob* blob = nullptr;
    ID3DBlob* err = nullptr;
    HRESULT hr = g.serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err);
    if (FAILED(hr)) {
        observed("%s root signature serialization failed hr=0x%08lx %s", what, ul(hr),
                 err ? static_cast<const char*>(err->GetBufferPointer()) : "");
        release(err);
        return nullptr;
    }
    release(err);
    ID3D12RootSignature* rs = nullptr;
    hr = g.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                    reinterpret_cast<void**>(&rs));
    release(blob);
    if (FAILED(hr)) observed("%s CreateRootSignature failed hr=0x%08lx", what, ul(hr));
    return SUCCEEDED(hr) ? rs : nullptr;
}

/* ---- 1. heap_index ---- */

void check_heap_index(Gpu& g) {
    D3D12_FEATURE_DATA_D3D12_OPTIONS o = {};
    if (SUCCEEDED(g.dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof(o)))) {
        observed("heap_index.resource_binding_tier %d", static_cast<int>(o.ResourceBindingTier));
    }
    D3D12_ROOT_PARAMETER constants = {};
    constants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    constants.Constants.ShaderRegister = 0;
    constants.Constants.Num32BitValues = 4;
    constants.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    const auto flags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(0x400 | 0x800); /* CBV_SRV_UAV_ and SAMPLER_HEAP_DIRECTLY_INDEXED */
    ID3D12RootSignature* rs = make_root_flags(g, "heap_index", &constants, 1, flags);
    if (!rs) {
        result("heap_index", "blocked", "root signature with directly indexed heaps refused");
        return;
    }
    HRESULT hr = S_OK;
    ID3D12PipelineState* pso = make_pipeline(g, rs, g_heap_index_cs, sizeof(g_heap_index_cs), &hr);
    if (!pso) {
        observed("heap_index CreateComputePipelineState hr=0x%08lx", ul(hr));
        result("heap_index", "blocked", "pipeline refused");
        release(rs);
        return;
    }

    constexpr UINT kN = 64;
    std::vector<uint32_t> raw(kN), typed(kN);
    for (UINT i = 0; i < kN; ++i) {
        raw[i] = i * 5u + 1u;
        typed[i] = 1000u + i;
    }
    const float texels[4] = {1.0f, 2.5f, 3.0f, 4.0f}; /* 2x2, row-major; texel (1,0) is 2.5 */
    const UINT64 out_bytes = (kN + 1) * 4;
    ID3D12Resource* raw_up = make_buffer(g, D3D12_HEAP_TYPE_UPLOAD, kN * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource* typed_up = make_buffer(g, D3D12_HEAP_TYPE_UPLOAD, kN * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource* outb = make_buffer(g, D3D12_HEAP_TYPE_DEFAULT, out_bytes, D3D12_RESOURCE_STATE_COMMON,
                                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ID3D12Resource* rb = make_buffer(g, D3D12_HEAP_TYPE_READBACK, out_bytes, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12Resource* tex = make_texture(g, 2, 2, DXGI_FORMAT_R32_FLOAT);
    TexCopy tc;
    ID3D12Resource* tex_up = nullptr;
    if (tex) {
        tc = footprint(g, tex);
        tex_up = make_buffer(g, D3D12_HEAP_TYPE_UPLOAD, tc.total, D3D12_RESOURCE_STATE_GENERIC_READ);
    }
    bool ok = raw_up && typed_up && outb && rb && tex && tex_up && map_write(raw_up, raw.data(), kN * 4) &&
              map_write(typed_up, typed.data(), kN * 4);
    if (ok) {
        std::vector<uint8_t> staging(tc.total, 0);
        for (UINT y = 0; y < 2; ++y) std::memcpy(&staging[tc.fp.Offset + y * tc.fp.Footprint.RowPitch], &texels[y * 2], 8);
        ok = map_write(tex_up, staging.data(), staging.size());
    }
    ID3D12DescriptorHeap* heap = nullptr;
    ID3D12DescriptorHeap* samplers = nullptr;
    if (ok) {
        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 4;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        D3D12_DESCRIPTOR_HEAP_DESC sd = hd;
        sd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
        sd.NumDescriptors = 1;
        ok = SUCCEEDED(g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&heap))) &&
             SUCCEEDED(g.dev->CreateDescriptorHeap(&sd, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&samplers)));
    }
    if (ok) {
        D3D12_CPU_DESCRIPTOR_HANDLE h;
        heap->GetCPUDescriptorHandleForHeapStart(&h);
        const UINT inc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
        ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = kN + 1;
        ud.Buffer.StructureByteStride = 4;
        g.dev->CreateUnorderedAccessView(outb, nullptr, &ud, h);
        D3D12_SHADER_RESOURCE_VIEW_DESC rd = {};
        rd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        rd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        rd.Format = DXGI_FORMAT_R32_TYPELESS;
        rd.Buffer.NumElements = kN;
        rd.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        h.ptr += inc;
        g.dev->CreateShaderResourceView(raw_up, &rd, h);
        D3D12_SHADER_RESOURCE_VIEW_DESC td = rd;
        td.Format = DXGI_FORMAT_R32_UINT;
        td.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
        h.ptr += inc;
        g.dev->CreateShaderResourceView(typed_up, &td, h);
        D3D12_SHADER_RESOURCE_VIEW_DESC xd = {};
        xd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        xd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        xd.Format = DXGI_FORMAT_R32_FLOAT;
        xd.Texture2D.MipLevels = 1;
        h.ptr += inc;
        g.dev->CreateShaderResourceView(tex, &xd, h);
        D3D12_SAMPLER_DESC smp = {};
        smp.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        smp.AddressU = smp.AddressV = smp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        smp.MaxLOD = 1000.0f;
        D3D12_CPU_DESCRIPTOR_HANDLE sh;
        samplers->GetCPUDescriptorHandleForHeapStart(&sh);
        g.dev->CreateSampler(&smp, sh);

        copy_to_texture(g, tex, tex_up, tc);
        transition(g, tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(g, outb, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ID3D12DescriptorHeap* heaps[] = {heap, samplers};
        g.list->SetDescriptorHeaps(2, heaps);
        g.list->SetComputeRootSignature(rs);
        g.list->SetPipelineState(pso);
        const UINT indices[4] = {0, 1, 2, 3};
        g.list->SetComputeRoot32BitConstants(0, 4, indices, 0);
        g.list->Dispatch(1, 1, 1);
        transition(g, outb, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        g.list->CopyBufferRegion(rb, 0, outb, 0, out_bytes);
        ok = submit(g, "heap_index");
    } else {
        observed("heap_index setup failed");
        abandon(g);
    }
    std::vector<uint32_t> out(kN + 1, kSentinel);
    if (ok) ok = map_read(rb, out.data(), out_bytes);
    if (!ok) {
        require(false, "heap_index: setup and GPU work must complete");
    } else {
        UINT wrong = 0;
        for (UINT i = 0; i < kN; ++i) wrong += out[i] != raw[i] * 3u + typed[i];
        float sampled = 0;
        std::memcpy(&sampled, &out[kN], 4);
        observed("heap_index buffers: %u of %u words wrong; first word 0x%08x (expected 0x%08x)", wrong, kN, out[0],
                 raw[0] * 3u + typed[0]);
        observed("heap_index sampler+texture: got %g (expected 2.5)", static_cast<double>(sampled));
        const bool all = wrong == 0 && sampled == 2.5f;
        result("heap_index", all ? "runs-correctly" : "blocked",
               all ? "UAV, raw and typed SRVs, texture and sampler all fetched by heap index"
                   : "values from heap-indexed descriptors are wrong");
    }
    drop(g, raw_up);
    drop(g, typed_up);
    drop(g, outb);
    drop(g, rb);
    drop(g, tex);
    drop(g, tex_up);
    drop(g, heap);
    drop(g, samplers);
    release(pso);
    release(rs);
}

/* ---- 2. wave64 ---- */

uint32_t value_of(uint32_t lane) { return (lane * 7u + 3u) & 31u; }
bool pred_of(uint32_t lane) { return ((lane * 13u + 5u) % 3u) == 0u; }

void check_wave64(Gpu& g) {
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 o1 = {};
    if (SUCCEEDED(g.dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &o1, sizeof(o1)))) {
        observed("wave64.reported WaveOps=%d WaveLaneCountMin=%u WaveLaneCountMax=%u", o1.WaveOps ? 1 : 0,
                 o1.WaveLaneCountMin, o1.WaveLaneCountMax);
    }
    D3D12_ROOT_PARAMETER params[] = {root_uav(0)};
    ID3D12RootSignature* rs = make_root(g, "wave64", params, 1);
    if (!require(rs != nullptr, "wave64 root signature")) return;
    HRESULT hr = S_OK;
    ID3D12PipelineState* pso = make_pipeline(g, rs, g_wave64_emulation_cs, sizeof(g_wave64_emulation_cs), &hr);
    if (!pso) {
        observed("wave64 CreateComputePipelineState hr=0x%08lx", ul(hr));
        result("wave64", "blocked", "emulation kernel refused");
        release(rs);
        return;
    }
    std::vector<uint32_t> out;
    const bool ran = run_buffer_kernel(g, "wave64", pso, rs, std::vector<uint32_t>(64 * 8, kSentinel), 1, out);
    release(pso);
    release(rs);
    if (!require(ran, "wave64: dispatch must complete")) return;

    /* CPU reference for a 64-lane wave. */
    uint32_t lo = 0, hi = 0, total = 0;
    for (uint32_t i = 0; i < 64; ++i) {
        if (pred_of(i)) (i < 32 ? lo : hi) |= 1u << (i & 31u);
        total += value_of(i);
    }
    UINT shared_wrong = 0, native_wrong = 0;
    uint32_t prefix = 0;
    for (uint32_t lane = 0; lane < 64; ++lane) {
        const uint32_t* o = &out[lane * 8];
        shared_wrong += o[0] != lo || o[1] != hi || o[2] != prefix || o[3] != value_of(37) || o[4] != total;
        native_wrong += o[5] != lo || o[6] != hi || o[7] != prefix;
        prefix += value_of(lane);
    }
    observed("wave64 shared route: %u of 64 lanes wrong", shared_wrong);
    observed("wave64 native route: %u of 64 lanes wrong (ballot 0x%08x%08x, expected 0x%08x%08x)", native_wrong, out[6],
             out[5], hi, lo);
    if (shared_wrong == 0 && native_wrong == 0) {
        result("wave64", "workaround", "64-lane ballot, prefix sum, read lane and sum correct through groupshared memory and through merged host waves");
    } else if (shared_wrong == 0) {
        result("wave64", "workaround", "groupshared route correct; merged host waves wrong");
    } else {
        result("wave64", "blocked", "no route gave the 64-lane answers");
    }
}

/* ---- 4. mesh ---- */

struct alignas(void*) StreamRootSig { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE; ID3D12RootSignature* rs; };
struct alignas(void*) StreamShader { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type; D3D12_SHADER_BYTECODE code; };
struct alignas(void*) StreamRtFormats { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS; D3D12_RT_FORMAT_ARRAY formats; };
struct alignas(void*) StreamRasterizer { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER; D3D12_RASTERIZER_DESC desc; };
struct MeshStream {
    StreamRootSig rs;
    StreamShader as{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS, {}};
    StreamShader ms{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, {}};
    StreamShader ps{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, {}};
    StreamRtFormats rt;
    StreamRasterizer raster;
};

void check_mesh(Gpu& g) {
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 o7 = {};
    const HRESULT qhr = g.dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &o7, sizeof(o7));
    observed("mesh.reported query hr=0x%08lx MeshShaderTier=%d", ul(qhr), SUCCEEDED(qhr) ? static_cast<int>(o7.MeshShaderTier) : -1);

    ID3D12Device2* dev2 = nullptr;
    ID3D12GraphicsCommandList6* list6 = nullptr;
    g.dev->QueryInterface(__uuidof(ID3D12Device2), reinterpret_cast<void**>(&dev2));
    g.list->QueryInterface(__uuidof(ID3D12GraphicsCommandList6), reinterpret_cast<void**>(&list6));
    observed("mesh.interfaces ID3D12Device2=%d ID3D12GraphicsCommandList6=%d", dev2 ? 1 : 0, list6 ? 1 : 0);
    ID3D12RootSignature* rs = make_root(g, "mesh", nullptr, 0);
    ID3D12PipelineState* pso = nullptr;
    HRESULT hr = E_NOINTERFACE;
    if (dev2 && rs) {
        MeshStream s;
        s.rs.rs = rs;
        s.as.code = {g_mesh_as, sizeof(g_mesh_as)};
        s.ms.code = {g_mesh_ms, sizeof(g_mesh_ms)};
        s.ps.code = {g_mesh_ps, sizeof(g_mesh_ps)};
        s.rt.formats.NumRenderTargets = 1;
        s.rt.formats.RTFormats[0] = DXGI_FORMAT_R32_UINT;
        s.raster.desc.FillMode = D3D12_FILL_MODE_SOLID;
        s.raster.desc.CullMode = D3D12_CULL_MODE_NONE;
        s.raster.desc.DepthClipEnable = TRUE;
        D3D12_PIPELINE_STATE_STREAM_DESC sd = {sizeof(s), &s};
        hr = dev2->CreatePipelineState(&sd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&pso));
    }
    observed("mesh.pipeline CreatePipelineState hr=0x%08lx", ul(hr));
    if (!pso || !list6) {
        result("mesh", "blocked",
               SUCCEEDED(qhr) && o7.MeshShaderTier == D3D12_MESH_SHADER_TIER_NOT_SUPPORTED
                   ? "mesh shader tier not supported and the amplification+mesh pipeline is refused"
                   : "the amplification+mesh pipeline is refused");
        release(pso);
        release(rs);
        release(list6);
        release(dev2);
        return;
    }

    /* 4x4 R32_UINT target; group 0 covers the lower-left half, group 1 the upper-right. */
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = 4;
    rd.Height = 4;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R32_UINT;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv = {};
    cv.Format = DXGI_FORMAT_R32_UINT;
    ID3D12Resource* target = nullptr;
    g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
                                   __uuidof(ID3D12Resource), reinterpret_cast<void**>(&target));
    ID3D12DescriptorHeap* rtv = nullptr;
    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 1;
    g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&rtv));
    TexCopy tc;
    ID3D12Resource* rb = nullptr;
    if (target) {
        tc = footprint(g, target);
        rb = make_buffer(g, D3D12_HEAP_TYPE_READBACK, tc.total, D3D12_RESOURCE_STATE_COPY_DEST);
    }
    bool ok = target && rtv && rb;
    if (ok) {
        D3D12_CPU_DESCRIPTOR_HANDLE h;
        rtv->GetCPUDescriptorHandleForHeapStart(&h);
        g.dev->CreateRenderTargetView(target, nullptr, h);
        const float clear[4] = {0, 0, 0, 0};
        g.list->ClearRenderTargetView(h, clear, 0, nullptr);
        g.list->OMSetRenderTargets(1, &h, FALSE, nullptr);
        D3D12_VIEWPORT vp = {0, 0, 4, 4, 0, 1};
        D3D12_RECT sc = {0, 0, 4, 4};
        g.list->RSSetViewports(1, &vp);
        g.list->RSSetScissorRects(1, &sc);
        g.list->SetGraphicsRootSignature(rs);
        g.list->SetPipelineState(pso);
        list6->DispatchMesh(1, 1, 1);
        transition(g, target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION dst = {};
        dst.pResource = rb;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = tc.fp;
        D3D12_TEXTURE_COPY_LOCATION src = {};
        src.pResource = target;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        ok = submit(g, "mesh");
    } else {
        observed("mesh render target setup failed");
        abandon(g);
    }
    std::vector<uint8_t> data(tc.total, 0);
    if (ok) ok = map_read(rb, data.data(), data.size());
    if (!ok) {
        require(false, "mesh: setup and GPU work must complete");
    } else {
        /* Pixel centre (x+0.5, y+0.5) in a 4x4 viewport; NDC y points up, so row y has
         * ndc_y = 1 - (y+0.5)/2. Group 0's triangle is x_ndc + y_ndc < 0 (payload 0x40),
         * group 1's is x_ndc + y_ndc > 0 (0x41); no pixel centre lies on the diagonal. */
        UINT wrong = 0, blank = 0;
        for (UINT y = 0; y < 4; ++y) {
            for (UINT x = 0; x < 4; ++x) {
                uint32_t v = 0;
                std::memcpy(&v, &data[tc.fp.Offset + y * tc.fp.Footprint.RowPitch + x * 4], 4);
                const double nx = (x + 0.5) / 2.0 - 1.0, ny = 1.0 - (y + 0.5) / 2.0;
                const uint32_t want = nx + ny < 0 ? 0x40u : 0x41u;
                blank += v == 0;
                wrong += v != want;
            }
        }
        observed("mesh pixels: %u of 16 wrong, %u left at the clear value", wrong, blank);
        result("mesh", wrong == 0 ? "runs-correctly" : "blocked",
               wrong == 0 ? "amplification payload and two mesh groups drawn as expected"
                          : "the amplification+mesh pipeline did not draw the expected pixels");
    }
    drop(g, target);
    drop(g, rb);
    drop(g, rtv);
    release(pso);
    release(rs);
    release(list6);
    release(dev2);
}

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    HMODULE d3d12 = LoadLibraryA("d3d12.dll");
    auto create = d3d12 ? reinterpret_cast<PFN_CreateDevice>(reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12CreateDevice"))) : nullptr;
    Gpu g;
    g.serialize = d3d12 ? reinterpret_cast<PFN_Serialize>(
                                    reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12SerializeRootSignature"))) : nullptr;
    if (!create || !g.serialize) {
        std::printf("SKIP: d3d12.dll or its exports are unavailable\n");
        return 77;
    }
    HRESULT hr = create(nullptr, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&g.dev));
    if (FAILED(hr) || !g.dev) {
        std::printf("SKIP: D3D12CreateDevice failed hr=0x%08lx\n", ul(hr));
        return 77;
    }
    D3D12_FEATURE_DATA_SHADER_MODEL sm = {D3D_SHADER_MODEL_6_6};
    if (FAILED(g.dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) ||
        sm.HighestShaderModel < D3D_SHADER_MODEL_6_6) {
        std::printf("SKIP: shader model 6.6 is not available\n");
        release(g.dev);
        return 77;
    }
    observed("device.shader_model 0x%x", static_cast<unsigned>(sm.HighestShaderModel));

    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    bool setup = SUCCEEDED(g.dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue),
                                                     reinterpret_cast<void**>(&g.queue))) &&
                 SUCCEEDED(g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                         __uuidof(ID3D12CommandAllocator),
                                                         reinterpret_cast<void**>(&g.alloc))) &&
                 SUCCEEDED(g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.alloc, nullptr,
                                                    __uuidof(ID3D12GraphicsCommandList),
                                                    reinterpret_cast<void**>(&g.list))) &&
                 SUCCEEDED(g.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence),
                                              reinterpret_cast<void**>(&g.fence)));
    g.event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    if (!require(setup && g.event, "queue, allocator, command list and fence creation")) return 1;

    check_heap_index(g);
    check_wave64(g);
    std::printf("RESULT: atomic64 see-test_d3dmetal_gpu_limits (typed 64-bit atomics and their lock emulation are measured there)\n");
    check_mesh(g);
    if (g.lost) require(false, "GPU work must finish and the device must stay alive");

    std::printf("SUMMARY: %d required checks, %d failed\n", g_required, g_failures);
    if (g.lost) return 1;
    release(g.fence);
    release(g.list);
    release(g.alloc);
    release(g.queue);
    release(g.dev);
    if (g.event) CloseHandle(g.event);
    return g_failures == 0 ? 0 : 1;
}
