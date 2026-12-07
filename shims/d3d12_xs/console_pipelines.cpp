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
 * 100 + i (b for constant buffers, t for textures) or space 200 + i (s for samplers).
 * The host root signature aliases those registers to the corresponding title table entries.
 * The static sampler at s0 of space 100 remains the fallback for unmodelled samplers.
 *
 * Root signature layouts (#715). A console shader's root arguments are packed values in
 * root-parameter order, so which register holds which parameter depends on the parameter list
 * (docs/research/console-shader-abi.md). Each root signature's list is kept with its host object
 * and handed to the translator (bx_shader_translate_pair_rooted). Root CBVs, SRVs, UAVs and
 * constants are then declared at the title's own registers, which the root signature already
 * has; only descriptor tables need the widening above.
 *
 * Typed buffer loads (#822). A translated shader reads a typed buffer's bytes raw and unpacks them by
 * a format code, which it reads from root constants at b0, space 300: one per typed binding, in the
 * order of its `USE FMT <root parameter> <entry>` layout lines. widen() appends those constants
 * (kFormatSlots values) to every root signature with room for them under the 64-value limit, and
 * the codes are written at each translated draw or dispatch (console_descriptors.cpp). A pipeline
 * reading typed buffers on a root signature without them is not drawn (logged).
 *
 * Descriptor indexing. A shader that loads a texture or buffer descriptor from a table at an entry it
 * computes reads it from an array slice (gfx10-translate ARRAY_META_SPACE): a run of host descriptors
 * that holds, for each entry of the table, the entry as a texture and as a raw buffer (each a null
 * view when the entry holds no view of that kind), and a metadata buffer with the entry count and
 * each entry's buffer format. The title never sees those descriptors: they are in a ring past the
 * title's in each shader-visible heap. widen() appends, for each of the first kTables tables, a root
 * table of four ranges (the metadata at space 700 + i, and Texture2D[], Texture2DArray[] and
 * ByteAddressBuffer[] at spaces 400, 500 and 600 + i) when the root signature has room. A pipeline
 * naming a table in `USE TEXARR` or `USE BUFARR` lines gets a slice of that table per draw or
 * dispatch, bound to that parameter and filled at submission (console_descriptors.cpp); a table
 * spanning more than kArrayEntries entries is read up to there (logged).
 *
 * Constant samplers (#750). A shader that builds its sampler words from constants samples through
 * the static sampler of the same state in a bank widen() adds to every root signature at space 800
 * (register = filter index * 7 + address index, kBankFilters x kBankAddresses, the order of
 * gfx10-translate's sampler.rs), named in a `USE ISMP <register>` layout line. A root signature is
 * created before the pipelines that use it are translated, so the bank cannot be chosen per shader;
 * it holds every filter with equal min/mag filters and every address mode shared by U, V and W,
 * with no LOD bias and an unclamped LOD range. Constant samplers outside it, and sampler words the
 * shader builds from values not known at translation, keep the fallback sampler (`SMP0 <reason>`
 * lines, logged as console_sampler_fallback). BX_INLINE_SAMPLERS=0 leaves the bank out: such
 * pipelines are then not drawn (logged). The bank costs Mullion 32 bytes per entry per draw.
 *
 * Mesh-shader pipelines (#814). A refused pipeline of a console mesh shader and a pixel shader is
 * kept the same way, its mesh shader in the vertex shader's place. It is translated by
 * bx_shader_translate_mesh_pair_rooted, the mesh shader compiled with ms_6_5, and the host
 * pipeline made from the title's stream with the two shaders and the bound target formats
 * substituted (no input layout). DispatchMesh and DispatchMeshX draw it (pipelines.cpp).
 *
 * Not handled here, and logged when met: pipelines with other stages (amplification shaders
 * among them), stream output or view instancing; table entries beyond the widened range.
 */
#include "console_pipelines.h"

#include "console_formats.h"
#include "proxy.h"
#include "xbox_facade.h"

#include "bx_log.h"
#include "bx_shader_bridge.h"

#include <dxcapi.h>

#include <atomic>
#include <bitset>
#include <climits>
#include <memory>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace {

/* Registers 0..255 of each widened space (#751; previously 8). Mullion
 * binds only the registers a translated shader declares, each at its offset in the table, and
 * refuses overlap only between ranges of one register type and space (its d3d12_root_signature.cpp
 * and airconv's dxbc_binding_rootsig.cpp), so a wider range costs nothing per entry. The ranges
 * are DESCRIPTORS_VOLATILE: entries the shader does not read need not be valid. */
constexpr UINT kWidenedEntries = 256;
constexpr UINT kSamplerSpace = 200;      // space of root parameter 0's sampler table
constexpr UINT kFirstSpace = 100;        // space of root parameter 0's table
constexpr UINT kFormatSpace = 300;       // the typed buffers' format codes (gfx10-translate FORMAT_SPACE)
constexpr UINT kFormatSlots = 8;         // format codes per pipeline (gfx10-translate FORMAT_SLOTS)
/* SM 6.6 directly indexed heaps (#715): the descriptor counts of the bound resource and sampler
 * heaps, root constants at b0 of this space (gfx10-translate HEAP_COUNT_SPACE), so a translated
 * heap read never indexes past its heap. */
constexpr UINT kHeapCountSpace = 301;
constexpr UINT kHeapCountValues = 2;
constexpr UINT kDirectlyIndexedHeaps = 0x400 | 0x800;   // CBV_SRV_UAV_ and SAMPLER_HEAP_DIRECTLY_INDEXED
constexpr UINT kRootValueLimit = 64;     // D3D12: 32-bit values a root signature may hold
/* Descriptor indexing: the register spaces of an array slice's ranges, + the root parameter
 * (gfx10-translate TEXTURE_ARRAY_SPACE_2D, _2D_ARRAY, BUFFER_ARRAY_SPACE, ARRAY_META_SPACE). A slice
 * holds at most kArrayEntries entries of a table. */
constexpr UINT kArraySpace2d = 400;
constexpr UINT kArraySpace2dArray = 500;
constexpr UINT kArraySpaceBuffer = 600;
constexpr UINT kArraySpaceMeta = 700;
constexpr UINT kArraySpace1d = 800;
constexpr UINT kArrayEntries = 4096;
constexpr UINT kArrayTables = 8;         // tables that may have a slice (console_descriptors.cpp kTables)
/* The constant-sampler bank (#750; gfx10-translate sampler.rs INLINE_SAMPLER_SPACE, BANK_FILTERS,
 * BANK_ADDRESSES, in the same order). */
constexpr UINT kInlineSamplerSpace = 800;
struct BankFilter {
    D3D12_FILTER filter;
    UINT anisotropy;
};
constexpr BankFilter kBankFilters[] = {
    {D3D12_FILTER_MIN_MAG_MIP_POINT, 1},        {D3D12_FILTER_MIN_MAG_POINT_MIP_LINEAR, 1},
    {D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT, 1}, {D3D12_FILTER_MIN_MAG_MIP_LINEAR, 1},
    {D3D12_FILTER_ANISOTROPIC, 2},              {D3D12_FILTER_ANISOTROPIC, 4},
    {D3D12_FILTER_ANISOTROPIC, 8},              {D3D12_FILTER_ANISOTROPIC, 16},
};
struct BankAddress {
    D3D12_TEXTURE_ADDRESS_MODE mode;
    D3D12_STATIC_BORDER_COLOR border;
};
constexpr BankAddress kBankAddresses[] = {
    {D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK},
    {D3D12_TEXTURE_ADDRESS_MODE_MIRROR, D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK},
    {D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK},
    {D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE, D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK},
    {D3D12_TEXTURE_ADDRESS_MODE_BORDER, D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK},
    {D3D12_TEXTURE_ADDRESS_MODE_BORDER, D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK},
    {D3D12_TEXTURE_ADDRESS_MODE_BORDER, D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE},
};
constexpr UINT kBankEntries = static_cast<UINT>(std::size(kBankFilters) * std::size(kBankAddresses));

bool env_is_one(const char* name) {
    char value[8] = {};
    const DWORD n = GetEnvironmentVariableA(name, value, sizeof(value));
    return n == 1 && value[0] == '1';
}

/* BX_TEXTURE_ARRAYS=0 turns descriptor indexing (#855, #822) off: no slice tables are added to
 * widened root signatures, heaps get no ring, and a pipeline whose shaders read textures or buffers at
 * computed table entries is not drawn (logged), as before #855. On unless set to 0; for attributing a
 * run (AGENTS.md Section 10). */
bool texture_arrays_enabled() {
    static const bool on = [] {
        char value[4] = {};
        const DWORD n = GetEnvironmentVariableA("BX_TEXTURE_ARRAYS", value, sizeof(value));
        return !(n == 1 && value[0] == '0');
    }();
    return on;
}

/* BX_INLINE_SAMPLERS=0 leaves the constant-sampler bank (#750) out of widened root signatures, and
 * pipelines that sample through it are not drawn (logged). On unless set to 0; for attributing a
 * run (AGENTS.md Section 10). */
bool inline_samplers_enabled() {
    static const bool on = [] {
        char value[4] = {};
        const DWORD n = GetEnvironmentVariableA("BX_INLINE_SAMPLERS", value, sizeof(value));
        return !(n == 1 && value[0] == '0');
    }();
    return on;
}

void log(bx_log_level_t level, const char* event, const char* fmt, ...) {
    char detail[700];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(detail, sizeof(detail), fmt, args);
    va_end(args);
    bx_log_emit(level, "d3d12_xs", event, detail);
}

void log_compute_timing(uint64_t id, const char* phase, ULONGLONG started = 0) {
    if (!id) return;
    log(BX_LOG_INFO, "console_compute_timing", "id=%llu phase=%s elapsed_ms=%llu",
        static_cast<unsigned long long>(id), phase,
        static_cast<unsigned long long>(started ? GetTickCount64() - started : 0));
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
using TranslateComputeRootedFn = bx_shader_status_t (*)(const uint8_t*, size_t, const bx_shader_root_layout_t*,
                                                        bx_shader_compute_translation_t*);
using FreeComputeTranslationFn = void (*)(bx_shader_compute_translation_t*);

struct Tools {
    TranslateFn translate = nullptr;
    TranslateRootedFn translate_rooted = nullptr;   // absent in an older bridge: every parameter is then taken for a table
    FreeTranslationFn release = nullptr;
    TranslateComputeRootedFn translate_compute_rooted = nullptr;
    FreeComputeTranslationFn release_compute = nullptr;
    TranslateRootedFn translate_mesh = nullptr;     // bx_shader_translate_mesh_pair_rooted (#814)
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
            t.translate_compute_rooted = reinterpret_cast<TranslateComputeRootedFn>(
                reinterpret_cast<void*>(GetProcAddress(bridge, "bx_shader_translate_compute_rooted")));
            t.release_compute = reinterpret_cast<FreeComputeTranslationFn>(
                reinterpret_cast<void*>(GetProcAddress(bridge, "bx_shader_free_compute_translation")));
            t.translate_mesh = reinterpret_cast<TranslateRootedFn>(
                reinterpret_cast<void*>(GetProcAddress(bridge, "bx_shader_translate_mesh_pair_rooted")));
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

enum class CompileStage { Vertex, Pixel, Compute, Mesh };

/* HLSL to DXIL (entry `main`), from the disk cache when this source was compiled before. */
bool compile(const uint8_t* source, size_t size, CompileStage stage, std::vector<uint8_t>& out, std::string& why,
             uint64_t compute_timing_id = 0, bool* cache_hit = nullptr) {
    const char* ext = stage == CompileStage::Compute ? "cs"
                      : stage == CompileStage::Pixel ? "ps"
                      : stage == CompileStage::Mesh  ? "ms"
                                                     : "vs";
    LPCWSTR profile = stage == CompileStage::Compute ? L"cs_6_0"
                      : stage == CompileStage::Pixel ? L"ps_6_0"
                      : stage == CompileStage::Mesh  ? L"ms_6_5"   // mesh shaders need shader model 6.5
                                                     : L"vs_6_0";
    // Directly indexed descriptor heaps (#715) need shader model 6.6.
    const std::string_view hlsl(reinterpret_cast<const char*>(source), size);
    if (hlsl.find("ResourceDescriptorHeap[") != std::string_view::npos ||
        hlsl.find("SamplerDescriptorHeap[") != std::string_view::npos) {
        profile = stage == CompileStage::Compute ? L"cs_6_6"
                  : stage == CompileStage::Pixel ? L"ps_6_6"
                  : stage == CompileStage::Mesh  ? L"ms_6_6"
                                                 : L"vs_6_6";
    }
    const auto source_hash = fnv1a64(source, size);
    char name[48];
    std::snprintf(name, sizeof(name), "\\%016llx.%s.dxil", static_cast<unsigned long long>(source_hash), ext);
    const std::string cached = cache_folder().empty() ? std::string() : cache_folder() + name;
    // Compute warmup workers and dispatch can request the same source concurrently. Serialize
    // the cache read/compile/write for that source so a cold shader only pays for DXC once.
    static std::array<std::mutex, 64> compute_cache_locks;
    std::unique_lock<std::mutex> cache_lock;
    if (stage == CompileStage::Compute && !cached.empty()) {
        cache_lock = std::unique_lock<std::mutex>(compute_cache_locks[source_hash % compute_cache_locks.size()]);
    }
    if (cache_hit) *cache_hit = false;
    if (!cached.empty() && read_file(cached, out)) {
        ++g_from_cache;
        if (cache_hit) *cache_hit = true;
        log_compute_timing(compute_timing_id, "dxil_cache_hit");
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
    LPCWSTR arguments[] = {L"-T", profile, L"-E", L"main"};
    IDxcResult* result = nullptr;
    const ULONGLONG dxc_started = compute_timing_id ? GetTickCount64() : 0;
    log_compute_timing(compute_timing_id, "dxc_begin");
    hr = compiler->Compile(&buffer, arguments, 4, nullptr, __uuidof(IDxcResult), reinterpret_cast<void**>(&result));
    log_compute_timing(compute_timing_id, "dxc_end", dxc_started);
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
using SamplerMask = std::bitset<kWidenedEntries>;

SamplerMask sampler_mask(const D3D12_ROOT_DESCRIPTOR_TABLE1& table) {
    SamplerMask mask;
    UINT64 next = 0;
    for (UINT i = 0; i < table.NumDescriptorRanges; ++i) {
        const auto& range = table.pDescriptorRanges[i];
        if (range.RangeType != D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) return {};
        const auto begin = range.OffsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND
                               ? next : range.OffsetInDescriptorsFromTableStart;
        next = begin + range.NumDescriptors;
        for (auto entry = begin; entry < next && entry < kWidenedEntries; ++entry) mask.set(static_cast<size_t>(entry));
    }
    return mask;
}

struct RootLayout {
    uint64_t signature_key = 0;
    std::vector<SamplerMask> sampler_masks;
    std::vector<UINT> table_entries;   // per parameter: entries its table spans (UINT_MAX unbounded, 0 not a table)
    std::vector<bx_shader_root_parameter_t> parameters;
    UINT flags = 0;
    UINT format_param = UINT_MAX;   // the host root parameter of the format codes, if appended
    std::array<UINT, kArrayTables> array_params{};   // per title parameter: the host parameter of its slice, or UINT_MAX
    bool inline_bank = false;       // the constant-sampler bank (#750) is in the host root signature
    UINT heap_param = UINT_MAX;     // the host root parameter of the heap counts, if appended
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
            layout->sampler_masks.push_back(p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE
                                                ? sampler_mask(p.DescriptorTable) : SamplerMask{});
            UINT span = 0;
            if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
                UINT next = 0;
                for (UINT r = 0; r < p.DescriptorTable.NumDescriptorRanges; ++r) {
                    const D3D12_DESCRIPTOR_RANGE1& range = p.DescriptorTable.pDescriptorRanges[r];
                    const UINT first = range.OffsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND
                                           ? next : range.OffsetInDescriptorsFromTableStart;
                    if (range.NumDescriptors == UINT_MAX) {
                        span = UINT_MAX;
                        break;
                    }
                    next = first + range.NumDescriptors;
                    if (next > span) span = next;
                }
            }
            layout->table_entries.push_back(span);
        }
    }
    d->Release();
    return layout;
}

/* The title's root signature with the translated shaders' ranges and sampler added, and the
   format-code constants when there is room for them (their parameter index in `*format_param`,
   UINT_MAX otherwise), then an array slice's table for each of the first kArrayTables tables while
   there is room (`array_params[i]`, UINT_MAX otherwise), and the constant-sampler bank when enabled
   (`*inline_bank`), or nullptr. A signature that indexes a heap directly also gets the heap counts
   when there is room (`*heap_param`), before the slices. */
ID3DBlob* widen(const void* blob, size_t size, UINT* format_param, std::array<UINT, kArrayTables>* array_params,
                UINT* heap_param, bool* inline_bank) {
    *format_param = UINT_MAX;
    array_params->fill(UINT_MAX);
    *heap_param = UINT_MAX;
    *inline_bank = false;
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
            if (!table.NumDescriptorRanges) continue;
            const bool sampler = table.pDescriptorRanges[0].RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
            ranges[i].assign(table.pDescriptorRanges, table.pDescriptorRanges + table.NumDescriptorRanges);
            if (sampler) {
                const SamplerMask mask = sampler_mask(table);
                // Alias only entries declared by the title, including holes between ranges.
                for (UINT entry = 0; entry < kWidenedEntries; ++entry) {
                    if (!mask.test(entry)) continue;
                    ranges[i].push_back({D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, entry,
                                         kSamplerSpace + static_cast<UINT>(i),
                                         D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, entry});
                }
            } else {
                for (D3D12_DESCRIPTOR_RANGE_TYPE type :
                     {D3D12_DESCRIPTOR_RANGE_TYPE_CBV, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, D3D12_DESCRIPTOR_RANGE_TYPE_UAV}) {
                    D3D12_DESCRIPTOR_RANGE1 r{};
                    r.RangeType = type;
                    r.NumDescriptors = kWidenedEntries;
                    r.BaseShaderRegister = 0;
                    r.RegisterSpace = kFirstSpace + static_cast<UINT>(i);
                    r.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
                    r.OffsetInDescriptorsFromTableStart = 0;
                    ranges[i].push_back(r);
                }
            }
            params[i].DescriptorTable.NumDescriptorRanges = static_cast<UINT>(ranges[i].size());
            params[i].DescriptorTable.pDescriptorRanges = ranges[i].data();
        }
        // Root values used: one per table, two per root descriptor, one per constant.
        UINT values = 0;
        for (const auto& p : params) {
            values += p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ? 1
                      : p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS ? p.Constants.Num32BitValues
                                                                                     : 2;
        }
        if (values + kFormatSlots <= kRootValueLimit) {
            D3D12_ROOT_PARAMETER1 codes{};
            codes.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            codes.Constants.ShaderRegister = 0;
            codes.Constants.RegisterSpace = kFormatSpace;
            codes.Constants.Num32BitValues = kFormatSlots;
            codes.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            *format_param = static_cast<UINT>(params.size());
            params.push_back(codes);
            values += kFormatSlots;
        }
        if ((src.Flags & kDirectlyIndexedHeaps) && values + kHeapCountValues <= kRootValueLimit) {
            D3D12_ROOT_PARAMETER1 counts{};
            counts.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            counts.Constants.ShaderRegister = 0;
            counts.Constants.RegisterSpace = kHeapCountSpace;
            counts.Constants.Num32BitValues = kHeapCountValues;
            counts.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            *heap_param = static_cast<UINT>(params.size());
            params.push_back(counts);
            values += kHeapCountValues;
        }
        // Each texture dimension and the raw buffer range start at their own slice slot.
        static const D3D12_DESCRIPTOR_RANGE1 kSliceRanges[] = {
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, kArraySpaceMeta, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, kBxSliceMeta},
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, kArraySpace2d, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, kBxSlice2d},
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, kArraySpace2dArray, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, kBxSlice2dArray},
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, kArraySpaceBuffer, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, kBxSliceBuffer},
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, kArraySpace1d, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, kBxSlice1d},
        };
        constexpr size_t slice_range_count = sizeof(kSliceRanges) / sizeof(kSliceRanges[0]);
        std::vector<std::array<D3D12_DESCRIPTOR_RANGE1, slice_range_count>> slice_ranges(kArrayTables);
        const size_t title_params = src.NumParameters;
        for (size_t i = 0; i < title_params && i < kArrayTables && texture_arrays_enabled(); ++i) {
            const D3D12_ROOT_PARAMETER1& p = src.pParameters[i];
            if (p.ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || !p.DescriptorTable.NumDescriptorRanges ||
                p.DescriptorTable.pDescriptorRanges[0].RangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) {
                continue;
            }
            if (values + 1 > kRootValueLimit) break;
            for (size_t r = 0; r < slice_range_count; ++r) {
                slice_ranges[i][r] = kSliceRanges[r];
                slice_ranges[i][r].RegisterSpace += static_cast<UINT>(i);
            }
            D3D12_ROOT_PARAMETER1 table{};
            table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            table.DescriptorTable.NumDescriptorRanges = static_cast<UINT>(slice_range_count);
            table.DescriptorTable.pDescriptorRanges = slice_ranges[i].data();
            table.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            (*array_params)[i] = static_cast<UINT>(params.size());
            params.push_back(table);
            values += 1;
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
        if (inline_samplers_enabled()) {
            UINT reg = 0;
            for (const BankFilter& f : kBankFilters) {
                for (const BankAddress& a : kBankAddresses) {
                    D3D12_STATIC_SAMPLER_DESC b{};
                    b.Filter = f.filter;
                    b.AddressU = b.AddressV = b.AddressW = a.mode;
                    b.MaxAnisotropy = f.anisotropy;
                    b.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
                    b.BorderColor = a.border;
                    b.MaxLOD = D3D12_FLOAT32_MAX;
                    b.ShaderRegister = reg++;   // filter index * std::size(kBankAddresses) + address index
                    b.RegisterSpace = kInlineSamplerSpace;
                    b.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                    samplers.push_back(b);
                }
            }
            *inline_bank = true;
        }
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC wide{};
        wide.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        wide.Desc_1_1 = src;
        wide.Desc_1_1.NumParameters = static_cast<UINT>(params.size());
        wide.Desc_1_1.pParameters = params.data();
        wide.Desc_1_1.NumStaticSamplers = static_cast<UINT>(samplers.size());
        wide.Desc_1_1.pStaticSamplers = samplers.data();
        ID3DBlob* errors = nullptr;
        if (FAILED(serialize(&wide, &out, &errors))) {
            out = nullptr;
            *format_param = UINT_MAX;
            array_params->fill(UINT_MAX);
            *heap_param = UINT_MAX;
            *inline_bank = false;
        }
        if (errors) errors->Release();
    }
    d->Release();
    return out;
}

} // namespace

