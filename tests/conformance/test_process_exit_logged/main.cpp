/*
 * Every call that ends the process leaves one `process_exit` line in the log before it ends, and
 * the exit code is unchanged.
 *
 * The test starts itself three times as a child that ends through (a) ExitProcess(148), (b)
 * TerminateProcess(GetCurrentProcess(), 149) and (c) ntdll!NtTerminateProcess(-1, 150) called
 * through a pointer from GetProcAddress. The expected values are the test's own: each child's exit
 * code (from GetExitCodeProcess) must be the code it passed, and the log must hold, for each, a
 * line `"event":"process_exit"` whose detail starts `<API>(<code> = 0x<hex>) tid=<child thread>`
 * and whose caller chain (` <- module+offset`) starts in this executable, inside the function that
 * made the call.
 */
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "bx_log.h"

namespace {

int g_failed = 0;
#define CHECK(cond, ...)                                                         \
    do {                                                                         \
        if (!(cond)) {                                                           \
            ++g_failed;                                                          \
            std::fprintf(stderr, "FAIL: test_process_exit_logged:%d: ", __LINE__); \
            std::fprintf(stderr, __VA_ARGS__);                                   \
            std::fprintf(stderr, "\n");                                          \
        }                                                                        \
    } while (0)

using NtTerminateProcessFn = LONG(WINAPI*)(HANDLE, LONG);

// The thread id each child reports, so the parent can match its line.
void announce_thread() {
    std::printf("child tid=%lu\n", static_cast<unsigned long>(GetCurrentThreadId()));
    std::fflush(stdout);
}

__attribute__((noinline)) void end_by_exit_process() {
    announce_thread();
    ExitProcess(148);
}

__attribute__((noinline)) void end_by_terminate_process() {
    announce_thread();
    TerminateProcess(GetCurrentProcess(), 149);
    asm volatile("" ::: "memory");
}

__attribute__((noinline)) void end_by_nt_terminate_process() {
    announce_thread();
    const auto nt = reinterpret_cast<NtTerminateProcessFn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtTerminateProcess")));
    if (nt) nt(reinterpret_cast<HANDLE>(static_cast<intptr_t>(-1)), 150);
    asm volatile("" ::: "memory");
}

struct Case {
    const char* arg;
    const char* api;
    unsigned code;
    void (*function)();
};
const Case kCases[] = {
    {"exit_process", "ExitProcess", 148, end_by_exit_process},
    {"terminate_process", "TerminateProcess", 149, end_by_terminate_process},
    {"nt_terminate_process", "NtTerminateProcess", 150, end_by_nt_terminate_process},
};

std::string read_file(const char* path) {
    std::string text;
    if (FILE* f = std::fopen(path, "rb")) {
        char buffer[65536];
        size_t n;
        while ((n = std::fread(buffer, 1, sizeof(buffer), f)) > 0) text.append(buffer, n);
        std::fclose(f);
    }
    return text;
}

// Runs this executable with `arg`; returns its exit code and the thread id it printed.
bool run_child(const char* arg, DWORD* code, unsigned long* tid) {
    wchar_t self[MAX_PATH];
    if (!GetModuleFileNameW(nullptr, self, MAX_PATH)) return false;
    wchar_t command[2 * MAX_PATH];
    std::swprintf(command, 2 * MAX_PATH, L"\"%ls\" %hs", self, arg);

    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    HANDLE read_end = nullptr, write_end = nullptr;
    if (!CreatePipe(&read_end, &write_end, &inherit, 0)) return false;
    SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = write_end;
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    const BOOL started = CreateProcessW(nullptr, command, nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi);
    CloseHandle(write_end);
    if (!started) {
        CloseHandle(read_end);
        return false;
    }
    std::string output;
    char buffer[256];
    DWORD got = 0;
    while (ReadFile(read_end, buffer, sizeof(buffer), &got, nullptr) && got) output.append(buffer, got);
    CloseHandle(read_end);
    WaitForSingleObject(pi.hProcess, 60000);
    GetExitCodeProcess(pi.hProcess, code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    const size_t at = output.find("child tid=");
    *tid = at == std::string::npos ? 0 : std::strtoul(output.c_str() + at + 10, nullptr, 10);
    return true;
}

// The first `process_exit` detail in `log` that starts with `head`, or "".
std::string exit_line(const std::string& log, const std::string& head) {
    const std::string marker = "\"event\":\"process_exit\",\"detail\":\"" + head;
    const size_t at = log.find(marker);
    if (at == std::string::npos) return "";
    const size_t start = at + marker.size() - head.size();
    return log.substr(start, log.find('"', start) - start);
}

}  // namespace

int main(int argc, char** argv) {
    // Imports bx_runtime_veh.dll, as a title does through the shims, so it is loaded in every child.
    if (!bx_get_runtime_config()) {
        std::printf("FAIL: test_process_exit_logged: no runtime configuration\n");
        return 1;
    }
    if (argc > 1) {
        for (const Case& c : kCases) {
            if (std::strcmp(argv[1], c.arg) == 0) c.function();
        }
        return 1;   // the call did not end the process
    }

    char log_path[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableA("BX_LOG_FILE", log_path, sizeof(log_path));
    if (n == 0 || n >= sizeof(log_path)) {
        std::printf("FAIL: test_process_exit_logged: BX_LOG_FILE must be set (run under bx-cli run --log)\n");
        return 1;
    }

    const uintptr_t image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    for (const Case& c : kCases) {
        const size_t before = read_file(log_path).size();
        DWORD code = 0;
        unsigned long tid = 0;
        if (!run_child(c.arg, &code, &tid)) {
            CHECK(false, "%s: could not start the child (error %lu)", c.api, GetLastError());
            continue;
        }
        CHECK(code == c.code, "%s: the child's exit code must stay %u (got %lu)", c.api, c.code,
              static_cast<unsigned long>(code));

        const std::string log = read_file(log_path).substr(before);
        char head[128];
        std::snprintf(head, sizeof(head), "%s(%u = 0x%x) tid=%lu ", c.api, c.code, c.code, tid);
        const std::string detail = exit_line(log, head);
        CHECK(!detail.empty(), "%s: no process_exit line starting '%s'", c.api, head);
        if (detail.empty()) continue;
        std::printf("logged: %s\n", detail.c_str());

        const std::string caller = " <- test_process_exit_logged.exe+";
        const size_t at = detail.find(caller);
        CHECK(at != std::string::npos, "%s: the first caller must be in this executable: %s", c.api, detail.c_str());
        if (at != std::string::npos) {
            const uintptr_t offset = std::strtoull(detail.c_str() + at + caller.size(), nullptr, 16);
            const uintptr_t start = reinterpret_cast<uintptr_t>(c.function) - image;
            CHECK(offset > start && offset < start + 0x100, "%s: the first caller (+%llx) must be the calling function (+%llx)",
                  c.api, static_cast<unsigned long long>(offset), static_cast<unsigned long long>(start));
        }
    }

    if (g_failed) {
        std::printf("FAIL: test_process_exit_logged (%d failed)\n", g_failed);
        return 1;
    }
    std::printf("PASS: test_process_exit_logged\n");
    return 0;
}
