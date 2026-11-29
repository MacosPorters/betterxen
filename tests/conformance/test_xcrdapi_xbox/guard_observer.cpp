// Test-only XMem provider. Records guard calls on stable buffers without remapping memory.
#include <windows.h>
#include <cstdint>

namespace {
volatile LONG enters = 0;
volatile LONG leaves = 0;
}

extern "C" __declspec(dllexport) void bx_xmem_remap_guard_enter() {
    InterlockedIncrement(&enters);
}

extern "C" __declspec(dllexport) void bx_xmem_remap_guard_leave() {
    InterlockedIncrement(&leaves);
}

extern "C" __declspec(dllexport) uint64_t bx_test_guard_counts() {
    const auto enter_count = static_cast<uint32_t>(InterlockedCompareExchange(&enters, 0, 0));
    const auto leave_count = static_cast<uint32_t>(InterlockedCompareExchange(&leaves, 0, 0));
    return (static_cast<uint64_t>(enter_count) << 32) | leave_count;
}
