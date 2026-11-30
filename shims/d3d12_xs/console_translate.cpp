/*
 * Experimental translation of deserialized console pipelines (raw RDNA 2 code).
 *
 * Part 1: root signature registry. The title creates root signatures from serialized blobs; the
 * translator needs their layout to map the console shader's user-data registers and descriptor
 * table offsets to HLSL registers, so each blob is kept with its host object.
 */
#include "console_translate.h"
#include "xbox_facade.h"

#include "bx_log.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

struct Recorded {
    ID3D12VersionedRootSignatureDeserializer* deserializer;
    const D3D12_ROOT_SIGNATURE_DESC1* desc;
};

std::mutex g_root_lock;
std::unordered_map<ID3D12RootSignature*, Recorded> g_roots;

using CreateDeserializerFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, REFIID, void**);

CreateDeserializerFn create_deserializer() {
    static CreateDeserializerFn fn = [] {
        HMODULE d3d12 = LoadLibraryA("d3d12.dll");
        return d3d12 ? reinterpret_cast<CreateDeserializerFn>(reinterpret_cast<void*>(
                           GetProcAddress(d3d12, "D3D12CreateVersionedRootSignatureDeserializer")))
                     : nullptr;
    }();
    return fn;
}

const char* range_name(D3D12_DESCRIPTOR_RANGE_TYPE t) {
    switch (t) {
    case D3D12_DESCRIPTOR_RANGE_TYPE_SRV: return "SRV";
    case D3D12_DESCRIPTOR_RANGE_TYPE_UAV: return "UAV";
    case D3D12_DESCRIPTOR_RANGE_TYPE_CBV: return "CBV";
    default: return "SMP";
    }
}

} // namespace

void bx_console_root_signature_created(ID3D12RootSignature* host, const void* blob, size_t size) {
    if (!host || !blob || !size) return;
    CreateDeserializerFn fn = create_deserializer();
    if (!fn) return;
    ID3D12VersionedRootSignatureDeserializer* d = nullptr;
    if (FAILED(fn(blob, size, __uuidof(ID3D12VersionedRootSignatureDeserializer), reinterpret_cast<void**>(&d))) || !d) {
        return;
    }
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* v = nullptr;
    if (FAILED(d->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &v)) || !v) {
        d->Release();
        return;
    }
    {
        std::lock_guard<std::mutex> guard(g_root_lock);
        auto& slot = g_roots[host];
        if (slot.deserializer) slot.deserializer->Release();
        slot = {d, &v->Desc_1_1};
    }
    char value[8] = {};
    const DWORD n = GetEnvironmentVariableA("BX_PSO_PROFILE", value, sizeof(value));
    if (n > 0 && n < sizeof(value) && value[0] == '1') {
        static char text[16384];
        static std::mutex text_lock;
        std::lock_guard<std::mutex> guard(text_lock);
        bx_console_describe_root_signature(host, text, sizeof(text));
        const size_t len = std::strlen(text);
        for (size_t off = 0, part = 0; off < len; off += 600, ++part) {
            char detail[700];
            std::snprintf(detail, sizeof(detail), "root=%p part=%zu %.600s", static_cast<void*>(host), part, text + off);
            bx_log_emit(BX_LOG_INFO, "d3d12_xs", "pso_root", detail);
        }
    }
}

const D3D12_ROOT_SIGNATURE_DESC1* bx_console_root_signature_desc(ID3D12RootSignature* host) {
    std::lock_guard<std::mutex> guard(g_root_lock);
    auto it = g_roots.find(host);
    return it == g_roots.end() ? nullptr : it->second.desc;
}

void bx_console_describe_root_signature(ID3D12RootSignature* host, char* out, size_t room) {
    if (!room) return;
    out[0] = 0;
    const D3D12_ROOT_SIGNATURE_DESC1* d = bx_console_root_signature_desc(host);
    if (!d) {
        std::snprintf(out, room, "root=unrecorded");
        return;
    }
    size_t used = 0;
    auto put = [&](const char* fmt, auto... args) {
        if (used >= room) return;
        const int n = std::snprintf(out + used, room - used, fmt, args...);
        if (n > 0) used += static_cast<size_t>(n);
    };
    put("root params=%u static_samplers=%u flags=0x%x", d->NumParameters, d->NumStaticSamplers, d->Flags);
    for (UINT i = 0; i < d->NumParameters; ++i) {
        const D3D12_ROOT_PARAMETER1& p = d->pParameters[i];
        put(" p%u(vis%u)=", i, p.ShaderVisibility);
        switch (p.ParameterType) {
        case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
            put("table[");
            for (UINT r = 0; r < p.DescriptorTable.NumDescriptorRanges; ++r) {
                const D3D12_DESCRIPTOR_RANGE1& rg = p.DescriptorTable.pDescriptorRanges[r];
                put("%s%s%u+%u/s%u@%d", r ? "," : "", range_name(rg.RangeType), rg.BaseShaderRegister,
                    rg.NumDescriptors, rg.RegisterSpace, static_cast<int>(rg.OffsetInDescriptorsFromTableStart));
            }
            put("]");
            break;
        case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
            put("const(b%u/s%u x%u)", p.Constants.ShaderRegister, p.Constants.RegisterSpace, p.Constants.Num32BitValues);
            break;
        case D3D12_ROOT_PARAMETER_TYPE_CBV: put("cbv(b%u/s%u)", p.Descriptor.ShaderRegister, p.Descriptor.RegisterSpace); break;
        case D3D12_ROOT_PARAMETER_TYPE_SRV: put("srv(t%u/s%u)", p.Descriptor.ShaderRegister, p.Descriptor.RegisterSpace); break;
        case D3D12_ROOT_PARAMETER_TYPE_UAV: put("uav(u%u/s%u)", p.Descriptor.ShaderRegister, p.Descriptor.RegisterSpace); break;
        }
    }
    for (UINT i = 0; i < d->NumStaticSamplers; ++i) {
        const D3D12_STATIC_SAMPLER_DESC& s = d->pStaticSamplers[i];
        put(" ss%u=s%u/s%u f0x%x a%u%u%u vis%u", i, s.ShaderRegister, s.RegisterSpace, s.Filter, s.AddressU, s.AddressV,
            s.AddressW, s.ShaderVisibility);
    }
}

/*
 * Part 2: translated pipelines (opt-in, BX_CONSOLE_SHADER_CACHE=<folder>).
 *
 * The folder holds, per console VS/PS pair, <vs>_<ps>.vs.dxil, .ps.dxil and .il (input layout)
 * produced by scripts/console-shader/translate.py from the stage code (FNV-1a hashes of the
 * GPU instruction blobs). Those shaders bind root parameter i's descriptor table entry k as
 * register k in space 100 + i, so every title root signature is widened with overlapping
 * ranges there. Pipeline state that the console register packet carries (blend, rasterizer,
 * depth) is not decoded yet: translated pipelines use alpha blending, no culling and no depth
 * test, and are created per bound render-target formats at draw time.
 */
namespace {

const char* cache_folder() {
    static char folder[512] = {};
    static const bool on = GetEnvironmentVariableA("BX_CONSOLE_SHADER_CACHE", folder, sizeof(folder)) > 0;
    return on ? folder : nullptr;
}

using SerializeFn = HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);

SerializeFn serialize_fn() {
    static SerializeFn fn = [] {
        HMODULE d3d12 = LoadLibraryA("d3d12.dll");
        return d3d12 ? reinterpret_cast<SerializeFn>(reinterpret_cast<void*>(
                           GetProcAddress(d3d12, "D3D12SerializeVersionedRootSignature")))
                     : nullptr;
    }();
    return fn;
}

uint64_t fnv1a64(const void* data, size_t size) {
    uint64_t h = 1469598103934665603ull;
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; data && i < size; ++i) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

bool read_file(const std::string& path, std::vector<uint8_t>& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    out.resize(n > 0 ? static_cast<size_t>(n) : 0);
    const bool ok = n > 0 && std::fread(out.data(), 1, out.size(), f) == out.size();
    std::fclose(f);
    return ok;
}

