/*
 * Console graphics pipelines translated at first draw (#720). Opt-in: BX_CONSOLE_SHADERS=1.
 *
 * A title's pipelines carry console shaders (RDNA 2 code), which the shader gate refuses. A
 * refused stream pipeline that is a plain vertex/pixel pair is kept here with its stream. When
 * it is first drawn:
 *   1. bx_shader_bridge.dll translates the pair to HLSL (bx_shader_translate_pair);
 *   2. the HLSL is compiled to DXIL with dxcompiler.dll, the GDK's PC compiler that `bx-cli run`
 *      stages beside the shims. Compiled shaders are kept on disk, named by the FNV-1a hash of
 *      their source, so a later run compiles nothing it has seen and a translator change can
 *      never reuse an old result;
 *   3. a host pipeline is created from the title's own stream with three substitutions: the two
 *      shaders, the input layout the translated vertex shader expects, and the formats of the
 *      render targets bound at the draw (the title binds targets whose formats differ from the
 *      ones a pipeline was created for, and a Metal pipeline must match its attachments). One
 *      host pipeline is kept per bound format set.
 * Translation happens at the draw and not at creation because a title creates far more
 * pipelines than it draws.
 *
 * Translated shaders read entry k of root parameter i's descriptor table as register k of space
 * 100 + i (b for constant buffers, t for textures), and sample with s0 of space 100. Every root
 * signature is therefore widened with those ranges, overlapping the title's own, and with one
 * static sampler. That sampler is linear and wrapping whatever the title asked for: the console
 * sampler a shader names is not decoded yet.
 *
 * Root signature layouts (#715). A console shader's root arguments are packed values in
 * root-parameter order, so which register holds which parameter depends on the parameter list
 * (docs/research/console-shader-abi.md). Each root signature's list is kept with its host object
 * and handed to the translator (bx_shader_translate_pair_rooted). Root CBVs, SRVs, UAVs and
 * constants are then declared at the title's own registers, which the root signature already
 * has; only descriptor tables need the widening above.
 *
 * Not handled here, and logged when met: pipelines with other stages, stream output or view
 * instancing; table entries beyond the widened range.
 */
#include "console_pipelines.h"

#include "console_formats.h"
#include "proxy.h"
#include "xbox_facade.h"

#include "bx_log.h"
#include "bx_shader_bridge.h"

#include <dxcapi.h>

#include <atomic>
#include <memory>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace {

constexpr UINT kWidenedEntries = 8;      // registers 0..7 of each widened space
constexpr UINT kFirstSpace = 100;        // space of root parameter 0's table

bool env_is_one(const char* name) {
    char value[8] = {};
    const DWORD n = GetEnvironmentVariableA(name, value, sizeof(value));
    return n == 1 && value[0] == '1';
}

void log(bx_log_level_t level, const char* event, const char* fmt, ...) {
    char detail[700];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(detail, sizeof(detail), fmt, args);
    va_end(args);
    bx_log_emit(level, "d3d12_xs", event, detail);
}

/* Logs the 1st, 2nd, 4th, ... occurrence, with the running total. */
bool sampled(std::atomic<uint64_t>& counter, uint64_t* total) {
    *total = ++counter;
    return (*total & (*total - 1)) == 0;
}

uint64_t fnv1a64(const void* data, size_t size) {
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < size; ++i) h = (h ^ static_cast<const uint8_t*>(data)[i]) * 1099511628211ull;
    return h;
}

/* A library beside d3d12_xs.dll, where bx-cli stages the bridge and the compiler; otherwise by
   the process's search path (a shim loaded from the executable's own folder is not in the staged
   one). */
HMODULE load_beside(const wchar_t* name) {
    HMODULE self = nullptr;
    wchar_t path[MAX_PATH];
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&load_beside), &self)) {
        const DWORD length = GetModuleFileNameW(self, path, MAX_PATH);
        wchar_t* slash = length && length < MAX_PATH ? std::wcsrchr(path, L'\\') : nullptr;
        if (slash && static_cast<size_t>(slash + 1 - path) + std::wcslen(name) + 1 <= MAX_PATH) {
            std::wcscpy(slash + 1, name);
            if (HMODULE module = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)) return module;
        }
    }
    return LoadLibraryW(name);
}

/* ---- Translation and compilation -------------------------------------------------------- */

using TranslateFn = bx_shader_status_t (*)(const uint8_t*, size_t, const uint8_t*, size_t, bx_shader_pair_translation_t*);
using FreeTranslationFn = void (*)(bx_shader_pair_translation_t*);
using TranslateRootedFn = bx_shader_status_t (*)(const uint8_t*, size_t, const uint8_t*, size_t, const bx_shader_root_layout_t*,
                                                 bx_shader_pair_translation_t*);

struct Tools {
    TranslateFn translate = nullptr;
    TranslateRootedFn translate_rooted = nullptr;   // absent in an older bridge: every parameter is then taken for a table
    FreeTranslationFn release = nullptr;
    DxcCreateInstanceProc dxc = nullptr;
};