bool bx_console_compile_hlsl(const char* source, bool pixel, std::vector<uint8_t>& out, std::string& why) {
    return compile(reinterpret_cast<const uint8_t*>(source), std::strlen(source),
                   pixel ? CompileStage::Pixel : CompileStage::Vertex, out, why);
}

bool bx_console_shaders_enabled() {
    static const bool enabled = [] {
        const bool on = env_is_one("BX_CONSOLE_SHADERS");
        if (on) log(BX_LOG_INFO, "console_shaders", "enabled: refused graphics and compute pipelines are translated on first use");
        return on;
    }();
    return enabled;
}

namespace {
/* Keeps the layout of the title's blob with the host root signature just created from it. */
void remember_layout(void* host_root, const void* blob, size_t size, UINT format_param,
                     const std::array<UINT, kArrayTables>& array_params, UINT heap_param, bool inline_bank) {
    std::shared_ptr<RootLayout> layout = read_layout(blob, size);
    if (layout) {
        layout->signature_key = fnv1a64(blob, size);
        layout->format_param = format_param;
        layout->array_params = array_params;
        layout->heap_param = heap_param;
        layout->inline_bank = inline_bank;
    }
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
        UINT format_param = UINT_MAX, heap_param = UINT_MAX;
        std::array<UINT, kArrayTables> array_params{};
        bool inline_bank = false;
        ID3DBlob* wide = widen(blob, size, &format_param, &array_params, &heap_param, &inline_bank);
        if (wide) {
            const HRESULT hr = device->CreateRootSignature(node_mask, wide->GetBufferPointer(), wide->GetBufferSize(), riid, ppv);
            wide->Release();
            if (SUCCEEDED(hr)) {
                remember_layout(*ppv, blob, size, format_param, array_params, heap_param, inline_bank);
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
        std::array<UINT, kArrayTables> none{};
        none.fill(UINT_MAX);
        if (SUCCEEDED(hr)) remember_layout(*ppv, blob, size, UINT_MAX, none, UINT_MAX, false);
        return hr;
    }
    return device->CreateRootSignature(node_mask, blob, size, riid, ppv);
}

/* ---- Pipelines --------------------------------------------------------------------------- */

struct BxConsolePipeline {
    bool is_compute = false;
    bool is_mesh = false;                  // a mesh-shader pipeline (#814): vs_at and vs_code are its MS
    ID3D12Device2* device = nullptr;       // referenced
    ID3D12RootSignature* root = nullptr;   // host object, referenced
    std::vector<uint8_t> stream;           // host stream, shader slots patched per variant
    size_t vs_at = SIZE_MAX, ps_at = SIZE_MAX, layout_at = SIZE_MAX, rt_at = SIZE_MAX, ds_at = SIZE_MAX;
    std::vector<uint8_t> vs_code, ps_code; // the title's graphics stages
    std::vector<uint8_t> cs_code;          // the title's compute stage
    std::vector<D3D12_INPUT_ELEMENT_DESC> title_elements;
    std::vector<std::pair<std::string, UINT>> title_semantics;   // each element's semantic name and index

    std::mutex lock;
    enum class State { Untried, Ready, Failed } state = State::Untried;
    uint64_t compute_timing_id = 0;
    std::atomic<bool> compute_first_dispatch{false};
    char key[40] = {};
    std::vector<uint8_t> vs_dxil, ps_dxil, cs_dxil;
    std::array<UINT, 3> numthreads = {};
    std::vector<D3D12_INPUT_ELEMENT_DESC> elements;   // the host input layout
    std::vector<BxConsoleUse> uses;                   // table entries the shaders read or write
    std::vector<BxConsoleUse> formats;                // typed buffers, in format-code slot order
    std::vector<BxConsoleArray> arrays;               // tables read at computed entries
    UINT format_param = UINT_MAX;                     // host root parameter of the format codes
    UINT heap_param = UINT_MAX;                       // host root parameter of the heap counts (USE HEAPS)
    std::unordered_map<std::string, ID3D12PipelineState*> variants;
    ID3D12PipelineState* host_compute = nullptr;

    ~BxConsolePipeline() {
        if (host_compute) host_compute->Release();
        for (auto& v : variants) {
            if (v.second) v.second->Release();
        }
        if (root) root->Release();
        if (device) device->Release();
    }
};

namespace {
void queue_compute_prewarm(const std::shared_ptr<BxConsolePipeline>& pipeline, const std::string& key);

const std::unordered_set<std::string>& compute_prewarm_keys() {
    static const auto keys = [] {
        std::unordered_set<std::string> result;
        char path[MAX_PATH] = {};
        const DWORD size = GetEnvironmentVariableA("BX_COMPUTE_PREWARM_FILE", path, sizeof(path));
        if (!size) return result;
        std::vector<uint8_t> data;
        if (size >= sizeof(path) || !read_file(path, data)) {
            log(BX_LOG_WARN, "console_compute_prewarm", "could not read BX_COMPUTE_PREWARM_FILE");
            return result;
        }
        const std::string_view text(reinterpret_cast<const char*>(data.data()), data.size());
        for (size_t start = 0; start < text.size();) {
            const size_t end = text.find('\n', start);
            const size_t stop = end == std::string_view::npos ? text.size() : end;
            auto key = text.substr(start, stop - start);
            if (key.ends_with('\r')) key.remove_suffix(1);
            if (!key.empty()) result.emplace(key);
            start = end == std::string_view::npos ? text.size() : end + 1;
        }
        return result;
    }();
    return keys;
}
} // namespace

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


std::shared_ptr<BxConsolePipeline> bx_console_compute_pipeline_create(ID3D12Device* device, ID3D12RootSignature* host_root,
                                                                      const D3D12_SHADER_BYTECODE& cs) {
    if (!bx_console_shaders_enabled() || !device || !host_root || !cs.pShaderBytecode || !cs.BytecodeLength) return nullptr;
    auto p = std::make_shared<BxConsolePipeline>();
    if (FAILED(device->QueryInterface(__uuidof(ID3D12Device2), reinterpret_cast<void**>(&p->device)))) return nullptr;
    p->is_compute = true;
    p->root = host_root;
    p->root->AddRef();
    const auto* bytes = static_cast<const uint8_t*>(cs.pShaderBytecode);
    p->cs_code.assign(bytes, bytes + cs.BytecodeLength);
    std::snprintf(p->key, sizeof(p->key), "cs_%016llx",
                  static_cast<unsigned long long>(fnv1a64(p->cs_code.data(), p->cs_code.size())));
    static const bool trace_timing = env_is_one("BX_TRACE_COMPUTE_TIMING");
    const auto& prewarm = compute_prewarm_keys();
    std::string prewarm_key;
    if (trace_timing || !prewarm.empty()) {
        std::lock_guard<std::mutex> guard(g_root_lock);
        const auto root = g_root_layouts.find(host_root);
        if (root != g_root_layouts.end()) {
            char key[64];
            std::snprintf(key, sizeof(key), "%s-rs_%016llx", p->key,
                          static_cast<unsigned long long>(root->second->signature_key));
            prewarm_key = key;
        }
    }
    if (trace_timing) {
        static std::atomic<uint64_t> next_id{0};
        p->compute_timing_id = ++next_id;
        log(BX_LOG_INFO, "console_compute_timing", "id=%llu phase=created elapsed_ms=0 key=%s",
            static_cast<unsigned long long>(p->compute_timing_id), prewarm_key.empty() ? "unavailable" : prewarm_key.c_str());
    }
    if (!prewarm.empty() && !prewarm_key.empty() &&
        (prewarm.contains(prewarm_key) || prewarm.contains(prewarm_key.substr(prewarm_key.find('-') + 1)))) {
        queue_compute_prewarm(p, prewarm_key);
    }
    return p;
}

bool bx_console_pipeline_is_compute(const BxConsolePipeline* pipeline) {
    return pipeline && pipeline->is_compute;
}

std::shared_ptr<BxConsolePipeline> bx_console_pipeline_create(ID3D12Device* device, const std::vector<uint8_t>& stream,
                                                              const std::vector<size_t>& stage_offsets,
                                                              const std::vector<const char*>& stage_names, size_t root_offset) {
    if (!bx_console_shaders_enabled() || !device || root_offset == SIZE_MAX) return nullptr;
    auto p = std::make_shared<BxConsolePipeline>();
    const char* unsupported = nullptr;
    D3D12_SHADER_BYTECODE cs_bytecode{};
    bool has_cs = false;
    for (size_t i = 0; i < stage_offsets.size(); ++i) {
        D3D12_SHADER_BYTECODE code{};
        std::memcpy(&code, &stream[stage_offsets[i]], sizeof(code));
        if (!code.pShaderBytecode || !code.BytecodeLength) {
            // An empty PS subobject ({pointer, 0} or {NULL, 0}): no pixel shader. Its place is kept so
            // the host stream gets an empty bytecode there, not the title's pointer (which the host
            // may read, and which may not outlive this call).
            if (std::strcmp(stage_names[i], "PS") == 0) p->ps_at = stage_offsets[i];
            continue;
        }
        const auto* bytes = static_cast<const uint8_t*>(code.pShaderBytecode);
        if (std::strcmp(stage_names[i], "VS") == 0) {
            if (p->is_mesh) unsupported = "a mesh shader beside a vertex shader";
            p->vs_at = stage_offsets[i];
            p->vs_code.assign(bytes, bytes + code.BytecodeLength);
        } else if (std::strcmp(stage_names[i], "PS") == 0) {
            p->ps_at = stage_offsets[i];
            p->ps_code.assign(bytes, bytes + code.BytecodeLength);
        } else if (std::strcmp(stage_names[i], "CS") == 0) {
            has_cs = true;
            cs_bytecode = code;
        } else if (std::strcmp(stage_names[i], "MS") == 0) {
            // A mesh shader takes the vertex shader's place (#814); a pipeline with both is refused below.
            if (p->is_mesh || !p->vs_code.empty()) unsupported = "a mesh shader beside a vertex shader";
            p->is_mesh = true;
            p->vs_at = stage_offsets[i];
            p->vs_code.assign(bytes, bytes + code.BytecodeLength);
        } else {
            unsupported = "a stage other than vertex, pixel, mesh or compute";
        }
    }
    if (!unsupported && has_cs && p->vs_code.empty() && p->ps_code.empty()) {
        ID3D12RootSignature* host_root = nullptr;
        std::memcpy(&host_root, &stream[root_offset], sizeof(host_root));
        return bx_console_compute_pipeline_create(device, host_root, cs_bytecode);
    }
    // A mesh pipeline without a pixel shader is a depth-only pass: the mesh shader alone is
    // translated and the host pipeline has no pixel shader (bx_shader_translate_mesh_pair_rooted).
    if (!unsupported && (has_cs || p->vs_code.empty() || (p->ps_code.empty() && !p->is_mesh))) {
        unsupported = "no vertex/pixel pair";
    }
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
    if (p->is_mesh) {
        // `stream` is in the host SDK's subobject numbering (copy_stream). The device handed in can be
        // the PC proxy, whose CreatePipelineState reads a stream in the GDK's numbering; the two agree
        // up to view instancing, not for MS (host 25, GDK 24: the proxy drops it as an Xbox-only
        // record). The host object behind the proxy is given the host stream instead.
        ID3D12Device2* host = nullptr;
        auto* unwrapped = static_cast<IUnknown*>(bx_unwrap_raw(device));
        if (unwrapped && SUCCEEDED(unwrapped->QueryInterface(__uuidof(ID3D12Device2), reinterpret_cast<void**>(&host))) && host) {
            p->device->Release();
            p->device = host;
        }
    }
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
        for (DXGI_FORMAT& f : formats.RTFormats) f = bx_host_rt_format(f);
        std::memcpy(&p->stream[p->rt_at], &formats, sizeof(formats));
    }
    p->ds_at = bx_stream_payload(p->stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT);
    if (p->ds_at != SIZE_MAX) {
        DXGI_FORMAT depth{};
        std::memcpy(&depth, &p->stream[p->ds_at], sizeof(depth));
        depth = bx_host_format(depth);
        std::memcpy(&p->stream[p->ds_at], &depth, sizeof(depth));
    }
    std::snprintf(p->key, sizeof(p->key), "%s%016llx_%016llx", p->is_mesh ? "ms_" : "",
                  static_cast<unsigned long long>(fnv1a64(p->vs_code.data(), p->vs_code.size())),
                  static_cast<unsigned long long>(fnv1a64(p->ps_code.data(), p->ps_code.size())));
    return p;
}

namespace {

std::atomic<uint64_t> g_translated{0};
std::atomic<uint64_t> g_untranslated{0};

/* Parses `USE <kind> [param] <entry>` lines into `uses`, checking widened bounds. */
void parse_use_line(const std::string& line, const RootLayout* root, std::vector<BxConsoleUse>& uses, std::string& why) {
    unsigned a = 0, b = 0;
    char kind[16] = {};
    const int got = std::sscanf(line.c_str(), "USE %15s %u %u", kind, &a, &b);
    if (got < 2) return;
    BxConsoleUseKind use_kind{};
    if (std::strcmp(kind, "CB") == 0) {
        use_kind = BxConsoleUseKind::Cb;
    } else if (std::strcmp(kind, "TEX") == 0) {
        use_kind = BxConsoleUseKind::Tex;
    } else if (std::strcmp(kind, "UAVBUF") == 0) {
        use_kind = BxConsoleUseKind::UavBuf;
    } else if (std::strcmp(kind, "UAVTEX") == 0) {
        use_kind = BxConsoleUseKind::UavTex;
    } else if (std::strcmp(kind, "SMP") == 0 && got == 3) {
        use_kind = BxConsoleUseKind::Sampler;
    } else {
        return;   // USE ROOT or unknown line
    }
    const int numbers = got - 1;
    const unsigned entry = numbers == 2 ? b : a;
    uses.push_back({use_kind, numbers == 2 ? a : 0, entry});
    if (entry >= kWidenedEntries) {
        char text[96];
        std::snprintf(text, sizeof(text), "it reads table entry %u, beyond the %u widened ones", entry, kWidenedEntries);
        why = text;
    } else if (use_kind == BxConsoleUseKind::Sampler &&
               (!root || a >= root->sampler_masks.size() || !root->sampler_masks[a].test(entry))) {
        char text[112];
        std::snprintf(text, sizeof(text), "it reads sampler entry %u, outside sampler table %u", entry, a);
        why = text;
    }
}

/* A `USE TEXARR <root parameter> <dim>` or `USE BUFARR <root parameter>` line: the table is read at
   computed entries, as textures or as buffers. True when `line` was one. */
bool parse_array_line(const std::string& line, BxConsolePipeline* p, const RootLayout* root, std::string& why) {
    unsigned param = 0, dim = 0;
    bool buffers = false;
    if (std::sscanf(line.c_str(), "USE TEXARR %u %u", &param, &dim) == 2) {
        buffers = false;
    } else if (std::sscanf(line.c_str(), "USE BUFARR %u", &param) == 1) {
        buffers = true;
    } else {
        return false;
    }
    if (!buffers && dim != 0 && dim != 1 && dim != 5) {
        if (why.empty()) why = "it uses an unsupported dimension at a computed table entry";
        return true;
    }
    if (!texture_arrays_enabled()) {
        if (why.empty()) why = "it reads textures or buffers at computed table entries, which BX_TEXTURE_ARRAYS=0 turns off";
        return true;
    }
    const UINT host_param = root && param < kArrayTables ? root->array_params[param] : UINT_MAX;
    if (host_param == UINT_MAX) {
        if (why.empty()) {
            char text[160];
            std::snprintf(text, sizeof(text),
                          "it reads root parameter %u's table at computed entries, and its root signature has no array "
                          "table for it (no room, or not one of the first %u parameters)",
                          param, kArrayTables);
            why = text;
        }
        return true;
    }
    UINT span = param < root->table_entries.size() ? root->table_entries[param] : UINT_MAX;
    if (span > kArrayEntries) {
        static std::atomic<uint64_t> capped{0};
        uint64_t total = 0;
        if (sampled(capped, &total)) {
            log(BX_LOG_WARN, "console_texture_array",
                "pipeline reads root parameter %u's table at computed entries, and it spans %s entries; its array "
                "slices hold the first %u, and later entries read 0; total=%llu",
                param, span == UINT_MAX ? "unbounded" : std::to_string(span).c_str(), kArrayEntries,
                static_cast<unsigned long long>(total));
        }
        span = kArrayEntries;
    }
    const uint32_t texture_dims = buffers ? 0 : 1u << dim;
    for (BxConsoleArray& a : p->arrays) {
        if (a.param != param) continue;
        a.buffers |= buffers;
        a.texture_dims |= texture_dims;
        return true;
    }
    p->arrays.push_back({param, span, host_param, texture_dims, buffers});
    return true;
}

/* A `USE ISMP <register>` line (a constant sampler of the bank) or a `SMP0 <reason>` line (a sample
   that keeps the fallback sampler), #750. True when `line` was one. */
bool parse_sampler_line(const std::string& line, const RootLayout* root, std::string& why) {
    unsigned reg = 0;
    if (std::sscanf(line.c_str(), "USE ISMP %u", &reg) == 1) {
        if (reg >= kBankEntries) {
            if (why.empty()) why = "it samples through a constant sampler beyond the bank";
        } else if (!root || !root->inline_bank) {
            if (why.empty()) {
                why = inline_samplers_enabled()
                          ? "it samples through constant samplers, and its root signature has no constant-sampler bank"
                          : "it samples through constant samplers, whose bank BX_INLINE_SAMPLERS=0 turns off";
            }
        }
        return true;
    }
    if (line.compare(0, 5, "SMP0 ") == 0) {
        static std::atomic<uint64_t> fallbacks{0};
        uint64_t total = 0;
        if (sampled(fallbacks, &total)) {
            log(BX_LOG_WARN, "console_sampler_fallback", "a translated shader samples through the fixed linear-wrap sampler: %.300s; total=%llu",
                line.c_str() + 5, static_cast<unsigned long long>(total));
        }
        return true;
    }
    return false;
}

/* A `USE FMT <root parameter> <entry>` line (#822): the next format-code slot. True when `line` was one. */
bool parse_format_line(const std::string& line, BxConsolePipeline* p, const RootLayout* root, std::string& why) {
    unsigned param = 0, entry = 0;
    if (std::sscanf(line.c_str(), "USE FMT %u %u", &param, &entry) != 2) return false;
    p->formats.push_back({BxConsoleUseKind::Cb, param, entry});
    p->format_param = root ? root->format_param : UINT_MAX;
    if (p->format_param == UINT_MAX) {
        why = "it reads typed buffers, whose format codes need root constants its root signature has no room for";
    } else if (p->formats.size() > kFormatSlots) {
        why = "it reads more typed buffers than there are format codes";
    }
    return true;
}

/* A `USE HEAPS` line (#715): the pipeline indexes the bound heaps directly and reads their counts.
   True when `line` was one. */
bool parse_heaps_line(const std::string& line, BxConsolePipeline* p, const RootLayout* root, std::string& why) {
    if (line != "USE HEAPS") return false;
    p->heap_param = root ? root->heap_param : UINT_MAX;
    if (p->heap_param == UINT_MAX && why.empty()) {
        why = "it indexes the descriptor heaps directly, whose counts need root constants its root signature has no room for";
    }
    return true;
}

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
    const bx_shader_root_layout_t layout =
        root ? bx_shader_root_layout_t{root->parameters.data(), static_cast<uint32_t>(root->parameters.size()), root->flags}
             : bx_shader_root_layout_t{};
    if (p->is_mesh) {
        if (!t.translate_mesh) {
            if (sampled(g_untranslated, &total)) {
                log(BX_LOG_WARN, "console_pipeline",
                    "mesh pipeline %s is not drawn: bx_shader_bridge.dll has no bx_shader_translate_mesh_pair_rooted; total=%llu",
                    p->key, static_cast<unsigned long long>(total));
            }
            return;
        }
        status = t.translate_mesh(p->vs_code.data(), p->vs_code.size(), p->ps_code.data(), p->ps_code.size(),
                                  root ? &layout : nullptr, &out);
    } else if (root && t.translate_rooted) {
        status = t.translate_rooted(p->vs_code.data(), p->vs_code.size(), p->ps_code.data(), p->ps_code.size(), &layout, &out);
    } else {
        status = t.translate(p->vs_code.data(), p->vs_code.size(), p->ps_code.data(), p->ps_code.size(), &out);
    }
    std::string why;
    if (status == BX_SHADER_OK) {
        const std::string layout(reinterpret_cast<const char*>(out.layout), out.layout_len);
        const uint64_t before = g_compiled.load();
        const bool depth_only = p->is_mesh && p->ps_code.empty();   // no pixel shader to compile
        const bool compiled = compile(out.vs_hlsl, out.vs_hlsl_len, p->is_mesh ? CompileStage::Mesh : CompileStage::Vertex, p->vs_dxil, why) &&
                              (depth_only || compile(out.ps_hlsl, out.ps_hlsl_len, CompileStage::Pixel, p->ps_dxil, why));
        unsigned fetch = 0;
        bool fetched = false;
        for (size_t at = 0; compiled && at < layout.size();) {
            const size_t end = layout.find('\n', at);
            const std::string line = layout.substr(at, end == std::string::npos ? std::string::npos : end - at);
            at = end == std::string::npos ? layout.size() : end + 1;
            unsigned a = 0, b = 0, c = 0, d = 0;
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
            } else if (!parse_format_line(line, p, root.get(), why) && !parse_array_line(line, p, root.get(), why) &&
                       !parse_sampler_line(line, root.get(), why) && !parse_heaps_line(line, p, root.get(), why)) {
                parse_use_line(line, root.get(), p->uses, why);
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

/* Translates, compiles (`cs_6_0`), and creates the host compute pipeline. Called once, locked. */
void prepare_compute(BxConsolePipeline* p) {
    p->state = BxConsolePipeline::State::Failed;
    const Tools& t = tools();
    uint64_t total = 0;
    if (!t.translate_compute_rooted || !t.release_compute) {
        if (sampled(g_untranslated, &total)) {
            log(BX_LOG_WARN, "console_pipeline",
                "pipeline %s is not dispatched: bx_shader_bridge.dll has no bx_shader_translate_compute_rooted; total=%llu",
                p->key, static_cast<unsigned long long>(total));
        }
        return;
    }
    const ULONGLONG started = GetTickCount64();
    std::shared_ptr<RootLayout> root;
    {
        std::lock_guard<std::mutex> guard(g_root_lock);
        auto it = g_root_layouts.find(p->root);
        if (it != g_root_layouts.end()) root = it->second;
    }
    bx_shader_compute_translation_t out{};
    bx_shader_status_t status;
    const ULONGLONG translation_started = p->compute_timing_id ? GetTickCount64() : 0;
    log_compute_timing(p->compute_timing_id, "translate_begin");
    if (root) {
        const bx_shader_root_layout_t layout{root->parameters.data(), static_cast<uint32_t>(root->parameters.size()), root->flags};
        status = t.translate_compute_rooted(p->cs_code.data(), p->cs_code.size(), &layout, &out);
    } else {
        status = t.translate_compute_rooted(p->cs_code.data(), p->cs_code.size(), nullptr, &out);
    }
    log_compute_timing(p->compute_timing_id, "translate_end", translation_started);
    std::string why;
    if (status == BX_SHADER_OK) {
        p->numthreads = {out.numthreads[0], out.numthreads[1], out.numthreads[2]};
        const std::string layout(reinterpret_cast<const char*>(out.layout), out.layout_len);
        bool cache_hit = false;
        const bool compiled = compile(out.cs_hlsl, out.cs_hlsl_len, CompileStage::Compute, p->cs_dxil, why,
                                      p->compute_timing_id, &cache_hit);
        for (size_t at = 0; compiled && at < layout.size();) {
            const size_t end = layout.find('\n', at);
            const std::string line = layout.substr(at, end == std::string::npos ? std::string::npos : end - at);
            at = end == std::string::npos ? layout.size() : end + 1;
            if (!parse_format_line(line, p, root.get(), why) && !parse_array_line(line, p, root.get(), why) &&
                !parse_sampler_line(line, root.get(), why) && !parse_heaps_line(line, p, root.get(), why)) {
                parse_use_line(line, root.get(), p->uses, why);
            }
        }
        if (compiled && why.empty()) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
            desc.pRootSignature = p->root;
            desc.CS = {p->cs_dxil.data(), p->cs_dxil.size()};
            ID3D12PipelineState* host = nullptr;
            const ULONGLONG host_started = p->compute_timing_id ? GetTickCount64() : 0;
            log_compute_timing(p->compute_timing_id, "host_pso_begin");
            const HRESULT hr = p->device->CreateComputePipelineState(&desc, __uuidof(ID3D12PipelineState),
                                                                     reinterpret_cast<void**>(&host));
            log_compute_timing(p->compute_timing_id, "host_pso_end", host_started);
            if (SUCCEEDED(hr) && host) {
                p->host_compute = host;
                p->state = BxConsolePipeline::State::Ready;
                if (sampled(g_translated, &total)) {
                    log(BX_LOG_INFO, "console_pipeline",
                        "compute pipeline %s [%u,%u,%u] translated in %llu ms (%s); total=%llu, compiled=%llu, from cache=%llu",
                        p->key, p->numthreads[0], p->numthreads[1], p->numthreads[2],
                        static_cast<unsigned long long>(GetTickCount64() - started),
                        cache_hit ? "shaders from the disk cache" : "compiled",
                        static_cast<unsigned long long>(total), static_cast<unsigned long long>(g_compiled.load()),
                        static_cast<unsigned long long>(g_from_cache.load()));
                }
            } else {
                char text[96];
                std::snprintf(text, sizeof(text), "the host refused the translated compute pipeline hr=0x%08lx",
                              static_cast<unsigned long>(hr));
                why = text;
            }
        }
    } else if (status == BX_SHADER_ERR_UNSUPPORTED) {
        why.assign(reinterpret_cast<const char*>(out.reason), out.reason_len);
    } else {
        why = "the compute shader is not console shader code";
    }
    t.release_compute(&out);
    if (p->state != BxConsolePipeline::State::Ready && sampled(g_untranslated, &total)) {
        log(BX_LOG_WARN, "console_pipeline", "compute pipeline %s is not dispatched: %.500s; total=%llu", p->key,
            why.c_str(), static_cast<unsigned long long>(total));
    }
}

/* Preparation owns the same lock as first dispatch. If dispatch gets here first, it prepares the
   pipeline itself. A pending warmup never changes which GPU commands the title records. */
void prepare_compute_once(BxConsolePipeline* pipeline) {
    prepare_compute(pipeline);
    log_compute_timing(pipeline->compute_timing_id,
                       pipeline->state == BxConsolePipeline::State::Ready ? "ready" : "failed");
}

std::atomic<unsigned> g_pending_compute_prewarm{0};

void CALLBACK prewarm_compute(PTP_CALLBACK_INSTANCE, void* arg) {
    std::unique_ptr<std::weak_ptr<BxConsolePipeline>> request(static_cast<std::weak_ptr<BxConsolePipeline>*>(arg));
    if (auto pipeline = request->lock()) {
        std::lock_guard<std::mutex> guard(pipeline->lock);
        if (pipeline->state == BxConsolePipeline::State::Untried) {
            log_compute_timing(pipeline->compute_timing_id, "prewarm_begin");
            prepare_compute_once(pipeline.get());
        }
    }
    --g_pending_compute_prewarm;
}

void queue_compute_prewarm(const std::shared_ptr<BxConsolePipeline>& pipeline, const std::string& key) {
    static const PTP_POOL pool = [] {
        PTP_POOL result = CreateThreadpool(nullptr);
        if (result) SetThreadpoolThreadMaximum(result, 2);
        return result;
    }();
    constexpr unsigned kMaxPending = 512;
    if (!pool || g_pending_compute_prewarm.fetch_add(1) >= kMaxPending) {
        if (pool) --g_pending_compute_prewarm;
        log(BX_LOG_WARN, "console_compute_prewarm", "could not queue %s; prepare at first dispatch", key.c_str());
        return;
    }
    auto* request = new (std::nothrow) std::weak_ptr<BxConsolePipeline>(pipeline);
    TP_CALLBACK_ENVIRON environment;
    InitializeThreadpoolEnvironment(&environment);
    SetThreadpoolCallbackPool(&environment, pool);
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&g_pending_compute_prewarm), &module);
    if (module) SetThreadpoolCallbackLibrary(&environment, module);
    const bool queued = request && module && TrySubmitThreadpoolCallback(prewarm_compute, request, &environment);
    DestroyThreadpoolEnvironment(&environment);
    if (!queued) {
        delete request;
        --g_pending_compute_prewarm;
        log(BX_LOG_WARN, "console_compute_prewarm", "could not submit %s; prepare at first dispatch", key.c_str());
    }
}

} // namespace

