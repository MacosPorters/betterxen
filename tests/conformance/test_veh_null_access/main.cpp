/*
 * A write to address 0 from the title's own code is reported as a null-page access, not as a page
 * being remapped.
 *
 * bx_runtime_veh retries an access violation in the title's code once no xmem remap is in
 * progress (retry_after_remap, #722), and logs "remap_window_checked ... still unmapped" when the
 * address is still not accessible. The target build's hang watchdog ends the process on purpose by
 * writing to address 0, and that was logged as a remap problem. The null page is never title
 * memory, so such a fault is now logged as "title_null_access" with the address, and the retry
 * path is not taken.
 *
 * The test (this executable is the "title") writes to address 0 from a thread of its own. A
 * vectored handler registered after bx_runtime_veh's sends that thread to ExitThread. Checks:
 *   1. the fault reached the test's handler (bx_runtime_veh did not swallow it);
 *   2. the log has "title_null_access" with "address 0x0", and no "remap_window_checked".
 */
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <string>

extern "C" PVOID WINAPI XMemVirtualAlloc(PVOID, SIZE_T, DWORD, uint64_t, DWORD);

namespace {

volatile LONG g_null_faults = 0;
int g_failed = 0, g_checks = 0;

#define CHECK(cond, what)                                                       \
    do {                                                                        \
        ++g_checks;                                                             \
        if (!(cond)) {                                                          \
            ++g_failed;                                                         \
            std::fprintf(stderr, "FAIL: test_veh_null_access: %s\n", what);     \
        }                                                                       \
    } while (0)

[[noreturn]] void leave_thread() { ExitThread(0); }

LONG CALLBACK end_faulting_thread(PEXCEPTION_POINTERS ep) {
    const EXCEPTION_RECORD& rec = *ep->ExceptionRecord;
    if (rec.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || rec.NumberParameters < 2 || rec.ExceptionInformation[1] != 0) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    InterlockedIncrement(&g_null_faults);
    // Continue in leave_thread, with the stack aligned as a call would leave it.
    ep->ContextRecord->Rsp = (ep->ContextRecord->Rsp & ~static_cast<DWORD64>(0xF)) - 8;
    ep->ContextRecord->Rip = reinterpret_cast<DWORD64>(&leave_thread);
    return EXCEPTION_CONTINUE_EXECUTION;
}

DWORD WINAPI write_null(void*) {
    *static_cast<volatile uint32_t*>(nullptr) = 0;
    return 1;
}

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
    // xmem is loaded (bx_runtime_veh takes the remap path only with it).
    // The import keeps xmem.dll linked; the call's result does not matter here.
    void* volatile keep = reinterpret_cast<void*>(&XMemVirtualAlloc);
    (void)keep;
    CHECK(GetModuleHandleW(L"xmem.dll") != nullptr, "xmem.dll is loaded");
    const std::string before = read_log();

    PVOID handler = AddVectoredExceptionHandler(0, end_faulting_thread);   // after bx_runtime_veh's
    CHECK(handler != nullptr, "test handler installed");
    HANDLE thread = CreateThread(nullptr, 0, write_null, nullptr, 0, nullptr);
    CHECK(thread && WaitForSingleObject(thread, 10000) == WAIT_OBJECT_0, "the faulting thread ends");
    DWORD code = 99;
    if (thread) {
        GetExitCodeThread(thread, &code);
        CloseHandle(thread);
    }
    RemoveVectoredExceptionHandler(handler);
    CHECK(g_null_faults == 1, "the null write reached the test's handler once");
    CHECK(code == 0, "the thread ended through the test's handler");

    const std::string log = read_log();
    if (!log.empty()) {
        const std::string mine = log.substr(before.size() <= log.size() ? before.size() : 0);
        CHECK(mine.find("\"title_null_access\"") != std::string::npos, "the log has title_null_access");
        CHECK(mine.find("write of address 0x0 ") != std::string::npos, "the log names the write and address 0");
        CHECK(mine.find("remap_window_checked") == std::string::npos, "the fault is not logged as a remap");
    } else {
        std::printf("note: no BX_LOG_FILE; the log checks did not run\n");
    }
    if (g_failed) {
        std::fprintf(stderr, "FAIL: test_veh_null_access (%d of %d checks failed)\n", g_failed, g_checks);
        return 1;
    }
    std::printf("PASS: test_veh_null_access (%d of %d checks passed)\n", g_checks, g_checks);
    return 0;
}