const Tools& tools() {
    static const Tools loaded = [] {
        Tools t;
        if (HMODULE bridge = load_beside(L"bx_shader_bridge.dll")) {
            t.translate = reinterpret_cast<TranslateFn>(reinterpret_cast<void*>(GetProcAddress(bridge, "bx_shader_translate_pair")));
            t.release = reinterpret_cast<FreeTranslationFn>(
                reinterpret_cast<void*>(GetProcAddress(bridge, "bx_shader_free_pair_translation")));
            t.translate_rooted = reinterpret_cast<TranslateRootedFn>(
                reinterpret_cast<void*>(GetProcAddress(bridge, "bx_shader_translate_pair_rooted")));
        }
        if (HMODULE dxc = load_beside(L"dxcompiler.dll")) {
            t.dxc = reinterpret_cast<DxcCreateInstanceProc>(reinterpret_cast<void*>(GetProcAddress(dxc, "DxcCreateInstance")));
        }
        if (!t.translate || !t.release) {
            log(BX_LOG_WARN, "console_shaders", "bx_shader_bridge.dll has no bx_shader_translate_pair; console pipelines stay undrawn");
        }
        if (!t.dxc) {
            log(BX_LOG_WARN, "console_shaders",
                "dxcompiler.dll not found (bx-cli run stages the GDK's for the target build, or with "
                "--gdk-libraries); console pipelines stay undrawn");
        }
        return t;
    }();
    return loaded;
}

/* The folder compiled shaders are kept in: BX_SHADER_CACHE, or
   %LOCALAPPDATA%\BetterXen\shader-cache. Empty when neither can be made. */
const std::string& cache_folder() {
    static const std::string folder = [] {
        char value[MAX_PATH] = {};
        DWORD n = GetEnvironmentVariableA("BX_SHADER_CACHE", value, sizeof(value));
        std::string path;
        if (n > 0 && n < sizeof(value)) {
            path = value;
        } else {
            n = GetEnvironmentVariableA("LOCALAPPDATA", value, sizeof(value));
            if (n == 0 || n >= sizeof(value)) return std::string();
            path = std::string(value) + "\\BetterXen";
            CreateDirectoryA(path.c_str(), nullptr);
            path += "\\shader-cache";
        }
        CreateDirectoryA(path.c_str(), nullptr);
        const DWORD attributes = GetFileAttributesA(path.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY)) {
            log(BX_LOG_WARN, "console_shaders", "shader cache folder cannot be created; shaders are compiled every run");
            return std::string();
        }
        return path;
    }();
    return folder;
}

bool read_file(const std::string& path, std::vector<uint8_t>& out) {
    HANDLE file = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart < (64ll << 20);
    if (ok) {
        out.resize(static_cast<size_t>(size.QuadPart));
        DWORD got = 0;
        ok = ReadFile(file, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) && got == out.size();
    }
    CloseHandle(file);
    return ok;
}

