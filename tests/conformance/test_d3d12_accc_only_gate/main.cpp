/*
 * A DXBC container with console code (ACCC) and no DXIL chunk, whose ACCC payload the shader
 * bridge cannot inspect, is refused by d3d12_xs's shader gate instead of reaching the host.
 *
 * No PC host can compile console code, and a host's shader converter may fault on such a container
 * instead of returning an error (#800: a NULL read inside the converter of the layer used then, on
 * the target build's runs). The gate already refused ACCC-only containers it could classify, and
 * all of them when no bridge is loaded; a container the bridge could not inspect was passed
 * through ("pass_uninspected"). So:
 *   1. CreateComputePipelineStateX with the container below returns S_OK and an object: #722's
 *      logged null pipeline for a refused compute shader.
 *   2. The log records the gate's refusal ("decision=reject_accc_only_uninspected") and no
 *      "pass_uninspected" for it.
 *
 * The container is synthetic: chunks SFI0 (8 zero bytes), HASH (20 zero bytes) and ACCC, whose
 * payload is an FSPX header (version 1, one section) with section 0 at offset 1, inside the header
 * and section table, which the bridge's FSPX parser rejects.
 *
 * Slots: object vtables put 7 entries (IUnknown, ID3D12Object) in front of the GDK's
 * D3D12Device_Function_Table (CreateComputePipelineStateX 55). 2 Release.
 */
#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

extern "C" __declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(PVOID adapter, const void* params, REFIID riid,
                                                                      void** ppv);

namespace {

constexpr int kRelease = 2;
constexpr int kDevCreateComputePipelineStateX = 7 + 55;

const uint8_t kAcccOnly[] = {
    0x44, 0x58, 0x42, 0x43, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 
    0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0xa0, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 
    0x2c, 0x00, 0x00, 0x00, 0x3c, 0x00, 0x00, 0x00, 0x58, 0x00, 0x00, 0x00, 0x53, 0x46, 0x49, 0x30, 
    0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x48, 0x41, 0x53, 0x48, 
    0x14, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x41, 0x43, 0x43, 0x43, 0x40, 0x00, 0x00, 0x00, 
    0x46, 0x53, 0x50, 0x58, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 
    0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};

template <typename Fn>
Fn slot(void* object, int index) {
    return reinterpret_cast<Fn>((*static_cast<void* const* const*>(object))[index]);
}
using ReleaseFn = ULONG(STDMETHODCALLTYPE*)(void*);
using CreateComputeXFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, UINT, const void*, REFIID,
                                                     void**);

int g_failed = 0, g_checks = 0;
#define CHECK(cond, ...)                                                                      \
    do {                                                                                      \
        ++g_checks;                                                                           \
        if (!(cond)) {                                                                        \
            ++g_failed;                                                                       \
            std::fprintf(stderr, "FAIL: test_d3d12_accc_only_gate:%d: ", __LINE__);           \
            std::fprintf(stderr, __VA_ARGS__);                                                \
            std::fprintf(stderr, "\n");                                                       \
        }                                                                                     \
    } while (0)

std::string read_log() {
    char path[MAX_PATH];
    const DWORD n = GetEnvironmentVariableA("BX_LOG_FILE", path, sizeof(path));
    if (n == 0 || n >= sizeof(path)) return {};
    std::string text;
    if (FILE* f = std::fopen(path, "rb")) {
        char buffer[4096];
        size_t got;
        while ((got = std::fread(buffer, 1, sizeof(buffer), f)) > 0) text.append(buffer, got);
        std::fclose(f);
    }
    return text;
}

} // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetEnvironmentVariableA("BX_NULL_RENDER", nullptr);
    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;   // a non-zero version selects the Xbox-layout device
    std::memcpy(title_params, &version, sizeof(version));
    void* dev = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_accc_only_gate: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
        return 77;
    }
    CHECK(hr == S_OK && dev, "Xbox-layout device creation hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!dev) return 1;
    const std::string log_before = read_log();

    // 1. The refused compute shader comes back as the null pipeline.
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.CS.pShaderBytecode = kAcccOnly;
    desc.CS.BytecodeLength = sizeof(kAcccOnly);
    void* pso = nullptr;
    std::printf("creating the compute pipeline (without the gate, the host gets the container)\n");
    hr = slot<CreateComputeXFn>(dev, kDevCreateComputePipelineStateX)(dev, &desc, 0, nullptr, __uuidof(ID3D12PipelineState), &pso);
    CHECK(hr == S_OK && pso != nullptr, "CreateComputePipelineStateX returns S_OK and the null pipeline (hr=0x%08lx)",
          static_cast<unsigned long>(hr));

    // 2. The gate's decision is logged.
    const std::string log = read_log();
    if (!log.empty()) {
        const std::string mine = log.substr(log_before.size() <= log.size() ? log_before.size() : 0);
        CHECK(mine.find("decision=reject_accc_only_uninspected") != std::string::npos, "the gate logs the refusal");
        CHECK(mine.find("pass_uninspected") == std::string::npos, "the container is not passed to the host");
        CHECK(mine.find("null pipeline returned") != std::string::npos, "the null pipeline is logged");
    } else {
        std::printf("note: no BX_LOG_FILE; the log checks did not run\n");
    }

    if (pso) slot<ReleaseFn>(pso, kRelease)(pso);
    slot<ReleaseFn>(dev, kRelease)(dev);
    if (g_failed) {
        std::fprintf(stderr, "FAIL: test_d3d12_accc_only_gate (%d of %d checks failed)\n", g_failed, g_checks);
        return 1;
    }
    std::printf("PASS: test_d3d12_accc_only_gate (%d of %d checks passed)\n", g_checks, g_checks);
    return 0;
}