std::mutex g_rt_lock;
std::unordered_map<SIZE_T, DXGI_FORMAT> g_rtv_formats;
std::unordered_map<SIZE_T, DXGI_FORMAT> g_dsv_formats;
struct ListTargets {
    UINT count = 0;
    DXGI_FORMAT rtv[8] = {};
    DXGI_FORMAT dsv = DXGI_FORMAT_UNKNOWN;
    SIZE_T handle0 = 0;
};
std::unordered_map<const void*, ListTargets> g_list_targets;

} // namespace

struct BxTranslated {
    ID3D12Device* device = nullptr;          // host device, referenced
    ID3D12RootSignature* root = nullptr;     // host root signature, referenced
    std::vector<uint8_t> vs, ps;
    std::vector<D3D12_INPUT_ELEMENT_DESC> layout;
    std::vector<std::pair<int, UINT>> uses;   // (1 CB | 2 texture, root table 0 entry)
    bool stream_layout = false;               // attributes come from the pipeline's input layout
    ID3D12PipelineState* fixed = nullptr;     // host pipeline built from the title's stream
    std::vector<uint8_t> stream;              // the title's stream with translated shaders
    std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
    size_t layout_at = SIZE_MAX, rt_at = SIZE_MAX, ds_at = SIZE_MAX, topology_at = SIZE_MAX;
    std::string key;
    std::mutex lock;
    std::unordered_map<std::string, ID3D12PipelineState*> pipelines;
    ~BxTranslated() {
        for (auto& kv : pipelines) {
            if (kv.second) kv.second->Release();
        }
        if (fixed) fixed->Release();
        if (root) root->Release();
        if (device) device->Release();
    }
};

bool bx_console_translation_enabled() { return cache_folder() != nullptr; }

ID3DBlob* bx_console_widen_root_signature(const void* blob, size_t size) {
    if (!cache_folder() || !blob || !size) return nullptr;
    CreateDeserializerFn make = create_deserializer();
    SerializeFn serialize = serialize_fn();
    if (!make || !serialize) return nullptr;
    ID3D12VersionedRootSignatureDeserializer* d = nullptr;
    if (FAILED(make(blob, size, __uuidof(ID3D12VersionedRootSignatureDeserializer), reinterpret_cast<void**>(&d))) || !d) {
        return nullptr;
    }
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* v = nullptr;
    ID3DBlob* out = nullptr;
    if (SUCCEEDED(d->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &v)) && v) {
        const D3D12_ROOT_SIGNATURE_DESC1& src = v->Desc_1_1;
        std::vector<D3D12_ROOT_PARAMETER1> params(src.pParameters, src.pParameters + src.NumParameters);
        std::vector<std::vector<D3D12_DESCRIPTOR_RANGE1>> ranges(params.size());
        for (size_t i = 0; i < params.size(); ++i) {
            if (params[i].ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
            const auto& t = params[i].DescriptorTable;
            if (t.NumDescriptorRanges && t.pDescriptorRanges[0].RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) continue;
            ranges[i].assign(t.pDescriptorRanges, t.pDescriptorRanges + t.NumDescriptorRanges);
            for (D3D12_DESCRIPTOR_RANGE_TYPE type : {D3D12_DESCRIPTOR_RANGE_TYPE_CBV, D3D12_DESCRIPTOR_RANGE_TYPE_SRV}) {
                D3D12_DESCRIPTOR_RANGE1 r{};
                r.RangeType = type;
                r.NumDescriptors = 8;
                r.BaseShaderRegister = 0;
                r.RegisterSpace = 100 + static_cast<UINT>(i);
                r.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
                r.OffsetInDescriptorsFromTableStart = 0;
                ranges[i].push_back(r);
            }
            params[i].DescriptorTable.NumDescriptorRanges = static_cast<UINT>(ranges[i].size());
            params[i].DescriptorTable.pDescriptorRanges = ranges[i].data();
        }
        std::vector<D3D12_STATIC_SAMPLER_DESC> samplers(src.pStaticSamplers, src.pStaticSamplers + src.NumStaticSamplers);
        D3D12_STATIC_SAMPLER_DESC s{};
        s.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        s.MaxLOD = D3D12_FLOAT32_MAX;
        s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        s.ShaderRegister = 0;
        s.RegisterSpace = 100;
        s.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        samplers.push_back(s);
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC wide{};
        wide.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        wide.Desc_1_1 = src;
        wide.Desc_1_1.NumParameters = static_cast<UINT>(params.size());
        wide.Desc_1_1.pParameters = params.data();
        wide.Desc_1_1.NumStaticSamplers = static_cast<UINT>(samplers.size());
        wide.Desc_1_1.pStaticSamplers = samplers.data();
        ID3DBlob* errors = nullptr;
        if (FAILED(serialize(&wide, &out, &errors))) {
            if (errors) {
                char detail[512];
                std::snprintf(detail, sizeof(detail), "widening refused: %.400s",
                              static_cast<const char*>(errors->GetBufferPointer()));
                bx_log_emit(BX_LOG_WARN, "d3d12_xs", "console_root_widen", detail);
            }
            out = nullptr;
        }
        if (errors) errors->Release();
    }
    d->Release();
    return out;
}

std::shared_ptr<BxTranslated> bx_console_translate_graphics(ID3D12Device* device, ID3D12RootSignature* host_root,
                                                            const void* vs, size_t vs_size, const void* ps,
                                                            size_t ps_size) {
    const char* folder = cache_folder();
    if (!folder || !device || !host_root || !vs || !ps) return nullptr;
    char key[40];
    std::snprintf(key, sizeof(key), "%016llx_%016llx", static_cast<unsigned long long>(fnv1a64(vs, vs_size)),
                  static_cast<unsigned long long>(fnv1a64(ps, ps_size)));
    const std::string base = std::string(folder) + "\\" + key;
    auto t = std::make_shared<BxTranslated>();
    std::vector<uint8_t> il;
    if (!read_file(base + ".vs.dxil", t->vs) || !read_file(base + ".ps.dxil", t->ps) || !read_file(base + ".il", il)) {
        return nullptr;
    }
    il.push_back(0);
    const char* p = reinterpret_cast<const char*>(il.data());
    unsigned sem, fmt, slot, off;
    int used = 0;
    while (std::sscanf(p, " ATTR %u %u %u %u%n", &sem, &fmt, &slot, &off, &used) == 4) {
        D3D12_INPUT_ELEMENT_DESC e{};
        e.SemanticName = "ATTR";
        e.SemanticIndex = sem;
        e.Format = static_cast<DXGI_FORMAT>(fmt);
        e.InputSlot = slot;
        e.AlignedByteOffset = off;
        e.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
        t->layout.push_back(e);
        p += used;
    }
    t->stream_layout = std::strstr(reinterpret_cast<const char*>(il.data()), "FETCH ") != nullptr;
    for (const char* q = reinterpret_cast<const char*>(il.data()); (q = std::strstr(q, "USE ")) != nullptr; q += 4) {
        char kind[8] = {};
        unsigned entry = 0;
        if (std::sscanf(q, "USE %7s %u", kind, &entry) == 2) {
            t->uses.push_back({std::strcmp(kind, "CB") == 0 ? 1 : 2, entry});
        }
    }
    t->device = device;
    device->AddRef();
    t->root = host_root;
    host_root->AddRef();
    t->key = key;
    char detail[128];
    std::snprintf(detail, sizeof(detail), "pipeline %s: translated shaders found (%zu input elements)", key, t->layout.size());
    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "console_translated", detail);
    return t;
}

bool bx_console_uses_stream_layout(const BxTranslated* t) { return t && t->stream_layout; }

const void* bx_console_shader(const BxTranslated* t, bool pixel, size_t* size) {
    const std::vector<uint8_t>& code = pixel ? t->ps : t->vs;
    *size = code.size();
    return code.data();
}

void bx_console_set_stream(BxTranslated* t, std::vector<uint8_t>&& stream, std::vector<D3D12_INPUT_ELEMENT_DESC>&& elements,
                           size_t layout_at, size_t rt_at, size_t ds_at, size_t topology_at) {
    t->stream = std::move(stream);
    t->elements = std::move(elements);
    t->layout_at = layout_at;
    t->rt_at = rt_at;
    t->ds_at = ds_at;
    t->topology_at = topology_at;
    if (layout_at != SIZE_MAX) {
        D3D12_INPUT_LAYOUT_DESC layout{t->elements.data(), static_cast<UINT>(t->elements.size())};
        std::memcpy(&t->stream[layout_at], &layout, sizeof(layout));
    }
}