/* Writes through a temporary name, so a reader never sees half a file. */
void write_file(const std::string& path, const void* data, size_t size) {
    char temporary[MAX_PATH + 32];
    std::snprintf(temporary, sizeof(temporary), "%s.%lu.tmp", path.c_str(), static_cast<unsigned long>(GetCurrentThreadId()));
    HANDLE file = CreateFileA(temporary, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD put = 0;
    const bool ok = WriteFile(file, data, static_cast<DWORD>(size), &put, nullptr) && put == size;
    CloseHandle(file);
    if (!ok || !MoveFileExA(temporary, path.c_str(), MOVEFILE_REPLACE_EXISTING)) DeleteFileA(temporary);
}

std::atomic<uint64_t> g_compiled{0};
std::atomic<uint64_t> g_from_cache{0};

/* HLSL to DXIL (entry `main`), from the disk cache when this source was compiled before. */
bool compile(const uint8_t* source, size_t size, bool pixel, std::vector<uint8_t>& out, std::string& why) {
    const std::string_view hlsl(reinterpret_cast<const char*>(source), size);
    const bool heap_indexed = hlsl.find("ResourceDescriptorHeap[") != std::string_view::npos ||
                              hlsl.find("SamplerDescriptorHeap[") != std::string_view::npos;
    const LPCWSTR target = pixel ? (heap_indexed ? L"ps_6_6" : L"ps_6_0")
                                 : (heap_indexed ? L"vs_6_6" : L"vs_6_0");
    char name[48];
    std::snprintf(name, sizeof(name), "\\%016llx.%s%s.dxil", static_cast<unsigned long long>(fnv1a64(source, size)),
                  pixel ? "ps" : "vs", heap_indexed ? "_6_6" : "");
    const std::string cached = cache_folder().empty() ? std::string() : cache_folder() + name;
    if (!cached.empty() && read_file(cached, out)) {
        ++g_from_cache;
        return true;
    }
    const Tools& t = tools();
    if (!t.dxc) {
        why = "no dxcompiler.dll";
        return false;
    }
    IDxcCompiler3* compiler = nullptr;
    HRESULT hr = t.dxc(CLSID_DxcCompiler, __uuidof(IDxcCompiler3), reinterpret_cast<void**>(&compiler));
    if (FAILED(hr) || !compiler) {
        why = "DxcCreateInstance failed";
        return false;
    }
    const DxcBuffer buffer{source, size, DXC_CP_UTF8};
    LPCWSTR arguments[] = {L"-T", target, L"-E", L"main"};
    IDxcResult* result = nullptr;
    hr = compiler->Compile(&buffer, arguments, 4, nullptr, __uuidof(IDxcResult), reinterpret_cast<void**>(&result));
    HRESULT status = hr;
    if (SUCCEEDED(hr) && result) result->GetStatus(&status);
    bool ok = false;
    if (SUCCEEDED(status) && result) {
        IDxcBlob* code = nullptr;
        if (SUCCEEDED(result->GetResult(&code)) && code && code->GetBufferSize()) {
            const auto* bytes = static_cast<const uint8_t*>(code->GetBufferPointer());
            out.assign(bytes, bytes + code->GetBufferSize());
            ok = true;
        }
        if (code) code->Release();
    }
    if (!ok) {
        why = "the compiler refused the translated source";
        IDxcBlobEncoding* errors = nullptr;
        if (result && SUCCEEDED(result->GetErrorBuffer(&errors)) && errors && errors->GetBufferSize()) {
            why += ": ";
            why.append(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize() < 300 ? errors->GetBufferSize() : 300);
        }
        if (errors) errors->Release();
    }
    if (result) result->Release();
    compiler->Release();
    if (ok) {
        ++g_compiled;
        if (!cached.empty()) write_file(cached, out.data(), out.size());
    }
    return ok;
}

/* ---- Render targets bound per list ------------------------------------------------------- */

struct Targets {
    bool known = false;
    UINT count = 0;
    DXGI_FORMAT rtv[8] = {};
    DXGI_FORMAT dsv = DXGI_FORMAT_UNKNOWN;
};

std::mutex g_target_lock;
std::unordered_map<SIZE_T, DXGI_FORMAT> g_rtv_formats;
std::unordered_map<SIZE_T, DXGI_FORMAT> g_dsv_formats;
std::unordered_map<const void*, Targets> g_list_targets;

/* ---- Root signatures ----------------------------------------------------------------------- */

using DeserializerFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, REFIID, void**);
using SerializeFn = HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);

template <typename Fn>
Fn host_d3d12(const char* name) {
    HMODULE d3d12 = LoadLibraryA("d3d12.dll");
    return d3d12 ? reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(d3d12, name))) : nullptr;
}

/* What the translator needs to know about a root signature: its parameters and flags. */
struct RootLayout {
    std::vector<bx_shader_root_parameter_t> parameters;
    UINT flags = 0;
};

std::mutex g_root_lock;
std::unordered_map<const void*, std::shared_ptr<RootLayout>> g_root_layouts;   // by host root signature

/* The layout of a serialized root signature, or nullptr when it cannot be read. */
std::shared_ptr<RootLayout> read_layout(const void* blob, size_t size) {
    static const DeserializerFn deserialize = host_d3d12<DeserializerFn>("D3D12CreateVersionedRootSignatureDeserializer");
    if (!deserialize || !blob || !size) return nullptr;
    ID3D12VersionedRootSignatureDeserializer* d = nullptr;
    if (FAILED(deserialize(blob, size, __uuidof(ID3D12VersionedRootSignatureDeserializer), reinterpret_cast<void**>(&d))) || !d) {
        return nullptr;
    }
    std::shared_ptr<RootLayout> layout;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* v = nullptr;
    if (SUCCEEDED(d->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &v)) && v) {
        layout = std::make_shared<RootLayout>();
        layout->flags = static_cast<UINT>(v->Desc_1_1.Flags);
        for (UINT i = 0; i < v->Desc_1_1.NumParameters; ++i) {
            const D3D12_ROOT_PARAMETER1& p = v->Desc_1_1.pParameters[i];
            bx_shader_root_parameter_t out{};
            out.type = static_cast<uint32_t>(p.ParameterType);
            if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
                out.num_32bit_values = p.Constants.Num32BitValues;
                out.shader_register = p.Constants.ShaderRegister;
                out.register_space = p.Constants.RegisterSpace;
            } else if (p.ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
                out.shader_register = p.Descriptor.ShaderRegister;
                out.register_space = p.Descriptor.RegisterSpace;
            }
            layout->parameters.push_back(out);
        }
    }
    d->Release();
    return layout;
}

