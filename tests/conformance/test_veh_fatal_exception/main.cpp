/*
 * runtime_veh records a first-chance exception that ends the process when nothing handles it, with
 * the faulting instruction as module+rva, even when the process ends without any other log line.
 *
 * Under Wine a process ended by an unhandled exception exits with the exception code, and its Unix
 * exit status is the code's low byte: an integer division by zero ends a run with status 148 and
 * nothing in the log. The test starts itself as a child that divides by zero at a labelled
 * instruction with no handler of its own. The parent checks:
 *   1. the child's exit code is STATUS_INTEGER_DIVIDE_BY_ZERO (0xC0000094), unchanged by the shim;
 *   2. the log has a fatal_exception line naming exception 0xc0000094 at this executable plus the
 *      label's RVA, which the parent computes from its own image (the same file), not the shim.
 * Needs BX_LOG_FILE (bx-cli --log).
 */
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

extern "C" uint64_t bx_veh_get_clwb_trap_count(void);   // keeps the import of bx_runtime_veh

extern "C" void bx_divide_site(void);
// eax / ecx with ecx = 0 at the label: #DE, STATUS_INTEGER_DIVIDE_BY_ZERO.
__asm__(".text\n"
        ".globl bx_divide_site\n"
        "bx_divide_site_setup:\n"
        "bx_divide_site:\n"
        "    xor %ecx, %ecx\n"
        "    mov $10, %eax\n"
        "    cdq\n"
        "bx_divide_fault:\n"
        "    idiv %ecx\n"
        "    ret\n");
extern "C" void bx_divide_fault(void);
__asm__(".globl bx_divide_fault\n");

namespace {

std::string read_file(const char* path) {
    std::string text;
    if (FILE* f = std::fopen(path, "rb")) {
        char buffer[4096];
        size_t got;
        while ((got = std::fread(buffer, 1, sizeof(buffer), f)) > 0) text.append(buffer, got);
        std::fclose(f);
    }
    return text;
}

}  // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc >= 2 && std::strcmp(argv[1], "child") == 0) {
        bx_veh_get_clwb_trap_count();
        bx_divide_site();
        return 0;   // not reached
    }
    int failed = 0;
    auto check = [&](bool ok, const char* what) {
        if (!ok) {
            ++failed;
            std::fprintf(stderr, "FAIL: test_veh_fatal_exception: %s\n", what);
        }
    };
    char self[MAX_PATH];
    GetModuleFileNameA(nullptr, self, sizeof(self));
    std::string command = std::string("\"") + self + "\" child";
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessA(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        std::fprintf(stderr, "FAIL: test_veh_fatal_exception: cannot start the child (%lu)\n", GetLastError());
        return 1;
    }
    WaitForSingleObject(pi.hProcess, 60000);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    std::printf("child exit code 0x%08lx\n", code);
    check(code == 0xC0000094, "the child ends with STATUS_INTEGER_DIVIDE_BY_ZERO");
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    const uintptr_t rva = reinterpret_cast<uintptr_t>(&bx_divide_fault) - base;
    const char* name = std::strrchr(self, '\\');
    name = name ? name + 1 : self;
    char want[MAX_PATH + 64];
    std::snprintf(want, sizeof(want), "exception 0xc0000094 at %s+%llx ", name, static_cast<unsigned long long>(rva));
    char log_path[MAX_PATH];
    const DWORD n = GetEnvironmentVariableA("BX_LOG_FILE", log_path, sizeof(log_path));
    if (n && n < sizeof(log_path)) {
        const std::string log = read_file(log_path);
        check(log.find("\"event\":\"fatal_exception\"") != std::string::npos, "the log has a fatal_exception line");
        check(log.find(want) != std::string::npos, "the line names the dividing instruction as module+rva");
        if (log.find(want) == std::string::npos) std::printf("wanted: %s\n", want);
    } else {
        check(false, "BX_LOG_FILE is set (run through bx-cli --log)");
    }
    if (failed) {
        std::fprintf(stderr, "FAIL: test_veh_fatal_exception (%d checks failed)\n", failed);
        return 1;
    }
    std::printf("PASS: test_veh_fatal_exception\n");
    return 0;
}