void bx_console_set_pipeline(BxTranslated* t, ID3D12PipelineState* host) {
    if (t->fixed) t->fixed->Release();
    t->fixed = host;
}

std::unordered_map<SIZE_T, ID3D12Resource*> g_rtv_resources;   // diagnostic: target behind each view
std::vector<ID3D12Resource*> g_debug_targets;

int bx_console_debug_targets(ID3D12Resource** out, int max) {
    std::lock_guard<std::mutex> guard(g_rt_lock);
    int n = 0;
    for (ID3D12Resource* r : g_debug_targets) {
        if (n < max) out[n++] = r;
    }
    return n;
}

void bx_console_rtv_created(SIZE_T host_cpu, DXGI_FORMAT format, ID3D12Resource* resource) {
    std::lock_guard<std::mutex> guard(g_rt_lock);
    g_rtv_formats[host_cpu] = format;
    g_rtv_resources[host_cpu] = resource;
}

void bx_console_dsv_created(SIZE_T host_cpu, DXGI_FORMAT format) {
    std::lock_guard<std::mutex> guard(g_rt_lock);
    g_dsv_formats[host_cpu] = format;
}

void bx_console_list_set_render_targets(ID3D12GraphicsCommandList* list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs,
                                        BOOL single_range, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv) {
    std::lock_guard<std::mutex> guard(g_rt_lock);
    ListTargets t;
    t.count = count > 8 ? 8 : count;
    if (rtvs && t.count) t.handle0 = rtvs[0].ptr;
    for (UINT i = 0; rtvs && i < t.count; ++i) {
        const SIZE_T h = single_range ? rtvs[0].ptr : rtvs[i].ptr;   // single range: first handle only
        auto it = g_rtv_formats.find(h);
        t.rtv[i] = it == g_rtv_formats.end() ? DXGI_FORMAT_UNKNOWN : it->second;
        if (single_range && i) t.rtv[i] = t.rtv[0];
    }
    if (dsv) {
        auto it = g_dsv_formats.find(dsv->ptr);
        t.dsv = it == g_dsv_formats.end() ? DXGI_FORMAT_UNKNOWN : it->second;
    }
    g_list_targets[list] = t;
}

/* A title draws on command lists on which it never set a viewport or a scissor rectangle
   (observed: one list per frame sets them, several draw). PC Direct3D 12 starts a list with both
   empty, so such draws would be clipped away; the console evidently starts with the render
   target's extent. A translated draw on a list that has neither gets that extent (inference from
   the title's behaviour, not from documentation). */
namespace {
std::mutex g_raster_lock;
std::unordered_map<const void*, int> g_raster_set;   // bit 0 viewport, bit 1 scissor

void default_raster_state(ID3D12GraphicsCommandList* list) {
    int have = 0;
    {
        std::lock_guard<std::mutex> guard(g_raster_lock);
        auto it = g_raster_set.find(list);
        if (it != g_raster_set.end()) have = it->second;
        g_raster_set[list] = 3;
    }
    if (have == 3) return;
    ID3D12Resource* target = nullptr;
    {
        std::lock_guard<std::mutex> guard(g_rt_lock);
        auto lt = g_list_targets.find(list);
        if (lt == g_list_targets.end()) return;
        auto r = g_rtv_resources.find(lt->second.handle0);
        if (r != g_rtv_resources.end()) target = r->second;
    }
    if (!target) return;
    const D3D12_RESOURCE_DESC d = target->GetDesc();
    if (!(have & 1)) {
        const D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(d.Width), static_cast<float>(d.Height), 0.0f, 1.0f};
        list->RSSetViewports(1, &vp);
    }
    if (!(have & 2)) {
        const D3D12_RECT rect{0, 0, static_cast<LONG>(d.Width), static_cast<LONG>(d.Height)};
        list->RSSetScissorRects(1, &rect);
    }
    static std::atomic<uint64_t> applied{0};
    const uint64_t k = ++applied;
    if ((k & (k - 1)) == 0) {
        char detail[160];
        std::snprintf(detail, sizeof(detail), "default %s%s= %llux%u for a list that set none; total=%llu", (have & 1) ? "" : "viewport ",
                      (have & 2) ? "" : "scissor ", static_cast<unsigned long long>(d.Width), d.Height,
                      static_cast<unsigned long long>(k));
        bx_log_emit(BX_LOG_INFO, "d3d12_xs", "console_raster", detail);
    }
}
} // namespace

namespace {
struct ListState {
    D3D12_VIEWPORT viewport{};
    D3D12_RECT scissor{};
    UINT viewports = 0, scissors = 0;
    int topology = -1;
};
std::unordered_map<const void*, ListState> g_list_state;
} // namespace

void bx_console_note_viewport(ID3D12GraphicsCommandList* list, UINT count, const D3D12_VIEWPORT* viewports) {
    std::lock_guard<std::mutex> guard(g_raster_lock);
    ListState& s = g_list_state[list];
    s.viewports = count;
    if (count && viewports) s.viewport = viewports[0];
}

void bx_console_note_scissor(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RECT* rects) {
    std::lock_guard<std::mutex> guard(g_raster_lock);
    ListState& s = g_list_state[list];
    s.scissors = count;
    if (count && rects) s.scissor = rects[0];
}

void bx_console_note_topology(ID3D12GraphicsCommandList* list, D3D12_PRIMITIVE_TOPOLOGY topology) {
    std::lock_guard<std::mutex> guard(g_raster_lock);
    g_list_state[list].topology = static_cast<int>(topology);
}

void bx_console_stream_state(const char* key, const char* text) {
    static std::mutex lock;
    static std::unordered_map<std::string, int> shown;
    {
        std::lock_guard<std::mutex> guard(lock);
        if (++shown[key] > 1) return;
    }
    char detail[700];
    std::snprintf(detail, sizeof(detail), "pipeline %s stream state: %s", key, text);
    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "console_state", detail);
}

void bx_console_note_raster(ID3D12GraphicsCommandList* list, bool viewport) {
    std::lock_guard<std::mutex> guard(g_raster_lock);
    g_raster_set[list] |= viewport ? 1 : 2;
}