/* The title's root signature with the translated shaders' ranges and sampler added, or nullptr. */
ID3DBlob* widen(const void* blob, size_t size) {
    static const DeserializerFn deserialize = host_d3d12<DeserializerFn>("D3D12CreateVersionedRootSignatureDeserializer");
    static const SerializeFn serialize = host_d3d12<SerializeFn>("D3D12SerializeVersionedRootSignature");
    if (!deserialize || !serialize) return nullptr;
    ID3D12VersionedRootSignatureDeserializer* d = nullptr;
    if (FAILED(deserialize(blob, size, __uuidof(ID3D12VersionedRootSignatureDeserializer), reinterpret_cast<void**>(&d))) || !d) {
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
            const auto& table = params[i].DescriptorTable;
            if (table.NumDescriptorRanges && table.pDescriptorRanges[0].RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) continue;
            ranges[i].assign(table.pDescriptorRanges, table.pDescriptorRanges + table.NumDescriptorRanges);
            for (D3D12_DESCRIPTOR_RANGE_TYPE type : {D3D12_DESCRIPTOR_RANGE_TYPE_CBV, D3D12_DESCRIPTOR_RANGE_TYPE_SRV}) {
                D3D12_DESCRIPTOR_RANGE1 r{};
                r.RangeType = type;
                r.NumDescriptors = kWidenedEntries;
                r.BaseShaderRegister = 0;
                r.RegisterSpace = kFirstSpace + static_cast<UINT>(i);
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
        s.RegisterSpace = kFirstSpace;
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
        if (FAILED(serialize(&wide, &out, &errors))) out = nullptr;
        if (errors) errors->Release();
    }
    d->Release();
    return out;
}

} // namespace

bool bx_console_compile_hlsl(const char* source, bool pixel, std::vector<uint8_t>& out, std::string& why) {
    return compile(reinterpret_cast<const uint8_t*>(source), std::strlen(source), pixel, out, why);
}

bool bx_console_shaders_enabled() {
    static const bool enabled = [] {
        const bool on = env_is_one("BX_CONSOLE_SHADERS");
        if (on) log(BX_LOG_INFO, "console_shaders", "enabled: refused vertex/pixel pipelines are translated when first drawn");
        return on;
    }();
    return enabled;
}

namespace {
/* Keeps the layout of the title's blob with the host root signature just created from it. */
void remember_layout(void* host_root, const void* blob, size_t size) {
    std::shared_ptr<RootLayout> layout = read_layout(blob, size);
    std::lock_guard<std::mutex> guard(g_root_lock);
    if (layout) {
        g_root_layouts[host_root] = std::move(layout);
    } else {
        g_root_layouts.erase(host_root);   // an address reused by a signature that cannot be read
    }
}
} // namespace

HRESULT bx_console_create_root_signature(ID3D12Device* device, UINT node_mask, const void* blob, SIZE_T size, REFIID riid,
                                         void** ppv) {
    if (bx_console_shaders_enabled() && blob && size) {
        static std::atomic<uint64_t> refused{0};
        ID3DBlob* wide = widen(blob, size);
        if (wide) {
            const HRESULT hr = device->CreateRootSignature(node_mask, wide->GetBufferPointer(), wide->GetBufferSize(), riid, ppv);
            wide->Release();
            if (SUCCEEDED(hr)) {
                remember_layout(*ppv, blob, size);
                return hr;
            }
        }
        uint64_t total = 0;
        if (sampled(refused, &total)) {
            log(BX_LOG_WARN, "console_root_signature",
                "a root signature could not be widened for translated shaders (%s); the title's own is used; total=%llu",
                wide ? "the host refused the widened form" : "it could not be read or serialized", static_cast<unsigned long long>(total));
        }
        const HRESULT hr = device->CreateRootSignature(node_mask, blob, size, riid, ppv);
        if (SUCCEEDED(hr)) remember_layout(*ppv, blob, size);
        return hr;
    }
    return device->CreateRootSignature(node_mask, blob, size, riid, ppv);
}

/* ---- Pipelines --------------------------------------------------------------------------- */

struct BxConsolePipeline {
    ID3D12Device2* device = nullptr;       // referenced
    ID3D12RootSignature* root = nullptr;   // host object, referenced
    std::vector<uint8_t> stream;           // host stream, shader slots patched per variant
    size_t vs_at = SIZE_MAX, ps_at = SIZE_MAX, layout_at = SIZE_MAX, rt_at = SIZE_MAX, ds_at = SIZE_MAX;
    std::vector<uint8_t> vs_code, ps_code; // the title's stages
    std::vector<D3D12_INPUT_ELEMENT_DESC> title_elements;
    std::vector<std::pair<std::string, UINT>> title_semantics;   // each element's semantic name and index

    std::mutex lock;
    enum class State { Untried, Ready, Failed } state = State::Untried;
    char key[40] = {};
    std::vector<uint8_t> vs_dxil, ps_dxil;
    std::vector<D3D12_INPUT_ELEMENT_DESC> elements;   // the host input layout
    std::vector<BxConsoleUse> uses;                   // table entries the shaders read
    std::unordered_map<std::string, ID3D12PipelineState*> variants;

    ~BxConsolePipeline() {
        for (auto& v : variants) {
            if (v.second) v.second->Release();
        }
        if (root) root->Release();
        if (device) device->Release();
    }
};