ID3D12PipelineState* bx_console_pipeline_for_dispatch(BxConsolePipeline* p, std::array<UINT, 3>* out_numthreads) {
    if (!p || !p->is_compute) return nullptr;
    if (p->compute_timing_id && !p->compute_first_dispatch.exchange(true)) {
        log_compute_timing(p->compute_timing_id, "first_dispatch");
    }
    std::lock_guard<std::mutex> guard(p->lock);
    if (p->state == BxConsolePipeline::State::Untried) prepare_compute_once(p);
    if (p->state != BxConsolePipeline::State::Ready || !p->host_compute) return nullptr;
    if (out_numthreads) *out_numthreads = p->numthreads;
    return p->host_compute;
}

void bx_host_rasterizer(ID3D12Device* device, D3D12_RASTERIZER_DESC& rasterizer, const char* where) {
    if (!device) return;
    if (rasterizer.ConservativeRaster != D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF) {
        D3D12_FEATURE_DATA_D3D12_OPTIONS opts{};
        const HRESULT hr = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof(opts));
        if (FAILED(hr) || opts.ConservativeRasterizationTier == D3D12_CONSERVATIVE_RASTERIZATION_TIER_NOT_SUPPORTED ||
            rasterizer.ConservativeRaster != D3D12_CONSERVATIVE_RASTERIZATION_MODE_ON ||
            rasterizer.FillMode != D3D12_FILL_MODE_SOLID) {
            static std::atomic<uint64_t> cleared_cons{0};
            uint64_t total = 0;
            if (sampled(cleared_cons, &total)) {
                log(BX_LOG_WARN, "console_rasterizer",
                    "%s: host does not support conservative rasterization (mode=%u, fill=%u, tier=%u); clearing to OFF; total=%llu",
                    where ? where : "pipeline", static_cast<unsigned>(rasterizer.ConservativeRaster),
                    static_cast<unsigned>(rasterizer.FillMode), static_cast<unsigned>(opts.ConservativeRasterizationTier),
                    static_cast<unsigned long long>(total));
            }
            rasterizer.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
        }
    }
    if (rasterizer.ForcedSampleCount > 1) {
        const bool valid_d3d = rasterizer.ForcedSampleCount == 4 || rasterizer.ForcedSampleCount == 8 ||
                               rasterizer.ForcedSampleCount == 16;
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS msaa{
            DXGI_FORMAT_R8G8B8A8_UNORM, rasterizer.ForcedSampleCount, D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE, 0};
        const bool supported =
            valid_d3d &&
            SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &msaa, sizeof(msaa))) &&
            msaa.NumQualityLevels > 0;
        if (!supported) {
            static std::atomic<uint64_t> cleared_forced{0};
            uint64_t total = 0;
            if (sampled(cleared_forced, &total)) {
                log(BX_LOG_WARN, "console_rasterizer",
                    "%s: host does not support ForcedSampleCount=%u; clearing to 0; total=%llu",
                    where ? where : "pipeline", static_cast<unsigned>(rasterizer.ForcedSampleCount),
                    static_cast<unsigned long long>(total));
            }
            rasterizer.ForcedSampleCount = 0;
        }
    }
}