bool bx_console_apply(BxTranslated* t, ID3D12GraphicsCommandList* list) {
    if (!t) return false;
    if (t->stream_layout) {
        if (t->stream.empty()) return false;
        // A Metal pipeline must match its attachments exactly, and the title binds targets whose
        // formats differ from the variant it created the pipeline for: one host pipeline per
        // bound format set, created from the title's stream on first use.
        ListTargets bound;
        {
            std::lock_guard<std::mutex> guard(g_rt_lock);
            auto it = g_list_targets.find(list);
            if (it != g_list_targets.end()) bound = it->second;
        }
        char fkey[96];
        int fn = std::snprintf(fkey, sizeof(fkey), "%u", bound.dsv);
        for (UINT i = 0; i < bound.count; ++i) fn += std::snprintf(fkey + fn, sizeof(fkey) - fn, ",%u", bound.rtv[i]);
        ID3D12PipelineState* variant = nullptr;
        {
            std::lock_guard<std::mutex> guard(t->lock);
            auto it = t->pipelines.find(fkey);
            if (it != t->pipelines.end()) {
                variant = it->second;
            } else {
                std::vector<uint8_t> stream = t->stream;
                D3D12_RT_FORMAT_ARRAY declared{};
                DXGI_FORMAT declared_depth = DXGI_FORMAT_UNKNOWN;
                if (t->rt_at != SIZE_MAX) {
                    std::memcpy(&declared, &stream[t->rt_at], sizeof(declared));
                    if (bound.count && bound.rtv[0] != DXGI_FORMAT_UNKNOWN) {
                        D3D12_RT_FORMAT_ARRAY actual{};
                        actual.NumRenderTargets = bound.count;
                        for (UINT i = 0; i < bound.count; ++i) actual.RTFormats[i] = bound.rtv[i];
                        std::memcpy(&stream[t->rt_at], &actual, sizeof(actual));
                    }
                }
                if (t->ds_at != SIZE_MAX) {
                    std::memcpy(&declared_depth, &stream[t->ds_at], sizeof(declared_depth));
                    std::memcpy(&stream[t->ds_at], &bound.dsv, sizeof(bound.dsv));
                }
                UINT topology = 0;
                if (t->topology_at != SIZE_MAX) {
                    std::memcpy(&topology, &stream[t->topology_at], sizeof(topology));
                    if (topology > D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH) {   // console rectangle and quad types
                        const UINT triangle = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
                        std::memcpy(&stream[t->topology_at], &triangle, sizeof(triangle));
                    }
                }
                D3D12_PIPELINE_STATE_STREAM_DESC desc{stream.size(), stream.data()};
                ID3D12Device2* device2 = nullptr;
                HRESULT hr = t->device->QueryInterface(__uuidof(ID3D12Device2), reinterpret_cast<void**>(&device2));
                if (SUCCEEDED(hr)) {
                    hr = device2->CreatePipelineState(&desc, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&variant));
                    device2->Release();
                }
                char detail[240];
                std::snprintf(detail, sizeof(detail),
                              "pipeline %s for bound formats %s (declared rt=%u[%d] depth=%d topology type %u): host pipeline hr=0x%08lx",
                              t->key.c_str(), fkey, declared.NumRenderTargets, static_cast<int>(declared.RTFormats[0]),
                              static_cast<int>(declared_depth), topology, static_cast<unsigned long>(hr));
                bx_log_emit(FAILED(hr) ? BX_LOG_WARN : BX_LOG_INFO, "d3d12_xs", "console_translated", detail);
                if (FAILED(hr)) variant = nullptr;
                if (variant) bx_xbox_rect_pipeline_created(variant, t->elements.data(), static_cast<UINT>(t->elements.size()));
                t->pipelines[fkey] = variant;
            }
        }
        if (!variant) return false;
        t->fixed = nullptr;   // superseded by the per-format variants
        default_raster_state(list);
        list->SetPipelineState(variant);
        bx_xbox_rect_note_pipeline(list, variant);
        {   // DIAGNOSTIC (BX_DEBUG_DRAW=1): one triangle with a minimal pipeline of our own first
            static const bool on = [] {
                char v[4];
                const DWORD n = GetEnvironmentVariableA("BX_DEBUG_DRAW", v, sizeof(v));
                return n > 0 && n < sizeof(v) && v[0] == '1';
            }();
            if (on && bound.count) {
                static std::mutex dlock;
                static ID3D12RootSignature* droot = nullptr;
                static std::unordered_map<std::string, ID3D12PipelineState*> dpso;
                static std::vector<uint8_t> dvs, dps;
                ID3D12PipelineState* pso = nullptr;
                {
                    std::lock_guard<std::mutex> guard(dlock);
                    if (!droot) {
                        read_file(std::string(cache_folder()) + "\\debug.vs.dxil", dvs);
                        read_file(std::string(cache_folder()) + "\\debug.ps.dxil", dps);
                        D3D12_VERSIONED_ROOT_SIGNATURE_DESC rd{};
                        rd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
                        rd.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
                        ID3DBlob* blob = nullptr;
                        if (serialize_fn() && SUCCEEDED(serialize_fn()(&rd, &blob, nullptr)) && blob) {
                            t->device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                           __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&droot));
                            blob->Release();
                        }
                    }
                    auto it = dpso.find(fkey);
                    if (it != dpso.end()) {
                        pso = it->second;
                    } else if (droot && !dvs.empty() && !dps.empty()) {
                        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
                        d.pRootSignature = droot;
                        d.VS = {dvs.data(), dvs.size()};
                        d.PS = {dps.data(), dps.size()};
                        for (UINT i = 0; i < 8; ++i) d.BlendState.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
                        d.SampleMask = UINT_MAX;
                        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
                        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
                        d.RasterizerState.DepthClipEnable = TRUE;
                        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
                        d.NumRenderTargets = bound.count;
                        for (UINT i = 0; i < bound.count; ++i) d.RTVFormats[i] = bound.rtv[i];
                        d.DSVFormat = bound.dsv;
                        d.SampleDesc.Count = 1;
                        const HRESULT hr = t->device->CreateGraphicsPipelineState(&d, __uuidof(ID3D12PipelineState),
                                                                                  reinterpret_cast<void**>(&pso));
                        char detail[120];
                        std::snprintf(detail, sizeof(detail), "debug pipeline for formats %s hr=0x%08lx", fkey, static_cast<unsigned long>(hr));
                        bx_log_emit(BX_LOG_INFO, "d3d12_xs", "console_debug", detail);
                        if (FAILED(hr)) pso = nullptr;
                        dpso[fkey] = pso;
                    }
                }
                if (pso) {
                    list->SetGraphicsRootSignature(droot);
                    list->SetPipelineState(pso);
                    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    list->DrawInstanced(3, 1, 0, 0);
                    // The title's bindings are not restored: this is a one-question diagnostic.
                    list->SetGraphicsRootSignature(t->root);
                    list->SetPipelineState(variant);
                }
            }
        }
        {
        {   // DIAGNOSTIC (BX_DEBUG_CLEAR=1): clear the bound target to red before a translated draw
            static const bool on = [] {
                char v[4];
                const DWORD n = GetEnvironmentVariableA("BX_DEBUG_CLEAR", v, sizeof(v));
                return n > 0 && n < sizeof(v) && v[0] == '1';
            }();
            if (on) {
                SIZE_T handle = 0;
                {
                    std::lock_guard<std::mutex> guard(g_rt_lock);
                    auto lt = g_list_targets.find(list);
                    if (lt != g_list_targets.end()) handle = lt->second.handle0;
                }
                if (handle) {
                    const float red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
                    list->ClearRenderTargetView({handle}, red, 0, nullptr);
                }
            }
        }
        }
        return true;
    }
    ListTargets targets;
    {
        std::lock_guard<std::mutex> guard(g_rt_lock);
        auto it = g_list_targets.find(list);
        if (it != g_list_targets.end()) targets = it->second;
    }
    if (!targets.count || targets.rtv[0] == DXGI_FORMAT_UNKNOWN) {
        static std::atomic<int> shown{0};
        if (shown.fetch_add(1) < 6) {
            char detail[200];
            std::snprintf(detail, sizeof(detail), "pipeline %s: render target unknown (count=%u handle0=0x%llx fmt0=%d)",
                          t->key.c_str(), targets.count, static_cast<unsigned long long>(targets.handle0), targets.rtv[0]);
            bx_log_emit(BX_LOG_WARN, "d3d12_xs", "console_translated", detail);
        }
        return false;
    }
    char key[96];
    int n = std::snprintf(key, sizeof(key), "%u", targets.dsv);
    for (UINT i = 0; i < targets.count; ++i) n += std::snprintf(key + n, sizeof(key) - n, ",%u", targets.rtv[i]);
    ID3D12PipelineState* pso = nullptr;
    {
        std::lock_guard<std::mutex> guard(t->lock);
        auto it = t->pipelines.find(key);
        if (it != t->pipelines.end()) {
            pso = it->second;
        } else {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
            d.pRootSignature = t->root;
            d.VS = {t->vs.data(), t->vs.size()};
            d.PS = {t->ps.data(), t->ps.size()};
            for (UINT i = 0; i < 8; ++i) {
                auto& rt = d.BlendState.RenderTarget[i];
                rt.BlendEnable = i == 0;
                rt.SrcBlend = D3D12_BLEND_SRC_ALPHA;
                rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
                rt.BlendOp = D3D12_BLEND_OP_ADD;
                rt.SrcBlendAlpha = D3D12_BLEND_ONE;
                rt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
                rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
                rt.LogicOp = D3D12_LOGIC_OP_NOOP;
                rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            }
            d.SampleMask = UINT_MAX;
            d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            d.RasterizerState.DepthClipEnable = TRUE;
            d.DepthStencilState.DepthEnable = FALSE;
            d.DepthStencilState.StencilEnable = FALSE;
            d.InputLayout = {t->layout.data(), static_cast<UINT>(t->layout.size())};
            d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            d.NumRenderTargets = targets.count;
            for (UINT i = 0; i < targets.count; ++i) d.RTVFormats[i] = targets.rtv[i];
            d.DSVFormat = targets.dsv;
            d.SampleDesc.Count = 1;
            const HRESULT hr = t->device->CreateGraphicsPipelineState(&d, __uuidof(ID3D12PipelineState),
                                                                      reinterpret_cast<void**>(&pso));
            char detail[200];
            std::snprintf(detail, sizeof(detail), "pipeline %s formats %s: host pipeline hr=0x%08lx", t->key.c_str(), key,
                          static_cast<unsigned long>(hr));
            bx_log_emit(FAILED(hr) ? BX_LOG_WARN : BX_LOG_INFO, "d3d12_xs", "console_translated", detail);
            if (FAILED(hr)) pso = nullptr;
            t->pipelines[key] = pso;
        }
    }
    if (!pso) return false;
    list->SetPipelineState(pso);
    return true;
}