/* One element of a shader's input signature (DXBC ISGN or ISG1 chunk). */
struct SignatureInput {
    std::string name;
    UINT index = 0;
    UINT system_value = 0;
    UINT reg = 0;
};

/* The input signature of a shader container, or false if it has none (or it is malformed). */
bool input_signature(const std::vector<uint8_t>& code, std::vector<SignatureInput>* out) {
    auto u32 = [&](size_t at, uint32_t* v) {
        if (at + 4 > code.size()) return false;
        std::memcpy(v, &code[at], 4);
        return true;
    };
    uint32_t chunks = 0;
    if (code.size() < 32 || std::memcmp(code.data(), "DXBC", 4) != 0 || !u32(28, &chunks)) return false;
    for (uint32_t c = 0; c < chunks; ++c) {
        uint32_t at = 0, size = 0;
        if (!u32(32 + 4 * c, &at) || !u32(at + 4, &size) || at + 8ull + size > code.size()) return false;
        const bool v1 = std::memcmp(&code[at], "ISG1", 4) == 0;
        if (!v1 && std::memcmp(&code[at], "ISGN", 4) != 0) continue;
        const size_t base = at + 8, stride = v1 ? 32 : 24;
        uint32_t count = 0;
        if (!u32(base, &count) || 8 + count * stride > size) return false;
        out->clear();
        for (uint32_t i = 0; i < count; ++i) {
            const size_t e = base + 8 + i * stride + (v1 ? 4 : 0);   // ISG1 begins each element with its stream
            uint32_t name = 0, index = 0, sv = 0, reg = 0;
            if (!u32(e, &name) || !u32(e + 4, &index) || !u32(e + 8, &sv) || !u32(e + 16, &reg) || name >= size) return false;
            const char* text = reinterpret_cast<const char*>(&code[base + name]);
            const size_t len = strnlen(text, size - name);
            if (len == size - name) return false;
            out->push_back({std::string(text, len), index, sv, reg});
        }
        return true;
    }
    return false;
}

/*
 * The host input layout of a translated pipeline. The translated vertex shader reads its fetched
 * attributes as ATTR<r>, r being the input register (attribute r is in v[4 + 4r] on the console).
 * Direct3D 12 links input elements to vertex-shader inputs by semantic name (case-insensitive) and
 * index, not by their order in the layout, so each register gets the title's element whose semantic
 * is the one the shader's input signature gives that register. A container without a signature
 * keeps the elements in layout order. Returns why the pipeline cannot be drawn, or "".
 */
std::string bind_inputs(BxConsolePipeline& p, unsigned fetch) {
    std::vector<SignatureInput> signature;
    if (!input_signature(p.vs_code, &signature)) {
        p.elements.assign(p.title_elements.begin(), p.title_elements.begin() + fetch);
        return {};
    }
    p.elements.clear();
    for (unsigned r = 0; r < fetch; ++r) {
        const SignatureInput* input = nullptr;
        for (const SignatureInput& s : signature) {
            if (s.reg == r && s.system_value == 0) input = &s;
        }
        if (!input) return "the vertex shader fetches input register " + std::to_string(r) + ", which its signature does not name";
        size_t k = 0;
        while (k < p.title_semantics.size() && !(p.title_semantics[k].second == input->index &&
                                                  _stricmp(p.title_semantics[k].first.c_str(), input->name.c_str()) == 0)) {
            ++k;
        }
        if (k == p.title_semantics.size()) {
            return "the input layout has no element for the vertex shader's " + input->name + std::to_string(input->index);
        }
        D3D12_INPUT_ELEMENT_DESC e = p.title_elements[k];
        e.SemanticIndex = r;
        p.elements.push_back(e);
    }
    return {};
}


