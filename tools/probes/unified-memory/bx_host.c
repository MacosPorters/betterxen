/* Probe only (Milestone 0): the Windows half of bx_host. Built with mingw and stamped as a Wine
 * builtin so Wine loads bx_host.so beside it. */
#include <windows.h>
#include <winternl.h>
#include <stdint.h>

typedef NTSTATUS (WINAPI *dispatcher_t)(UINT64 handle, unsigned int code, void *args);
NTSYSAPI void *NTAPI RtlFindExportedRoutineByName(void *module, const char *name);
NTSYSAPI NTSTATUS NTAPI NtQueryVirtualMemory(HANDLE process, const void *address, int info_class, void *buffer, SIZE_T size, SIZE_T *returned);

static UINT64 g_handle;
static dispatcher_t g_dispatch;
static NTSTATUS g_init = (NTSTATUS)0xC0000001;

struct alias_args { uint64_t dst, src, size; int32_t kr; int32_t cur, max; };
struct stats_args { uint64_t phys_footprint, resident, wired_pages, page_size, host_page_size; };

__declspec(dllexport) NTSTATUS bx_host_init(void)
{
    HMODULE self = NULL;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)(void *)bx_host_init, &self);
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    dispatcher_t *slot = (dispatcher_t *)RtlFindExportedRoutineByName(ntdll, "__wine_unix_call_dispatcher");
    if (!slot || !*slot) return g_init = (NTSTATUS)0xC0000139;   /* entry point not found */
    g_dispatch = *slot;
    /* 1000: Wine's MemoryWineUnixFuncs / MemoryWineLoadUnixLib. */
    g_init = NtQueryVirtualMemory(GetCurrentProcess(), self, 1000,&g_handle, sizeof(g_handle), NULL);
    return g_init;
}

__declspec(dllexport) int bx_host_alias(void *dst, void *src, uint64_t size, int *cur, int *max)
{
    struct alias_args a = { (uint64_t)(uintptr_t)dst, (uint64_t)(uintptr_t)src, size, -1, 0, 0 };
    if (g_init) return -2;
    if (g_dispatch(g_handle, 0, &a)) return -3;
    if (cur) *cur = a.cur;
    if (max) *max = a.max;
    return a.kr;
}

__declspec(dllexport) int bx_host_stats(uint64_t *out5)
{
    struct stats_args s = {0};
    if (g_init) return -2;
    if (g_dispatch(g_handle, 1, &s)) return -3;
    out5[0] = s.phys_footprint; out5[1] = s.resident; out5[2] = s.wired_pages; out5[3] = s.page_size; out5[4] = s.host_page_size;
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved) { (void)inst; (void)reason; (void)reserved; return TRUE; }