/*
 * Part 3: draw-time evidence for translated pipelines (BX_PSO_PROFILE=1, local only): what the
 * title created at the bound descriptor-table entries, the start of each constant buffer and
 * of vertex buffer 0, for the first draws of each translated pipeline.
 */
namespace {

struct Entry {
    char what[96];
    uint64_t va = 0;   // CBV: title buffer address
};
std::mutex g_ev_lock;
std::unordered_map<uint64_t, Entry> g_entries;                 // title descriptor address -> creation
std::unordered_map<const void*, uint64_t> g_list_table0;       // host list -> title table address (param 0)
std::unordered_map<const void*, D3D12_VERTEX_BUFFER_VIEW> g_list_vb0;   // host list -> title VB 0
std::unordered_map<const void*, D3D12_INDEX_BUFFER_VIEW> g_list_ib;     // host list -> title index buffer

bool profile_on() {
    static const bool on = [] {
        char v[8] = {};
        const DWORD n = GetEnvironmentVariableA("BX_PSO_PROFILE", v, sizeof(v));
        return n > 0 && n < sizeof(v) && v[0] == '1';
    }();
    return on;
}

bool readable(uint64_t va, size_t size) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!va || !VirtualQuery(reinterpret_cast<void*>(va), &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
    return va + size <= reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize;
}

void floats(char* out, size_t room, uint64_t va, int count) {
    if (!readable(va, count * 4)) {
        std::snprintf(out, room, "unreadable");
        return;
    }
    size_t used = 0;
    for (int i = 0; i < count && used < room; ++i) {
        float f;
        std::memcpy(&f, reinterpret_cast<const void*>(va + 4 * i), 4);
        const int n = std::snprintf(out + used, room - used, "%s%g", i ? "," : "", f);
        if (n > 0) used += static_cast<size_t>(n);
    }
}

} // namespace

void bx_console_note_cbv(uint64_t title_handle, uint64_t va, UINT size) {
    if (!profile_on()) return;
    static std::atomic<int> n{0};
    if (n.fetch_add(1) < 4000) {
        char d[160];
        std::snprintf(d, sizeof(d), "cbv dest=0x%llx va=0x%llx size=%u", static_cast<unsigned long long>(title_handle),
                      static_cast<unsigned long long>(va), size);
        bx_log_emit(BX_LOG_INFO, "d3d12_xs", "console_note", d);
    }
    std::lock_guard<std::mutex> guard(g_ev_lock);
    Entry& e = g_entries[title_handle];
    std::snprintf(e.what, sizeof(e.what), "CBV va=0x%llx size=%u", static_cast<unsigned long long>(va), size);
    e.va = va;
}

void bx_console_note_srv(uint64_t title_handle, ID3D12Resource* host, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc) {
    if (!profile_on()) return;
    D3D12_RESOURCE_DESC r{};
    if (host) r = host->GetDesc();
    std::lock_guard<std::mutex> guard(g_ev_lock);
    Entry& e = g_entries[title_handle];
    std::snprintf(e.what, sizeof(e.what), "SRV dim=%d view=%d fmt=%d %llux%u", static_cast<int>(r.Dimension),
                  desc ? static_cast<int>(desc->ViewDimension) : -1, desc ? static_cast<int>(desc->Format) : r.Format,
                  static_cast<unsigned long long>(r.Width), r.Height);
    e.va = 0;
}

void bx_console_note_table(ID3D12GraphicsCommandList* list, UINT param, uint64_t title_handle) {
    if (profile_on()) {
        static std::atomic<int> n{0};
        if (n.fetch_add(1) < 4000) {
            char d[160];
            std::snprintf(d, sizeof(d), "table param=%u handle=0x%llx", param, static_cast<unsigned long long>(title_handle));
            bx_log_emit(BX_LOG_INFO, "d3d12_xs", "console_note", d);
        }
    }
    if (!cache_folder() || param != 0) return;
    std::lock_guard<std::mutex> guard(g_ev_lock);
    g_list_table0[list] = title_handle;
}

void bx_console_note_vb(ID3D12GraphicsCommandList* list, UINT start, UINT count, const D3D12_VERTEX_BUFFER_VIEW* views) {
    if (!cache_folder() || start != 0 || !count || !views) return;
    std::lock_guard<std::mutex> guard(g_ev_lock);
    g_list_vb0[list] = views[0];
}

void bx_console_note_ib(ID3D12GraphicsCommandList* list, const D3D12_INDEX_BUFFER_VIEW* view) {
    if (!cache_folder()) return;
    std::lock_guard<std::mutex> guard(g_ev_lock);
    g_list_ib[list] = view ? *view : D3D12_INDEX_BUFFER_VIEW{};
}

void bx_console_evidence(const char* key, ID3D12GraphicsCommandList* list, UINT vertices) {
    if (!profile_on()) return;
    static std::mutex count_lock;
    static std::unordered_map<std::string, int> counts;
    {
        std::lock_guard<std::mutex> guard(count_lock);
        if (++counts[key] > 2) return;
    }
    uint64_t table = 0;
    D3D12_VERTEX_BUFFER_VIEW vb{};
    Entry entries[4];
    {
        std::lock_guard<std::mutex> guard(g_ev_lock);
        auto t = g_list_table0.find(list);
        if (t != g_list_table0.end()) table = t->second;
        auto v = g_list_vb0.find(list);
        if (v != g_list_vb0.end()) vb = v->second;
        for (int k = 0; k < 4; ++k) {
            auto e = g_entries.find(table + 32ull * k);
            if (e != g_entries.end()) entries[k] = e->second;
            else std::snprintf(entries[k].what, sizeof(entries[k].what), "none");
        }
    }
    {
        ID3D12Resource* target = nullptr;
        SIZE_T handle = 0;
        {
            std::lock_guard<std::mutex> guard(g_rt_lock);
            auto lt = g_list_targets.find(list);
            if (lt != g_list_targets.end()) handle = lt->second.handle0;
            auto r = g_rtv_resources.find(handle);
            if (r != g_rtv_resources.end()) target = r->second;
        }
        if (target) {
            std::lock_guard<std::mutex> guard(g_rt_lock);
            bool known = false;
            for (ID3D12Resource* r : g_debug_targets) known = known || r == target;
            if (!known && g_debug_targets.size() < 8) g_debug_targets.push_back(target);
        }
        char where[200];
        if (target) {
            const D3D12_RESOURCE_DESC d = target->GetDesc();
            std::snprintf(where, sizeof(where), "pipeline %s draws into target %p %llux%u format=%d (title va 0x%llx)", key,
                          static_cast<void*>(target), static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format),
                          static_cast<unsigned long long>(bx_xbox_shadow_title_va(target)));
        } else {
            std::snprintf(where, sizeof(where), "pipeline %s draws into an unknown target (view 0x%llx)", key,
                          static_cast<unsigned long long>(handle));
        }
        bx_log_emit(BX_LOG_INFO, "d3d12_xs", "console_target", where);
    }
    char detail[700];
    std::snprintf(detail, sizeof(detail), "pipeline %s vertices=%u table0=0x%llx e0={%s} e1={%s} e2={%s} e3={%s}", key, vertices,
                  static_cast<unsigned long long>(table), entries[0].what, entries[1].what, entries[2].what, entries[3].what);
    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "console_evidence", detail);
    if (readable(table, 128)) {
        for (int k = 0; k < 4; ++k) {
            uint32_t w[8];
            std::memcpy(w, reinterpret_cast<const void*>(table + 32ull * k), sizeof(w));
            std::snprintf(detail, sizeof(detail), "pipeline %s raw e%d: %08x %08x %08x %08x %08x %08x %08x %08x", key, k, w[0], w[1],
                          w[2], w[3], w[4], w[5], w[6], w[7]);
            bx_log_emit(BX_LOG_INFO, "d3d12_xs", "console_evidence", detail);
        }
    }
    for (int k = 0; k < 4; ++k) {
        if (!entries[k].va) continue;
        char f[600];
        floats(f, sizeof(f), entries[k].va, 24);
        std::snprintf(detail, sizeof(detail), "pipeline %s e%d words0-23: %s", key, k, f);
        bx_log_emit(BX_LOG_INFO, "d3d12_xs", "console_evidence", detail);
        floats(f, sizeof(f), entries[k].va + 0x160, 16);
        std::snprintf(detail, sizeof(detail), "pipeline %s e%d words88-103: %s", key, k, f);
        bx_log_emit(BX_LOG_INFO, "d3d12_xs", "console_evidence", detail);
    }
    char f[600];
    floats(f, sizeof(f), vb.BufferLocation, 18);
    std::snprintf(detail, sizeof(detail), "pipeline %s vb0 va=0x%llx stride=%u size=%u first: %s", key,
                  static_cast<unsigned long long>(vb.BufferLocation), vb.StrideInBytes, vb.SizeInBytes, f);
    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "console_evidence", detail);
}