std::shared_ptr<BxConsolePipeline> bx_console_pipeline_create(ID3D12Device* device, const std::vector<uint8_t>& stream,
                                                              const std::vector<size_t>& stage_offsets,
                                                              const std::vector<const char*>& stage_names, size_t root_offset) {
    if (!bx_console_shaders_enabled() || !device || root_offset == SIZE_MAX) return nullptr;
    auto p = std::make_shared<BxConsolePipeline>();
    const char* unsupported = nullptr;
    for (size_t i = 0; i < stage_offsets.size(); ++i) {
        D3D12_SHADER_BYTECODE code{};
        std::memcpy(&code, &stream[stage_offsets[i]], sizeof(code));
        if (!code.pShaderBytecode || !code.BytecodeLength) continue;
        const auto* bytes = static_cast<const uint8_t*>(code.pShaderBytecode);
        if (std::strcmp(stage_names[i], "VS") == 0) {
            p->vs_at = stage_offsets[i];
            p->vs_code.assign(bytes, bytes + code.BytecodeLength);
        } else if (std::strcmp(stage_names[i], "PS") == 0) {
            p->ps_at = stage_offsets[i];
            p->ps_code.assign(bytes, bytes + code.BytecodeLength);
        } else {
            unsupported = "a stage other than vertex and pixel";
        }
    }
    if (!unsupported && (p->vs_code.empty() || p->ps_code.empty())) unsupported = "no vertex/pixel pair";
    const size_t so_at = bx_stream_payload(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT);
    if (so_at != SIZE_MAX) {
        D3D12_STREAM_OUTPUT_DESC so{};
        std::memcpy(&so, &stream[so_at], sizeof(so));
        if (so.NumEntries || so.NumStrides) unsupported = "stream output";
    }
    const size_t vi_at = bx_stream_payload(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING);
    if (vi_at != SIZE_MAX) {
        D3D12_VIEW_INSTANCING_DESC vi{};
        std::memcpy(&vi, &stream[vi_at], sizeof(vi));
        if (vi.ViewInstanceCount) unsupported = "view instancing";
    }
    if (unsupported) {
        static std::atomic<uint64_t> skipped{0};
        uint64_t total = 0;
        if (sampled(skipped, &total)) {
            log(BX_LOG_WARN, "console_pipeline", "a refused pipeline is not translated: %s; total=%llu", unsupported,
                static_cast<unsigned long long>(total));
        }
        return nullptr;
    }
    if (FAILED(device->QueryInterface(__uuidof(ID3D12Device2), reinterpret_cast<void**>(&p->device)))) return nullptr;
    p->stream = stream;
    // A cached blob belongs to the title's console pipeline, never to the host's.
    const size_t cached_at = bx_stream_payload(p->stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO);
    if (cached_at != SIZE_MAX) std::memset(&p->stream[cached_at], 0, sizeof(D3D12_CACHED_PIPELINE_STATE));
    std::memcpy(&p->root, &p->stream[root_offset], sizeof(p->root));
    if (!p->root) return nullptr;
    p->root->AddRef();
    p->layout_at = bx_stream_payload(p->stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT);
    if (p->layout_at != SIZE_MAX) {
        D3D12_INPUT_LAYOUT_DESC layout{};
        std::memcpy(&layout, &p->stream[p->layout_at], sizeof(layout));
        for (UINT k = 0; layout.pInputElementDescs && k < layout.NumElements; ++k) {
            // The translated vertex shader names its inputs ATTR<k> in element order. The title's
            // semantic names are not kept: their strings need not outlive the creation call.
            D3D12_INPUT_ELEMENT_DESC e = layout.pInputElementDescs[k];
            p->title_semantics.emplace_back(e.SemanticName ? e.SemanticName : "", e.SemanticIndex);
            e.SemanticName = "ATTR";
            e.SemanticIndex = k;
            e.Format = bx_host_format(e.Format);
            p->title_elements.push_back(e);
        }
    }
    p->rt_at = bx_stream_payload(p->stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS);
    if (p->rt_at != SIZE_MAX) {
        D3D12_RT_FORMAT_ARRAY formats{};
        std::memcpy(&formats, &p->stream[p->rt_at], sizeof(formats));
        for (DXGI_FORMAT& f : formats.RTFormats) f = bx_host_format(f);
        std::memcpy(&p->stream[p->rt_at], &formats, sizeof(formats));
    }
    p->ds_at = bx_stream_payload(p->stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT);
    if (p->ds_at != SIZE_MAX) {
        DXGI_FORMAT depth{};
        std::memcpy(&depth, &p->stream[p->ds_at], sizeof(depth));
        depth = bx_host_format(depth);
        std::memcpy(&p->stream[p->ds_at], &depth, sizeof(depth));
    }
    std::snprintf(p->key, sizeof(p->key), "%016llx_%016llx", static_cast<unsigned long long>(fnv1a64(p->vs_code.data(), p->vs_code.size())),
                  static_cast<unsigned long long>(fnv1a64(p->ps_code.data(), p->ps_code.size())));
    return p;
}

