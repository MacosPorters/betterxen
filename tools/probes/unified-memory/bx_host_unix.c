/* Probe only (Milestone 0): the native half of bx_host. x86_64 Mach-O, loaded by Wine as the
 * unix library of bx_host.dll. Uses public macOS interfaces on the process's own memory. */
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdint.h>
#include <unistd.h>

typedef int NTSTATUS;
typedef NTSTATUS (*unixlib_entry_t)(void *args);

struct alias_args { uint64_t dst, src, size; int32_t kr; int32_t cur, max; };
struct stats_args { uint64_t phys_footprint, resident, wired_pages, page_size, host_page_size; };

/* Maps the pages at `src` a second time at `dst` (replacing what is mapped there), shared. */
static NTSTATUS bx_alias(void *p)
{
    struct alias_args *a = p;
    mach_vm_address_t target = a->dst;
    vm_prot_t cur = 0, max = 0;
    a->kr = mach_vm_remap(mach_task_self(), &target, a->size, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                          mach_task_self(), a->src, FALSE, &cur, &max, VM_INHERIT_NONE);
    a->cur = cur;
    a->max = max;
    return 0;
}

static NTSTATUS bx_stats(void *p)
{
    struct stats_args *s = p;
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    s->phys_footprint = s->resident = 0;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) == KERN_SUCCESS) {
        s->phys_footprint = info.phys_footprint;
        s->resident = info.resident_size;
    }
    vm_statistics64_data_t vm;
    mach_msg_type_number_t n = HOST_VM_INFO64_COUNT;
    s->wired_pages = 0;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&vm, &n) == KERN_SUCCESS) s->wired_pages = vm.wire_count;
    s->page_size = (uint64_t)getpagesize();
    vm_size_t hp = 0;
    host_page_size(mach_host_self(), &hp);
    s->host_page_size = hp;
    return 0;
}

__attribute__((visibility("default"))) const unixlib_entry_t __wine_unix_call_funcs[] = { bx_alias, bx_stats };