const char* bx_console_key(const BxTranslated* t) { return t ? t->key.c_str() : ""; }

/*
 * Part 4: inline console descriptors. The title writes console-format descriptors straight into
 * its shader-visible heap memory and binds them with SetGraphicsRootDescriptorTable. Each
 * translated draw records the table it used; when the list is submitted, the entries its
 * shaders read are decoded and written to the host heap at the same index.
 */
namespace {

struct PendingDraw {
    std::shared_ptr<BxTranslated> translated;
    uint64_t table;
    D3D12_VERTEX_BUFFER_VIEW vb;   // title view of slot 0
    D3D12_INDEX_BUFFER_VIEW ib;    // title index view
};
std::mutex g_pending_lock;
std::unordered_map<const void*, std::vector<PendingDraw>> g_pending;

} // namespace

void bx_console_list_reset(ID3D12GraphicsCommandList* list) {
    {
        std::lock_guard<std::mutex> guard(g_raster_lock);
        g_raster_set.erase(list);
    }
    std::lock_guard<std::mutex> guard(g_pending_lock);
    g_pending.erase(list);
}

void bx_console_record_draw(const std::shared_ptr<BxTranslated>& translated, ID3D12GraphicsCommandList* list) {
    uint64_t table = 0;
    D3D12_VERTEX_BUFFER_VIEW vb{};
    D3D12_INDEX_BUFFER_VIEW ib{};
    {
        std::lock_guard<std::mutex> guard(g_ev_lock);
        auto t = g_list_table0.find(list);
        if (t != g_list_table0.end()) table = t->second;
        auto v = g_list_vb0.find(list);
        if (v != g_list_vb0.end()) vb = v->second;
        auto x = g_list_ib.find(list);
        if (x != g_list_ib.end()) ib = x->second;
    }
    std::lock_guard<std::mutex> guard(g_pending_lock);
    g_pending[list].push_back({translated, table, vb, ib});
}

void bx_console_resolve(ID3D12Device* device, uint64_t table, const std::vector<std::pair<int, UINT>>& uses,
                        const char* key);

void bx_console_submit(ID3D12CommandList* const* lists, UINT count) {
    std::vector<PendingDraw> draws;
    {
        std::lock_guard<std::mutex> guard(g_pending_lock);
        for (UINT i = 0; i < count; ++i) {
            auto it = g_pending.find(lists[i]);
            if (it == g_pending.end()) continue;
            draws.insert(draws.end(), it->second.begin(), it->second.end());
        }
    }
    // Title memory behind the bound geometry is copied to its host buffer once per range.
    std::vector<std::pair<uint64_t, uint64_t>> synced;
    auto sync = [&](uint64_t va, uint64_t size) {
        if (!va || !size) return;
        for (const auto& r : synced) {
            if (va >= r.first && va + size <= r.first + r.second) return;
        }
        synced.push_back({va, size});
        bx_xbox_sync_title_range(va, size);
    };
    for (const PendingDraw& d : draws) {
        sync(d.vb.BufferLocation, d.vb.SizeInBytes);
        sync(d.ib.BufferLocation, d.ib.SizeInBytes);
        if (d.translated && d.table) bx_console_resolve(d.translated->device, d.table, d.translated->uses, d.translated->key.c_str());
    }
}

/*
 * Part 5: descriptor markers. On the console a descriptor is 32 bytes of memory the driver writes
 * at the handle, and titles copy those bytes themselves (memcpy into per-draw tables). With
 * translation enabled, every CBV/SRV creation also writes a marker there: a magic word and the
 * id of a registry entry holding the host view. At submission, the table entries a translated
 * draw reads are decoded from their markers and written to the host heap at the same index.
 */
namespace {

constexpr uint32_t kMarkerMagic = 0x31445842u;   // "BXD1"

struct View {
    int kind = 0;   // 1 CBV, 2 SRV
    D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{};
    uint64_t title_va = 0;                // title address of the viewed bytes (CBV, placed buffer SRV)
    uint64_t title_size = 0;
    ID3D12Resource* resource = nullptr;   // SRV: host resource, referenced
    bool has_srv_desc = false;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
};

std::mutex g_view_lock;
std::vector<View> g_views(1);   // id 0 unused
std::unordered_map<std::string, uint32_t> g_view_ids;

bool writable(uint64_t va, size_t size) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!va || !VirtualQuery(reinterpret_cast<void*>(va), &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT) return false;
    const DWORD p = mbi.Protect & 0xff;
    if (p != PAGE_READWRITE && p != PAGE_EXECUTE_READWRITE && p != PAGE_WRITECOPY) return false;
    return va + size <= reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize;
}

uint32_t intern(const std::string& key, const View& v) {
    std::lock_guard<std::mutex> guard(g_view_lock);
    auto it = g_view_ids.find(key);
    if (it != g_view_ids.end()) return it->second;
    const uint32_t id = static_cast<uint32_t>(g_views.size());
    g_views.push_back(v);
    if (v.resource) v.resource->AddRef();
    g_view_ids[key] = id;
    return id;
}

void write_marker(uint64_t dest, uint32_t id) {
    if (!writable(dest, 32)) return;
    uint32_t w[8] = {kMarkerMagic, id, ~id, 0, 0, 0, 0, 0};
    std::memcpy(reinterpret_cast<void*>(dest), w, sizeof(w));
}

} // namespace

void bx_console_mark_cbv(uint64_t dest, const D3D12_CONSTANT_BUFFER_VIEW_DESC& host_desc, uint64_t title_va) {
    if (!cache_folder() || !dest) return;
    View v;
    v.kind = 1;
    v.cbv = host_desc;
    v.title_va = title_va;
    v.title_size = host_desc.SizeInBytes;
    char key[64];
    std::snprintf(key, sizeof(key), "c%llx:%u", static_cast<unsigned long long>(host_desc.BufferLocation), host_desc.SizeInBytes);
    write_marker(dest, intern(key, v));
}

void bx_console_mark_srv(uint64_t dest, ID3D12Resource* host, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                         uint64_t title_va, uint64_t title_size) {
    if (!cache_folder() || !dest || !host) return;
    View v;
    v.kind = 2;
    v.resource = host;
    v.title_va = title_va;
    v.title_size = title_size;
    v.has_srv_desc = desc != nullptr;
    if (desc) v.srv = *desc;
    std::string key = "s" + std::to_string(reinterpret_cast<uintptr_t>(host)) + ":" + std::to_string(title_va) + ":";
    if (desc) key.append(reinterpret_cast<const char*>(desc), sizeof(*desc));
    write_marker(dest, intern(key, v));
}