namespace {

std::atomic<uint64_t> g_translated{0};
std::atomic<uint64_t> g_untranslated{0};

/* Translates and compiles the pair, and builds the host input layout. Called once, locked. */
void prepare(BxConsolePipeline* p) {
    p->state = BxConsolePipeline::State::Failed;
    const Tools& t = tools();
    uint64_t total = 0;
    if (!t.translate || !t.release) return;
    const ULONGLONG started = GetTickCount64();
    bx_shader_pair_translation_t out{};
    // With the root signature's layout when both sides have it; otherwise as a signature of tables.
    std::shared_ptr<RootLayout> root;
    {
        std::lock_guard<std::mutex> guard(g_root_lock);
        auto it = g_root_layouts.find(p->root);
        if (it != g_root_layouts.end()) root = it->second;
    }
    bx_shader_status_t status;
    if (root && t.translate_rooted) {
        const bx_shader_root_layout_t layout{root->parameters.data(), static_cast<uint32_t>(root->parameters.size()), root->flags};
        status = t.translate_rooted(p->vs_code.data(), p->vs_code.size(), p->ps_code.data(), p->ps_code.size(), &layout, &out);
    } else {
        status = t.translate(p->vs_code.data(), p->vs_code.size(), p->ps_code.data(), p->ps_code.size(), &out);
    }
    std::string why;
    if (status == BX_SHADER_OK) {
        const std::string layout(reinterpret_cast<const char*>(out.layout), out.layout_len);
        const uint64_t before = g_compiled.load();
        const bool compiled = compile(out.vs_hlsl, out.vs_hlsl_len, false, p->vs_dxil, why) &&
                              compile(out.ps_hlsl, out.ps_hlsl_len, true, p->ps_dxil, why);
        unsigned fetch = 0;
        bool fetched = false;
        for (size_t at = 0; compiled && at < layout.size();) {
            const size_t end = layout.find('\n', at);
            const std::string line = layout.substr(at, end == std::string::npos ? std::string::npos : end - at);
            at = end == std::string::npos ? layout.size() : end + 1;
            unsigned a = 0, b = 0, c = 0, d = 0;
            char kind[8] = {};
            if (std::sscanf(line.c_str(), "FETCH %u", &fetch) == 1) {
                fetched = true;
            } else if (std::sscanf(line.c_str(), "ATTR %u %u %u %u", &a, &b, &c, &d) == 4) {
                D3D12_INPUT_ELEMENT_DESC e{};
                e.SemanticName = "ATTR";
                e.SemanticIndex = a;
                e.Format = static_cast<DXGI_FORMAT>(b);
                e.InputSlot = c;
                e.AlignedByteOffset = d;
                e.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
                p->elements.push_back(e);
            } else if (std::sscanf(line.c_str(), "USE %7s %u %u", kind, &a, &b) >= 2 &&
                       (std::strcmp(kind, "CB") == 0 || std::strcmp(kind, "TEX") == 0)) {
                // Only CB and TEX lines name descriptor-table entries. `USE ROOT <parameter>` is a
                // root constants or root descriptor parameter, which the host root signature binds
                // as it is (abi/include/bx_shader_bridge.h); other kinds are ignored.
                const int numbers = std::sscanf(line.c_str(), "USE %7s %u %u", kind, &a, &b) - 1;
                const unsigned entry = numbers == 2 ? b : a;
                p->uses.push_back({std::strcmp(kind, "TEX") == 0, numbers == 2 ? a : 0, entry});
                if (entry >= kWidenedEntries) {
                    char text[96];
                    std::snprintf(text, sizeof(text), "it reads table entry %u, beyond the %u widened ones", entry, kWidenedEntries);
                    why = text;
                }
            }
        }
        if (compiled && why.empty() && fetched) {
            if (fetch > p->title_elements.size()) {
                char text[96];
                std::snprintf(text, sizeof(text), "the vertex shader fetches %u attributes, the pipeline has %zu", fetch,
                              p->title_elements.size());
                why = text;
            } else {
                why = bind_inputs(*p, fetch);
            }
        }
        if (compiled && why.empty()) {
            p->state = BxConsolePipeline::State::Ready;
            if (sampled(g_translated, &total)) {
                log(BX_LOG_INFO, "console_pipeline", "pipeline %s translated in %llu ms (%s); total=%llu, compiled=%llu, from cache=%llu",
                    p->key, static_cast<unsigned long long>(GetTickCount64() - started),
                    g_compiled.load() == before ? "shaders from the disk cache" : "compiled", static_cast<unsigned long long>(total),
                    static_cast<unsigned long long>(g_compiled.load()), static_cast<unsigned long long>(g_from_cache.load()));
            }
        }
    } else if (status == BX_SHADER_ERR_UNSUPPORTED) {
        why.assign(reinterpret_cast<const char*>(out.reason), out.reason_len);
    } else {
        why = "the stages are not console shader code";
    }
    t.release(&out);
    if (p->state != BxConsolePipeline::State::Ready && sampled(g_untranslated, &total)) {
        log(BX_LOG_WARN, "console_pipeline", "pipeline %s is not drawn: %.500s; total=%llu", p->key, why.c_str(),
            static_cast<unsigned long long>(total));
    }
}

} // namespace