ID3D12PipelineState* bx_console_pipeline_for_draw(BxConsolePipeline* p, ID3D12GraphicsCommandList* list) {
    if (!p || p->is_compute) return nullptr;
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
    const D3D12_SHADER_BYTECODE ps = p->ps_dxil.empty() ? D3D12_SHADER_BYTECODE{} : D3D12_SHADER_BYTECODE{p->ps_dxil.data(), p->ps_dxil.size()};
    std::memcpy(&stream[p->vs_at], &vs, sizeof(vs));
    if (p->ps_at != SIZE_MAX) std::memcpy(&stream[p->ps_at], &ps, sizeof(ps));   // none in a depth-only mesh pass
    if (p->layout_at != SIZE_MAX && !p->is_mesh) {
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
    const size_t rast_at = bx_stream_payload(stream, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER);
    D3D12_RASTERIZER_DESC rast{};
    if (rast_at != SIZE_MAX) {
        std::memcpy(&rast, &stream[rast_at], sizeof(rast));
        bx_host_rasterizer(p->device, rast, "console_pipeline");
        std::memcpy(&stream[rast_at], &rast, sizeof(rast));
    }
    const D3D12_PIPELINE_STATE_STREAM_DESC desc{stream.size(), stream.data()};
    ID3D12PipelineState* host = nullptr;
    HRESULT hr = p->device->CreatePipelineState(&desc, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&host));
    if (hr == E_INVALIDARG && rast_at != SIZE_MAX && rast.ForcedSampleCount > 1) {
        const UINT orig_forced = rast.ForcedSampleCount;
        rast.ForcedSampleCount = 0;
        std::memcpy(&stream[rast_at], &rast, sizeof(rast));
        host = nullptr;
        hr = p->device->CreatePipelineState(&desc, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&host));
        if (SUCCEEDED(hr)) {
            static std::atomic<uint64_t> retried_forced{0};
            uint64_t total = 0;
            if (sampled(retried_forced, &total)) {
                log(BX_LOG_WARN, "console_rasterizer",
                    "pipeline %s for formats %s: retried without ForcedSampleCount=%u; total=%llu", p->key, formats,
                    static_cast<unsigned>(orig_forced), static_cast<unsigned long long>(total));
            }
        }
    }
    if (FAILED(hr)) {
        host = nullptr;
        log(BX_LOG_WARN, "console_pipeline",
            "pipeline %s for formats %s: the host refused the translated pipeline hr=0x%08lx "
            "(mesh=%d ps=%d fill=%u cull=%u forced=%u cons=%u)",
            p->key, formats, static_cast<unsigned long>(hr), p->is_mesh ? 1 : 0, p->ps_dxil.empty() ? 0 : 1,
            static_cast<unsigned>(rast.FillMode), static_cast<unsigned>(rast.CullMode),
            static_cast<unsigned>(rast.ForcedSampleCount), static_cast<unsigned>(rast.ConservativeRaster));
    } else if (!p->is_mesh) {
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

bool bx_console_pipeline_formats(BxConsolePipeline* p, const BxConsoleUse** formats, size_t* count, UINT* param) {
    if (!p) return false;
    std::lock_guard<std::mutex> guard(p->lock);
    if (p->state != BxConsolePipeline::State::Ready) return false;
    *formats = p->formats.data();   // not changed once the pipeline is ready
    *count = p->formats.size();
    *param = p->format_param;
    return true;
}

UINT bx_console_pipeline_heap_param(BxConsolePipeline* p) {
    if (!p) return UINT_MAX;
    std::lock_guard<std::mutex> guard(p->lock);
    return p->state == BxConsolePipeline::State::Ready ? p->heap_param : UINT_MAX;
}

UINT bx_console_array_ring_size() {
    // Hold sixteen maximum-size slices, including each slice's metadata, null entry and padding.
    static const UINT size = bx_console_shaders_enabled() && texture_arrays_enabled() ? 16 * (kBxSliceStride * kArrayEntries + 8) : 0;
    return size;
}

bool bx_console_pipeline_arrays(BxConsolePipeline* p, const BxConsoleArray** arrays, size_t* count) {
    if (!p) return false;
    std::lock_guard<std::mutex> guard(p->lock);
    if (p->state != BxConsolePipeline::State::Ready) return false;
    *arrays = p->arrays.data();   // not changed once the pipeline is ready
    *count = p->arrays.size();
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