void bx_console_copy_title(uint64_t dest, uint64_t src, UINT count) {
    if (!cache_folder() || !dest || !src || dest == src) return;
    if (!readable(src, 32ull * count) || !writable(dest, 32ull * count)) return;
    std::memmove(reinterpret_cast<void*>(dest), reinterpret_cast<const void*>(src), 32ull * count);
}

namespace {
/* Constant data is copied from title memory into a BetterXen upload ring at 256-byte-aligned
   offsets, so it does not depend on the view kind, the shadow buffers or the title's alignment.
   The ring wraps; with a few draws per frame, data in flight is never overwritten. */
bool constant_copy(ID3D12Device* device, uint64_t title_va, uint64_t size, D3D12_CONSTANT_BUFFER_VIEW_DESC* out) {
    constexpr uint64_t kRing = 16ull << 20;
    static ID3D12Resource* ring = nullptr;
    static uint8_t* mapped = nullptr;
    static uint64_t cursor = 0;
    static std::mutex lock;
    if (size > 65536 || !readable(title_va, size)) return false;
    std::lock_guard<std::mutex> guard(lock);
    if (!ring) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = kRing;
        d.Height = d.DepthOrArraySize = d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                   __uuidof(ID3D12Resource), reinterpret_cast<void**>(&ring))) ||
            FAILED(ring->Map(0, nullptr, reinterpret_cast<void**>(&mapped)))) {
            ring = nullptr;
            return false;
        }
    }
    const uint64_t aligned = (size + 255) & ~255ull;
    if (cursor + aligned > kRing) cursor = 0;
    std::memset(mapped + cursor, 0, aligned);
    std::memcpy(mapped + cursor, reinterpret_cast<const void*>(title_va), size);
    out->BufferLocation = ring->GetGPUVirtualAddress() + cursor;
    out->SizeInBytes = static_cast<UINT>(aligned);
    cursor += aligned;
    return true;
}
} // namespace

void bx_console_resolve(ID3D12Device* device, uint64_t table, const std::vector<std::pair<int, UINT>>& uses,
                        const char* key) {
    static std::atomic<int> logged{0};
    for (const auto& use : uses) {
        const uint64_t entry = table + 32ull * use.second;
        uint32_t w[8] = {};
        if (!readable(entry, sizeof(w))) continue;
        std::memcpy(w, reinterpret_cast<const void*>(entry), sizeof(w));
        View v;
        bool ok = w[0] == kMarkerMagic && w[2] == ~w[1];
        if (ok) {
            std::lock_guard<std::mutex> guard(g_view_lock);
            ok = w[1] < g_views.size();
            if (ok) v = g_views[w[1]];
        }
        const D3D12_CPU_DESCRIPTOR_HANDLE host = bx_xbox_host_cpu_handle({static_cast<SIZE_T>(entry)});
        D3D12_CONSTANT_BUFFER_VIEW_DESC c{};
        if (ok && use.first == 1 && v.title_va && v.title_size && constant_copy(device, v.title_va, v.title_size, &c)) {
            device->CreateConstantBufferView(&c, host);
            static std::mutex shown_lock;
            static std::unordered_map<std::string, int> shown_per_key;
            bool show = false;
            if (profile_on()) {
                std::lock_guard<std::mutex> guard(shown_lock);
                show = ++shown_per_key[key] <= 3;
            }
            if (show) {
                char f[600], detail[760];
                floats(f, sizeof(f), v.title_va, 16);
                std::snprintf(detail, sizeof(detail), "resolve %s entry %u kind %d va=0x%llx size=%llu w0-15: %s", key, use.second,
                              v.kind, static_cast<unsigned long long>(v.title_va),
                              static_cast<unsigned long long>(v.title_size), f);
                bx_log_emit(BX_LOG_INFO, "d3d12_xs", "console_evidence", detail);
                if (v.title_size >= 416) {
                    floats(f, sizeof(f), v.title_va + 0x160, 16);
                    std::snprintf(detail, sizeof(detail), "resolve %s entry %u w88-103: %s", key, use.second, f);
                    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "console_evidence", detail);
                }
            }
        } else if (ok && use.first == 2 && v.kind == 2) {
            ID3D12Resource* viewed = bx_xbox_upload_linear_texture(v.resource);
            device->CreateShaderResourceView(viewed, v.has_srv_desc ? &v.srv : nullptr, host);
            static std::atomic<int> shown{0};
            if (profile_on() && (shown.fetch_add(1) % 200) < 2) {
                const D3D12_RESOURCE_DESC r = v.resource->GetDesc();
                char detail[240];
                std::snprintf(detail, sizeof(detail), "resolve %s entry %u texture %p dim=%d %llux%u mips=%u fmt=%d viewfmt=%d viewdim=%d",
                              key, use.second, static_cast<void*>(v.resource), static_cast<int>(r.Dimension), static_cast<unsigned long long>(r.Width), r.Height,
                              r.MipLevels, static_cast<int>(r.Format), v.has_srv_desc ? static_cast<int>(v.srv.Format) : -1,
                              v.has_srv_desc ? static_cast<int>(v.srv.ViewDimension) : -1);
                bx_log_emit(BX_LOG_INFO, "d3d12_xs", "console_evidence", detail);
                const uint64_t va = bx_xbox_shadow_title_va(v.resource);
                uint64_t nonzero = 0, sampled = 0;
                if (va && r.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
                    const uint64_t bytes = r.Width * r.Height * 4;
                    for (uint64_t off = 0; off + 4096 <= bytes; off += 1ull << 20) {
                        if (!readable(va + off, 4096)) break;
                        const auto* px = reinterpret_cast<const uint8_t*>(va + off);
                        for (int k = 0; k < 4096; ++k) nonzero += px[k] != 0;
                        sampled += 4096;
                    }
                }
                std::snprintf(detail, sizeof(detail), "resolve %s entry %u texture title_va=0x%llx sampled=%llu nonzero=%llu", key,
                              use.second, static_cast<unsigned long long>(va), static_cast<unsigned long long>(sampled),
                              static_cast<unsigned long long>(nonzero));
                bx_log_emit(BX_LOG_INFO, "d3d12_xs", "console_evidence", detail);
            }
        } else if (logged.fetch_add(1) < 24) {
            char detail[256];
            std::snprintf(detail, sizeof(detail), "pipeline %s entry %u (%s): no usable marker (kind %d): %08x %08x %08x %08x %08x %08x %08x %08x",
                          key, use.second, use.first == 1 ? "CB" : "texture", ok ? v.kind : 0, w[0], w[1], w[2], w[3], w[4], w[5],
                          w[6], w[7]);
            bx_log_emit(BX_LOG_WARN, "d3d12_xs", "console_descriptor", detail);
        }
    }
}

void bx_console_note_root_srv(ID3D12GraphicsCommandList*, UINT param, uint64_t title_va) {
    if (!profile_on()) return;
    static std::atomic<int> n{0};
    if (n.fetch_add(1) >= 6) return;
    char detail[700] = "unreadable";
    if (readable(title_va, 160)) {
        uint32_t w[8];
        std::memcpy(w, reinterpret_cast<const void*>(title_va), sizeof(w));
        char f[420];
        floats(f, sizeof(f), title_va + 32, 32);
        std::snprintf(detail, sizeof(detail), "root_srv param=%u va=0x%llx hdr: %08x %08x %08x %08x %08x %08x %08x %08x data@32: %s", param,
                      static_cast<unsigned long long>(title_va), w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], f);
    }
    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "console_evidence", detail);
}