ID3D12PipelineState* bx_console_pipeline_for_draw(BxConsolePipeline* p, ID3D12GraphicsCommandList* list) {
    if (!p) return nullptr;
    Targets bound;
    {
        std::lock_guard<std::mutex> guard(g_target_lock);
        auto it = g_list_targets.find(list);
        if (it != g_list_targets.end()) bound = it->second;
    }
    std::lock_guard<std::mutex> guard(p->lock);
    if (p->state == BxConsolePipeline::State::Untried) prepare(p);
    if (p->state != BxConsolePipeline::State::Ready) return nullptr;
    char formats[96] = "declared";
    if (bound.known) {
        int n = std::snprintf(formats, sizeof(formats), "%u", static_cast<unsigned>(bound.dsv));
        for (UINT i = 0; i < bound.count; ++i) {
            n += std::snprintf(formats + n, sizeof(formats) - static_cast<size_t>(n), ",%u", static_cast<unsigned>(bound.rtv[i]));
        }
    }
    auto found = p->variants.find(formats);
    if (found != p->variants.end()) return found->second;
    std::vector<uint8_t> stream = p->stream;
    const D3D12_SHADER_BYTECODE vs{p->vs_dxil.data(), p->vs_dxil.size()};
    const D3D12_SHADER_BYTECODE ps{p->ps_dxil.data(), p->ps_dxil.size()};
    std::memcpy(&stream[p->vs_at], &vs, sizeof(vs));
    std::memcpy(&stream[p->ps_at], &ps, sizeof(ps));
    if (p->layout_at != SIZE_MAX) {
        const D3D12_INPUT_LAYOUT_DESC layout{p->elements.data(), static_cast<UINT>(p->elements.size())};
        std::memcpy(&stream[p->layout_at], &layout, sizeof(layout));
    }
    if (bound.known && p->rt_at != SIZE_MAX) {
        D3D12_RT_FORMAT_ARRAY actual{};
        actual.NumRenderTargets = bound.count;
        for (UINT i = 0; i < bound.count; ++i) actual.RTFormats[i] = bound.rtv[i];
        std::memcpy(&stream[p->rt_at], &actual, sizeof(actual));
    }
    if (bound.known && p->ds_at != SIZE_MAX) std::memcpy(&stream[p->ds_at], &bound.dsv, sizeof(bound.dsv));
    const D3D12_PIPELINE_STATE_STREAM_DESC desc{stream.size(), stream.data()};
    ID3D12PipelineState* host = nullptr;
    const HRESULT hr = p->device->CreatePipelineState(&desc, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&host));
    if (FAILED(hr)) {
        host = nullptr;
        log(BX_LOG_WARN, "console_pipeline", "pipeline %s for formats %s: the host refused the translated pipeline hr=0x%08lx", p->key,
            formats, static_cast<unsigned long>(hr));
    } else {
        bx_xbox_rect_pipeline_created(host, p->elements.data(), static_cast<UINT>(p->elements.size()));
    }
    p->variants[formats] = host;   // a refusal is remembered too, so it is tried and logged once
    return host;
}

bool bx_console_pipeline_info(BxConsolePipeline* p, ID3D12Device** device, const BxConsoleUse** uses, size_t* count,
                              const char** key) {
    if (!p) return false;
    std::lock_guard<std::mutex> guard(p->lock);
    if (p->state != BxConsolePipeline::State::Ready) return false;
    *device = p->device;
    *uses = p->uses.data();   // not changed once the pipeline is ready
    *count = p->uses.size();
    *key = p->key;
    return true;
}

/* ---- Render-target bookkeeping --------------------------------------------------------------- */

void bx_console_rtv_created(SIZE_T host_cpu, DXGI_FORMAT format) {
    if (!bx_console_shaders_enabled()) return;
    std::lock_guard<std::mutex> guard(g_target_lock);
    g_rtv_formats[host_cpu] = format;
}

void bx_console_dsv_created(SIZE_T host_cpu, DXGI_FORMAT format) {
    if (!bx_console_shaders_enabled()) return;
    std::lock_guard<std::mutex> guard(g_target_lock);
    g_dsv_formats[host_cpu] = format;
}

void bx_console_list_targets(ID3D12GraphicsCommandList* list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* host_rtvs,
                             BOOL single_range, const D3D12_CPU_DESCRIPTOR_HANDLE* host_dsv) {
    if (!bx_console_shaders_enabled()) return;
    UINT increment = 0;
    if (single_range && count > 1 && host_rtvs) {
        ID3D12Device* device = nullptr;
        if (SUCCEEDED(list->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device))) && device) {
            increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            device->Release();
        }
    }
    std::lock_guard<std::mutex> guard(g_target_lock);
    Targets t;
    t.count = count > 8 ? 8 : count;
    t.known = true;
    for (UINT i = 0; i < t.count; ++i) {
        // A single range is `count` consecutive descriptors starting at the first handle.
        const SIZE_T handle = !host_rtvs ? 0 : single_range ? host_rtvs[0].ptr + static_cast<SIZE_T>(i) * increment : host_rtvs[i].ptr;
        auto it = g_rtv_formats.find(handle);
        if (it == g_rtv_formats.end() || it->second == DXGI_FORMAT_UNKNOWN) {
            t.known = false;   // a view this layer did not see: keep the pipeline's declared formats
            break;
        }
        t.rtv[i] = it->second;
    }
    if (host_dsv) {
        auto it = g_dsv_formats.find(host_dsv->ptr);
        if (it == g_dsv_formats.end()) {
            t.known = false;
        } else {
            t.dsv = it->second;
        }
    }
    g_list_targets[list] = t;
}

void bx_console_list_forget(ID3D12GraphicsCommandList* list) {
    std::lock_guard<std::mutex> guard(g_target_lock);
    g_list_targets.erase(list);
}