void bx_console_draw_state(const char* key, ID3D12GraphicsCommandList* list, UINT count, UINT instances, UINT start, INT base,
                           bool indexed) {
    static std::mutex lock;
    static std::unordered_map<std::string, int> shown;
    {
        std::lock_guard<std::mutex> guard(lock);
        if (++shown[key] > 3) return;
    }
    ListState s;
    D3D12_INDEX_BUFFER_VIEW ib{};
    D3D12_VERTEX_BUFFER_VIEW vb{};
    {
        std::lock_guard<std::mutex> guard(g_raster_lock);
        auto it = g_list_state.find(list);
        if (it != g_list_state.end()) s = it->second;
    }
    {
        std::lock_guard<std::mutex> guard(g_ev_lock);
        auto x = g_list_ib.find(list);
        if (x != g_list_ib.end()) ib = x->second;
        auto v = g_list_vb0.find(list);
        if (v != g_list_vb0.end()) vb = v->second;
    }
    char indices[160] = "";
    if (indexed && ib.BufferLocation && ib.Format == DXGI_FORMAT_R16_UINT && readable(ib.BufferLocation + 2ull * start, 2ull * 12)) {
        const auto* p = reinterpret_cast<const uint16_t*>(ib.BufferLocation + 2ull * start);
        std::snprintf(indices, sizeof(indices), " indices: %u %u %u %u %u %u %u %u %u %u %u %u", p[0], p[1], p[2], p[3], p[4], p[5], p[6],
                      p[7], p[8], p[9], p[10], p[11]);
    }
    D3D12_GPU_VIRTUAL_ADDRESS host_vb = 0, host_ib = 0;
    const bool vb_backed = vb.BufferLocation && bx_xbox_try_host_gpu_va(vb.BufferLocation, &host_vb);
    const bool ib_backed = ib.BufferLocation && bx_xbox_try_host_gpu_va(ib.BufferLocation, &host_ib);
    char detail[700];
    std::snprintf(detail, sizeof(detail),
                  "pipeline %s %s count=%u instances=%u start=%u base=%d topology=%d viewports=%u [%.1f %.1f %.1f %.1f z %.2f..%.2f] "
                  "scissors=%u [%ld %ld %ld %ld] vb=0x%llx/%u/%u backed=%d ib=0x%llx/%u fmt=%d backed=%d%s",
                  key, indexed ? "indexed" : "non-indexed", count, instances, start, base, s.topology, s.viewports, s.viewport.TopLeftX,
                  s.viewport.TopLeftY, s.viewport.Width, s.viewport.Height, s.viewport.MinDepth, s.viewport.MaxDepth, s.scissors,
                  s.scissor.left, s.scissor.top, s.scissor.right, s.scissor.bottom,
                  static_cast<unsigned long long>(vb.BufferLocation), vb.SizeInBytes, vb.StrideInBytes, vb_backed ? 1 : 0,
                  static_cast<unsigned long long>(ib.BufferLocation), ib.SizeInBytes, static_cast<int>(ib.Format), ib_backed ? 1 : 0,
                  indices);
    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "console_state", detail);
}



/*
 * Console rectangle lists. D3D_PRIMITIVE_TOPOLOGY_RECTLIST (17, an Xbox extension in the GDK
 * header) takes three vertices per rectangle; the fourth corner is v0 + v2 - v1. PC Direct3D 12
 * has no such primitive and the host draws the three vertices as one triangle, half the
 * rectangle. Each rectangle is drawn here as a four-vertex strip (v1, v2, v0, v3), which keeps
 * the winding of (v0, v1, v2). The fourth vertex is computed per input element for the float and
 * 8-bit normalised formats seen so far; any other element copies v2's value (logged once).
 */
bool bx_console_draw_rect_list(BxTranslated* t, ID3D12GraphicsCommandList* list, UINT vertices, UINT instances,
                               UINT first_vertex, UINT first_instance) {
    constexpr int kRectList = 17;
    if (!t || !t->stream_layout || vertices < 3) return false;
    D3D12_VERTEX_BUFFER_VIEW vb{};
    {
        std::lock_guard<std::mutex> guard(g_raster_lock);
        auto it = g_list_state.find(list);
        if (it == g_list_state.end() || it->second.topology != kRectList) return false;
    }
    {
        std::lock_guard<std::mutex> guard(g_ev_lock);
        auto v = g_list_vb0.find(list);
        if (v != g_list_vb0.end()) vb = v->second;
    }
    const UINT stride = vb.StrideInBytes;
    if (!vb.BufferLocation || !stride || stride > 256) return false;
    const UINT rects = vertices / 3;
    std::vector<uint8_t> out(static_cast<size_t>(rects) * 4 * stride);
    for (UINT r = 0; r < rects; ++r) {
        const uint64_t at = vb.BufferLocation + static_cast<uint64_t>(first_vertex + 3 * r) * stride;
        if (!readable(at, 3ull * stride)) return false;
        const auto* v0 = reinterpret_cast<const uint8_t*>(at);
        const uint8_t* v1 = v0 + stride;
        const uint8_t* v2 = v1 + stride;
        uint8_t* dst = &out[static_cast<size_t>(r) * 4 * stride];
        std::memcpy(dst, v1, stride);
        std::memcpy(dst + stride, v2, stride);
        std::memcpy(dst + 2 * stride, v0, stride);
        uint8_t* v3 = dst + 3 * stride;
        std::memcpy(v3, v2, stride);
        for (const D3D12_INPUT_ELEMENT_DESC& e : t->elements) {
            if (e.InputSlot != 0 || e.AlignedByteOffset >= stride) continue;
            int floats = 0, bytes = 0;
            switch (e.Format) {
            case DXGI_FORMAT_R32G32B32A32_FLOAT: floats = 4; break;
            case DXGI_FORMAT_R32G32B32_FLOAT: floats = 3; break;
            case DXGI_FORMAT_R32G32_FLOAT: floats = 2; break;
            case DXGI_FORMAT_R32_FLOAT: floats = 1; break;
            case DXGI_FORMAT_R8G8B8A8_UNORM:
            case DXGI_FORMAT_B8G8R8A8_UNORM: bytes = 4; break;
            default: {
                static std::atomic<bool> logged{false};
                if (!logged.exchange(true)) {
                    char detail[120];
                    std::snprintf(detail, sizeof(detail), "rectangle list: element format %d is copied from the third vertex",
                                  static_cast<int>(e.Format));
                    bx_log_emit(BX_LOG_WARN, "d3d12_xs", "console_rect_list", detail);
                }
            }
            }
            const UINT off = e.AlignedByteOffset;
            for (int i = 0; i < floats && off + 4u * (i + 1) <= stride; ++i) {
                float a, b, c;
                std::memcpy(&a, v0 + off + 4 * i, 4);
                std::memcpy(&b, v1 + off + 4 * i, 4);
                std::memcpy(&c, v2 + off + 4 * i, 4);
                const float d = a + c - b;
                std::memcpy(v3 + off + 4 * i, &d, 4);
            }
            for (int i = 0; i < bytes && off + i < stride; ++i) {
                const int d = static_cast<int>(v0[off + i]) + v2[off + i] - v1[off + i];
                v3[off + i] = static_cast<uint8_t>(d < 0 ? 0 : d > 255 ? 255 : d);
            }
        }
    }
    D3D12_CONSTANT_BUFFER_VIEW_DESC placed{};
    if (!constant_copy(t->device, reinterpret_cast<uint64_t>(out.data()), out.size(), &placed)) return false;
    const D3D12_VERTEX_BUFFER_VIEW host{placed.BufferLocation, static_cast<UINT>(out.size()), stride};
    list->IASetVertexBuffers(0, 1, &host);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    for (UINT r = 0; r < rects; ++r) list->DrawInstanced(4, instances, 4 * r, first_instance);
    // Put the title's own slot-0 binding back; its topology stays whatever it sets next.
    D3D12_VERTEX_BUFFER_VIEW restore = vb;
    if (bx_xbox_try_host_gpu_va(vb.BufferLocation, &restore.BufferLocation)) list->IASetVertexBuffers(0, 1, &restore);
    static std::atomic<uint64_t> drawn{0};
    const uint64_t k = ++drawn;
    if ((k & (k - 1)) == 0) {
        char detail[120];
        std::snprintf(detail, sizeof(detail), "rectangle list drawn as triangle strips (%u rectangle(s), stride %u); total=%llu", rects,
                      stride, static_cast<unsigned long long>(k));
        bx_log_emit(BX_LOG_INFO, "d3d12_xs", "console_rect_list", detail);
    }
    return true;
}
