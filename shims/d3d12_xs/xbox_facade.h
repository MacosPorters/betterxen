#ifndef BETTERXEN_D3D12_XS_XBOX_FACADE_H
#define BETTERXEN_D3D12_XS_XBOX_FACADE_H

/*
 * Xbox-layout objects in front of the PC proxies (ADR 0009).
 *
 * A title built against the Xbox Series D3D12 header calls every method through the object's
 * function table, whose slot order differs from PC D3D12. A BxXboxObject has the Xbox object
 * layout and an Xbox-order table (xbox_tables_generated.cpp); each slot forwards to the PC
 * object it hosts, which is usually one of the PC proxies in proxy.h.
 *
 * Layout (from the Xbox header): the function-table pointer, a 32-bit flags word and the
 * reference count make up every object's 16-byte base. ID3D12Device adds a 64-bit null constant
 * buffer address at +16 and a 64-byte union at +24 whose first byte, m_OutOfLineFlags, makes
 * inline helpers call out through the table when non-zero. The same layout is used for every
 * interface family; the fields after the base are ignored by the others. Command lists add a
 * put buffer and are not wrapped yet.
 */
#include "console_formats.h"
#include "proxy.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>

struct BxXboxIface {
    const char* name;              // Xbox leaf interface, for logs
    const IID* iids;               // Xbox interface IDs this table answers
    size_t iid_count;
    const IID* host_iid;           // PC interface the hosted object provides
    const void* const* table;      // Xbox-order function table
    size_t slots;
};

/*
 * Interface-specific Xbox fields follow the 16-byte base. ID3D12Device: null constant-buffer
 * address at +16, m_OutOfLineFlags at +24. ID3D12GraphicsCommandList: m_Putter at +16 (five
 * put-buffer pointers and 256 reserved bytes), CPU state at +312, the graphics and compute root
 * packet-header tables at +316 and +828 and the PSO shadow at +1340; the whole object is 1384
 * bytes (an 8-byte field at +1376 follows), which the title's inline code writes. Zero put
 * pointers make every inline fast path fail its room check and call through the table. The other
 * interfaces define no fields here. The area below is the largest Xbox object (the command list)
 * plus a margin, so title writes never reach BetterXen's state after it: with 1360 bytes the
 * list's last field was BetterXen's host pointer, and the title overwrote it.
 */
constexpr size_t kBxXboxCommandListBytes = 1384;
constexpr size_t kBxXboxFieldBytes = kBxXboxCommandListBytes - 16 + 64;

struct BxXboxObject {
    const void* const* function_table;
    uint32_t xbox_flags;
    uint32_t xbox_ref_count;       // kept equal to `refs` for anything reading the Xbox field
    uint8_t xbox_fields[kBxXboxFieldBytes];
    // BetterXen state, after every field the Xbox layout defines.
    IUnknown* host;                // owns one reference; typed as iface->host_iid
    const BxXboxIface* iface;
    std::atomic<ULONG> refs;
};
static_assert(offsetof(BxXboxObject, xbox_ref_count) == 12, "Xbox m_RefCount offset");
static_assert(offsetof(BxXboxObject, xbox_fields) == 16, "Xbox interface fields start after the base");
static_assert(offsetof(BxXboxObject, host) >= kBxXboxCommandListBytes, "BetterXen state lies past every Xbox field");
static_assert(offsetof(BxXboxObject, host) >= 1372, "BetterXen state follows the Xbox command-list fields");
constexpr size_t kBxXboxDeviceOutOfLineOffset = 24;

/* The Xbox table for `riid`, or nullptr when none of the wrapped families answers it. */
const BxXboxIface* bx_xbox_iface_for(REFIID riid);

/* Wraps `host` (consumes the caller's reference) in the Xbox object for `riid`. One Xbox object
   exists per host object and family. When no family answers `riid`, `host` is returned as is
   and that is logged. */
void* bx_xbox_wrap(REFIID riid, void* host, HRESULT* failure = nullptr);

/* The interface to ask a host object for when a title names `riid`: the PC interface the Xbox
   table for `riid` forwards to, or `riid` itself when no table answers it. A title names Xbox
   interface IDs, some of which no PC interface has (the command lists from
   ID3D12GraphicsCommandList4 on); a host that knows only the PC IDs returns E_NOINTERFACE. */
REFIID bx_xbox_host_riid(REFIID riid);

/* After a (REFIID, void**) creation call: wraps a successful result. */
HRESULT bx_xbox_wrap_result(HRESULT hr, REFIID riid, void** ppv);

/* The hosted PC object when `p` is one of our Xbox objects, otherwise `p` itself. */
IUnknown* bx_xbox_unwrap(const void* p);
template <typename T>
T* bx_xbox_unwrap_as(T* p) {
    return static_cast<T*>(static_cast<void*>(bx_xbox_unwrap(p)));
}
template <typename T>
const T* bx_xbox_unwrap_as(const T* p) {
    return static_cast<const T*>(static_cast<void*>(bx_xbox_unwrap(p)));
}

template <typename T>
T* bx_xbox_host(void* self) {
    return static_cast<T*>(static_cast<BxXboxObject*>(self)->host);
}

/* Unwraps an array of interface pointers for one forwarded call. */
template <typename T>
class BxXboxUnwrapArray {
public:
    BxXboxUnwrapArray(T* const* items, UINT count) : count_(count) {
        if (!items || count == 0) {
            ok_ = true;
            return;
        }
        data_ = count <= kInline ? inline_ : new (std::nothrow) T*[count];
        ok_ = data_ != nullptr;
        for (UINT i = 0; ok_ && i < count; ++i) data_[i] = bx_xbox_unwrap_as(items[i]);
    }
    ~BxXboxUnwrapArray() {
        if (data_ && data_ != inline_) delete[] data_;
    }
    BxXboxUnwrapArray(const BxXboxUnwrapArray&) = delete;
    BxXboxUnwrapArray& operator=(const BxXboxUnwrapArray&) = delete;
    bool ok() const { return ok_; }
    T* const* data() const { return data_; }

private:
    static constexpr UINT kInline = 16;
    T* inline_[kInline] = {};
    T** data_ = nullptr;
    UINT count_ = 0;
    bool ok_ = false;
};

extern "C" {
HRESULT STDMETHODCALLTYPE bx_xbox_query_interface(void* self, REFIID riid, void** ppv);
ULONG STDMETHODCALLTYPE bx_xbox_add_ref(void* self);
ULONG STDMETHODCALLTYPE bx_xbox_release(void* self);
void STDMETHODCALLTYPE bx_xbox_get_device(void* self, REFIID riid, void** ppv);

/* Xbox ID3D12Device::CreateCommandQueueX: the Xbox queue description selects a hardware
   engine/pipe and queue index; the PC queue gets the same type and flags at normal priority. */
struct BxXboxCommandQueueDesc {
    D3D12_COMMAND_LIST_TYPE Type;
    D3D12_COMMAND_QUEUE_FLAGS Flags;
    UINT EngineOrPipeIndex;
    UINT QueueIndex;
};
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_command_queue_x(void* self, const BxXboxCommandQueueDesc* desc,
                                                                REFIID riid, void** ppv);

/* Xbox ID3D12Device::CreateCommandListX. ResourceBarrierBatchSize sizes an Xbox-side batch and is
   not used by the host. */
struct BxXboxCommandListDesc {
    D3D12_COMMAND_LIST_TYPE Type;
    UINT Flags;
    UINT NodeMask;
    UINT ResourceBarrierBatchSize;
};
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_command_list_x(void* self, const BxXboxCommandListDesc* desc,
                                                               ID3D12CommandAllocator* allocator,
                                                               ID3D12PipelineState* initial_state, REFIID riid,
                                                               void** ppv);

/* Frame pacing (frame_pacing.cpp): Xbox ID3D12Device::SetFrameIntervalX, ScheduleFrameEventX and
   WaitFrameEventX, emulated with a host timer. Event types: 0 origin, 1 display vblank, 2 flip. */
struct BxXboxFrameObjectList {
    UINT Count;
    HANDLE* pObjects;
};
// GetFrameStatisticsX (authorized GDK header): D3D12XBOX_FRAME_STATISTICS is a 32-bit Type and,
// 8 bytes in, a union of the per-type structures; the two this layer fills are mirrored here.
constexpr UINT kStatsFrameEvent = 0x2, kStatsPresent = 0x1000;
constexpr UINT kStatsKnownTypes = 0x1 | 0x2 | 0x4 | 0x100 | 0x1000 | 0x10000 | 0x100000;
constexpr UINT kEventSignalPending = 0x1;   // D3D12XBOX_FRAME_EVENT_STATISTICS_FLAG_SIGNAL_PENDING
struct BxXboxFrameEventStatistics {   // D3D12XBOX_FRAME_EVENT_STATISTICS
    UINT32 EventType;
    UINT64 WaitCallTime;
    UINT64 SignalTime;
    UINT64 WaitReturnTime;
    UINT32 IntervalOffsetInMicroseconds;
    UINT32 SignalFlags;
    UINT32 StatisticsFlags;
};
struct BxXboxPresentStatistics {   // D3D12XBOX_PRESENT_STATISTICS
    UINT8 PlaneIndex;
    UINT8 PlaneCount;
    UINT8 ViewCount;
    UINT64 PresentCallTime;
    UINT64 PresentQueueTime;
    UINT64 PresentReturnTime;
    UINT64 GPUProcessTime;
    UINT8 QueuedFrameCount;
    UINT16 PlaneSwapMask;
    UINT32 Flags;
};
struct BxXboxFrameStatistics {   // D3D12XBOX_FRAME_STATISTICS
    UINT32 Type;
    union {
        BxXboxFrameEventStatistics Event;
        BxXboxPresentStatistics Present;
        UINT8 Bytes[48];   // the union's size: its largest members are 48 bytes
    };
};
static_assert(sizeof(BxXboxFrameEventStatistics) == 48 && sizeof(BxXboxPresentStatistics) == 48, "statistics layout");
static_assert(sizeof(BxXboxFrameStatistics) == 56 && offsetof(BxXboxFrameStatistics, Event) == 8, "frame statistics layout");

HRESULT STDMETHODCALLTYPE bx_xbox_device_get_frame_statistics_x(void* self, UINT64 token, UINT type_set, UINT* count,
                                                                 void* statistics);
// Records PresentX for its frame pipeline token (frame_pacing.cpp keeps the history).
void bx_xbox_frame_stats_present(UINT64 token, UINT64 call_time, UINT64 return_time);

struct BxXboxFrameWaitList {
    UINT Count;
    HANDLE* pObjects;
    UINT* pSignaledObjectIndex;
};
HRESULT STDMETHODCALLTYPE bx_xbox_device_set_frame_interval_x(void* self, IDXGIOutput* output, UINT length_us,
                                                              UINT period, UINT flags);
HRESULT STDMETHODCALLTYPE bx_xbox_device_schedule_frame_event_x(void* self, UINT type, UINT offset_us,
                                                                const BxXboxFrameObjectList* signals, UINT flags);
HRESULT STDMETHODCALLTYPE bx_xbox_device_wait_frame_event_x(void* self, UINT type, UINT timeout_ms,
                                                            const BxXboxFrameWaitList* waits, UINT flags,
                                                            UINT64* token);

/*
 * Title memory and host objects (ADR 0009). Everything that maps title-visible GPU memory to
 * host objects goes through these functions, so the layer behind them can be
 * replaced on its own: title descriptor handles to host handles (descriptor_heaps.cpp) and title
 * GPU addresses to host addresses (placed_x.cpp). Unknown values pass through unchanged.
 */
D3D12_CPU_DESCRIPTOR_HANDLE bx_xbox_host_cpu_handle(D3D12_CPU_DESCRIPTOR_HANDLE title);
D3D12_GPU_DESCRIPTOR_HANDLE bx_xbox_host_gpu_handle(D3D12_GPU_DESCRIPTOR_HANDLE title);
D3D12_GPU_VIRTUAL_ADDRESS bx_xbox_host_gpu_va(D3D12_GPU_VIRTUAL_ADDRESS title);
/* True, with the host address in *host, when `title` lies in memory this layer has a host buffer
 * for; false (and *host untouched) otherwise. */
bool bx_xbox_try_host_gpu_va(D3D12_GPU_VIRTUAL_ADDRESS title, D3D12_GPU_VIRTUAL_ADDRESS* host);
/* Unified title memory (unified_memory.h). A placed buffer whose host buffer is the title's memory
   starts `bias` bytes into that host buffer: bx_xbox_buffer_bias(host) (0 for every other
   resource). A command that names the buffer with an offset resolves it with
   bx_xbox_resolve_buffer, which also follows a remap. bx_xbox_unified_buffer says whether `host`
   is such a buffer and gives the title's address and description of it. */
uint64_t bx_xbox_buffer_bias(ID3D12Resource* host);
/* For a command recorded now that names [offset, offset + bytes) of `host`: the host resource and
   offset that hold those bytes. For such a buffer the offset gains the bias; after the title maps
   other pages under it (it is stale), the bytes are found in the pages mapped there now
   (bx_unified_cover), on a host resource other than `exclude` (a copy's other operand). Other
   resources are left as they are. False, with both left unchanged, when the range lies outside the
   title's buffer or cannot be wrapped; the caller then skips the operation and logs it
   (bx_xbox_log_unresolved_buffer). Resolution happens when the command is recorded: a command
   recorded before a remap and executed after it still uses the old pages (stated limit, #866). */
bool bx_xbox_resolve_buffer(ID3D12Resource*& host, UINT64& offset, UINT64 bytes, ID3D12Resource* exclude = nullptr);
/* Logs, sampled, what was done instead (`what`, e.g. "ResolveQueryData skipped") because
   bx_xbox_resolve_buffer failed for a buffer (event unified_operand_unavailable). */
void bx_xbox_log_unresolved_buffer(const char* what);
bool bx_xbox_unified_buffer(ID3D12Resource* host, uint64_t* title_va, D3D12_RESOURCE_DESC* title_desc, uint64_t* bias);
/* A whole-resource copy between buffers of which one is such a buffer: its host buffer is larger
   than the title's buffer and starts before it, so the copy is made as a region of the title's
   size. Returns false when neither is one (the caller then copies as before). */
bool bx_xbox_copy_unified_buffers(ID3D12GraphicsCommandList* list, ID3D12Resource* dst, ID3D12Resource* src);
/* Aliasing barriers for unified title memory (#824). Each placed buffer over title memory is its
   own host buffer, and views and bindings of that memory use further host buffers over it. A host
   may keep a write through one of them from a later read of the same memory through another in
   the same list unless an aliasing barrier lies between them (on Mullion: Metal buffers over the
   same pages at different GPU addresses). On the console every view of the memory is the memory,
   so a title never records one. This layer records one aliasing barrier with no resources (which
   the PC documentation defines as "any placed or reserved resource could cause aliasing"):
     - after each title ResourceBarrier or Barrier call that names a placed buffer over title
       memory, or every UAV (a UAV barrier with no resource, a global barrier): the title orders
       its work there, and such a barrier is where a write to that memory is followed by reads;
     - before this layer copies indirect arguments out of title memory (pipelines.cpp).
   Only while unified memory is on; BX_ALIAS_BARRIERS=0 turns them off. bx_xbox_alias_barriers
   says whether they are on; bx_xbox_record_alias_barrier records one in `list` and logs it
   (`alias_barrier`, at the 1st, 2nd, 4th, ... of each site). */
enum class BxAliasSite { AfterResourceBarrier = 0, AfterBarrier = 1, BeforeIndirectCopy = 2 };
bool bx_xbox_alias_barriers();
void bx_xbox_record_alias_barrier(ID3D12GraphicsCommandList* list, BxAliasSite site);
/* The host buffer for a view of placed buffer `host` whose elements are `element` bytes, and the
   view's first element in it (`*first` is moved to it). A view counts whole elements from the
   start of the buffer it is made on. A placed buffer that is the title's memory serves the view
   itself when the element size divides its bias. Otherwise the view is made on a buffer kept over
   the same memory from a start that fits (unified_memory.h, bx_unified_cover), and when there is
   none on a copy of the title's buffer, as every view was before (counted and logged). `writable`:
   a shader writes through the view. Any other resource is returned as it is. */
ID3D12Resource* bx_xbox_buffer_for_view(ID3D12Device* device, ID3D12Resource* host, UINT element, UINT64* first,
                                        bool writable = false);
extern "C" {
/* ID3D12Resource::GetDesc and GetDesc1: such a buffer reports the description the title gave it,
   not its larger host buffer's. */
D3D12_RESOURCE_DESC* STDMETHODCALLTYPE bx_xbox_resource_get_desc(void* self, D3D12_RESOURCE_DESC* out);
D3D12_RESOURCE_DESC1* STDMETHODCALLTYPE bx_xbox_resource_get_desc1(void* self, D3D12_RESOURCE_DESC1* out);
}
/* Title memory bound as index or vertex data (placed_x.cpp). Finds the host buffer that holds
 * [title, title + size), creating one for plain title memory that has none, gives its address
 * in *host and records the range on `list` so that it is copied from the title memory when the
 * list is submitted. False when the memory is not readable or no buffer could be made. */
bool bx_xbox_bind_title_memory(ID3D12GraphicsCommandList* list, D3D12_GPU_VIRTUAL_ADDRESS title, UINT64 size,
                               D3D12_GPU_VIRTUAL_ADDRESS* host);
void bx_xbox_bound_memory_reset(IUnknown* host_list);
/* The host address of [title, title + size) when the host buffer there is the title's memory itself
 * (unified title memory: a placed buffer that is the memory, else a cover over it, made if need be),
 * so that what the host GPU writes there is in title memory. False otherwise, never a copy.
 * With `held`, the host buffer is also returned with a reference the caller releases. */
bool bx_xbox_title_memory_gpu_va(D3D12_GPU_VIRTUAL_ADDRESS title, UINT64 size, D3D12_GPU_VIRTUAL_ADDRESS* host,
                                 ID3D12Resource** held = nullptr);
// A referenced buffer and host-relative offset for a GPU read by title address.
ID3D12Resource* bx_xbox_title_buffer_for_read(D3D12_GPU_VIRTUAL_ADDRESS title, UINT64 size, UINT64* offset);
void bx_xbox_refresh_bound_memory(ID3D12CommandList* const* host_lists, UINT count);
UINT bx_xbox_descriptor_size(D3D12_DESCRIPTOR_HEAP_TYPE type);
/* Command-allocator memory (pipelines.cpp, #806): which allocator a host list records with, and
   the release of an allocator's (or a list's own) memory. */
void bx_xbox_list_note_allocator(const void* host_list, const void* host_allocator);
void bx_xbox_command_memory_forget(const void* host);
void bx_xbox_descriptor_heap_forget(IUnknown* host);
/* Records title-visible memory (from XMemAlloc) for a host resource; freed when it is released. */
bool bx_xbox_title_memory_attach(ID3D12Resource* host, uint64_t title_va, uint64_t size, ULONGLONG attributes);
/* A committed buffer whose XMemAlloc memory at `title_va` the host can wrap (unified_memory.h): a
   host buffer that is that memory, recorded with `attributes` (freed with it), as `riid` in `*out`
   (one reference). False, with nothing made, when it cannot be shared (then the caller keeps its
   own host buffer and attaches the memory). */
bool bx_xbox_title_memory_share(const D3D12_RESOURCE_DESC& desc, uint64_t title_va, ULONGLONG attributes, REFIID riid, void** out);
/* Texture uploads of one submission (console_descriptors.cpp): an open list the shim executes on
   the queue ahead of the title's lists, and the fence value signaled after it. */
struct BxTextureUploads {
    ID3D12GraphicsCommandList* list;
    ID3D12Fence* fence;
    UINT64 value;
    bool recorded;               // set when a copy was recorded on `list`
    ID3D12CommandQueue* queue;   // the submitting queue: texture memory is mapped on it first
};
/* The resource a view of `host` should read so that it sees the texture's contents in title memory
   (placed_x.cpp, #745): for a texture placed in title memory, a copy of its host texture filled
   from that memory (linear, or untiled through the GDK's XG) by a GPU copy recorded on
   `uploads->list`, and filled again when a sampled hash of that memory changes (checked at a
   backed-off interval); `host` itself for everything else, without `uploads`, and until a copy
   has been recorded (failures are logged). */
ID3D12Resource* bx_xbox_texture_contents(ID3D12Resource* host, BxTextureUploads* uploads);
/* Before a title's GPU copy or resolve writes `host` (a host resource): a texture whose memory is
   mapped at first use (placed_x.cpp, #782) gets it now, so the write is kept. */
void bx_xbox_texture_memory_for_write(ID3D12Resource* host);
/* Diagnostic (unified-memory measurements): the title used host resource `host`. `how`: 1 bound as a
   render target or depth buffer, 2 named in a barrier, 4 read or written by a translated draw's view,
   8 source or destination of a copy or resolve. */
void bx_xbox_note_resource_use(ID3D12Resource* host, unsigned how);
/* Diagnostic: a render-target or depth view at host descriptor `handle` shows `host`; and that view
   was bound. */
void bx_xbox_note_target_view(uint64_t handle, ID3D12Resource* host);
void bx_xbox_note_target_bound(uint64_t handle);
/* Diagnostics (unified-memory survey, placed_x.cpp): how buffer views, constant buffers and page
   remaps would fare if host buffers aliased title memory. `kind`: 0 raw, 1 structured, 2 typed,
   3 element size unknown. `title_va` is where the view's resource starts in title memory. */
void bx_xbox_survey_buffer_view(uint64_t title_va, UINT element_bytes, int kind);
void bx_xbox_survey_resource_view(ID3D12Resource* host, UINT element_bytes, int kind);
void bx_xbox_survey_cbv(uint64_t title_va, bool at_use);
void bx_xbox_survey_remap(uint64_t page_va);

/* Logs a host call that failed (`host_call_failed`), so a refusal is never silent. */
void bx_xbox_log_host_failure(const char* iface, const char* method, HRESULT hr);

/* Fences with a title-visible value (fences.cpp). */
bool bx_xbox_fence_slot(uint64_t address, ID3D12Fence** host);
void bx_xbox_fence_forget(IUnknown* host);
D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE bx_xbox_fence_get_gpu_address_x(void* self);
HRESULT STDMETHODCALLTYPE bx_xbox_fence_signal(void* self, UINT64 value);
/* ID3D12Fence1::GetCreationFlags. The Xbox fence is hosted on ID3D12Fence, which every host has; the
   call goes to the host's ID3D12Fence1 when it has one, and is D3D12_FENCE_FLAG_NONE (logged once)
   when it has not. */
D3D12_FENCE_FLAGS STDMETHODCALLTYPE bx_xbox_fence_get_creation_flags(void* self);
/* ID3D12Heap1::GetProtectedResourceSession. The Xbox heap is hosted on ID3D12Heap, which every
   host has; the call goes to the host's ID3D12Heap1 when it has one. */
HRESULT STDMETHODCALLTYPE bx_xbox_heap_get_protected_resource_session(void* self, REFIID riid, void** session);
HRESULT STDMETHODCALLTYPE bx_xbox_queue_signal(void* self, ID3D12Fence* fence, UINT64 value);
HRESULT STDMETHODCALLTYPE bx_xbox_queue_wait(void* self, ID3D12Fence* fence, UINT64 value);
void STDMETHODCALLTYPE bx_xbox_list_wait64_x(void* self, D3D12_GPU_VIRTUAL_ADDRESS address, D3D12_COMPARISON_FUNC compare,
                                              UINT64 reference, UINT flags);
void STDMETHODCALLTYPE bx_xbox_list_wait32_x(void* self, D3D12_GPU_VIRTUAL_ADDRESS address, D3D12_COMPARISON_FUNC compare,
                                              UINT reference, UINT mask, UINT flags);

/* GPU value writes into title memory (gpu_writes.cpp). */
// Retain recorded objects through list reset/release and any in-flight submissions.
void bx_xbox_list_hold(ID3D12GraphicsCommandList* list, IUnknown* object);
void bx_xbox_gpu_writes_reset(IUnknown* host_list);
void STDMETHODCALLTYPE bx_xbox_list_write32_bop_x(void* self, D3D12_GPU_VIRTUAL_ADDRESS address, UINT value, UINT flush, UINT flags);
void STDMETHODCALLTYPE bx_xbox_list_write64_bop_x(void* self, D3D12_GPU_VIRTUAL_ADDRESS address, UINT64 value, UINT flush, UINT flags);
void STDMETHODCALLTYPE bx_xbox_list_write32_top_x(void* self, D3D12_GPU_VIRTUAL_ADDRESS address, UINT value, UINT flags);
void STDMETHODCALLTYPE bx_xbox_list_write64_top_x(void* self, D3D12_GPU_VIRTUAL_ADDRESS address, UINT64 value, UINT flags);
void STDMETHODCALLTYPE bx_xbox_queue_execute_command_lists(void* self, UINT count, ID3D12CommandList* const* lists);
void STDMETHODCALLTYPE bx_xbox_queue_execute_command_lists2_x(void* self, UINT count, ID3D12CommandList* const* lists,
                                                              UINT64 token, UINT flags);

/* Pipelines and the opt-in null-render mode (pipelines.cpp). */
bool bx_xbox_pipeline_is_null(ID3D12PipelineState* title);
void bx_xbox_pipeline_forget(IUnknown* host);
void bx_xbox_list_forget(IUnknown* host);
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_compute_pipeline_state(void* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,
                                                                       REFIID riid, void** ppv);
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_graphics_pipeline_state(void* self, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc,
                                                                        REFIID riid, void** ppv);
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_compute_pipeline_state_x(void* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,
                                                                         UINT extended_count, const void* extended,
                                                                         REFIID riid, void** ppv);
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_graphics_pipeline_state_x(void* self, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc,
                                                                          UINT extended_count, const void* extended,
                                                                          REFIID riid, void** ppv);
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_pipeline_state(void* self, const D3D12_PIPELINE_STATE_STREAM_DESC* desc,
                                                               REFIID riid, void** ppv);
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_command_signature(void* self, const D3D12_COMMAND_SIGNATURE_DESC* desc,
                                                                  ID3D12RootSignature* root, REFIID riid, void** ppv);
/* True when count aligned descriptors of the given stride fit in a title heap. */
bool bx_xbox_title_descriptors(uint64_t address, UINT count, UINT stride = 32);
/* The ring of host descriptors past the title's in the shader-visible CBV/SRV/UAV heap that holds
   title descriptor `address` (descriptor indexing, console_descriptors.cpp). */
struct BxDescriptorRing {
    ID3D12DescriptorHeap* heap;   // host heap, not referenced
    UINT title_count;             // descriptors the title sees
    UINT size;                    // descriptors in the ring, which starts at index title_count
    SIZE_T host_cpu;              // the host heap's start
    UINT64 host_gpu;
    UINT increment;
};
/* False when `address` is in no such heap or its heap has no ring. */
bool bx_xbox_descriptor_ring(uint64_t address, BxDescriptorRing* out);
/* descriptor_heaps.cpp: root buffers. An address in plain title memory gets a host buffer when
   translated console shaders are enabled; otherwise it is translated as before. */
void STDMETHODCALLTYPE bx_xbox_list_set_graphics_root_shader_resource_view(void* self, UINT param, D3D12_GPU_VIRTUAL_ADDRESS address);
void STDMETHODCALLTYPE bx_xbox_list_set_graphics_root_constant_buffer_view(void* self, UINT param, D3D12_GPU_VIRTUAL_ADDRESS address);
void STDMETHODCALLTYPE bx_xbox_list_set_compute_root_shader_resource_view(void* self, UINT param, D3D12_GPU_VIRTUAL_ADDRESS address);
void STDMETHODCALLTYPE bx_xbox_list_set_compute_root_constant_buffer_view(void* self, UINT param, D3D12_GPU_VIRTUAL_ADDRESS address);
/* descriptor_heaps.cpp: the bound heaps' descriptor counts are noted per list (#715), then bound.
   bx_xbox_list_heap_counts gives the CBV/SRV/UAV and sampler counts, 0 for a type not bound. */
void STDMETHODCALLTYPE bx_xbox_list_set_descriptor_heaps(void* self, UINT count, ID3D12DescriptorHeap* const* heaps);
void bx_xbox_list_heap_counts(ID3D12GraphicsCommandList* list, UINT counts[2]);
void bx_xbox_list_heaps_forget(ID3D12GraphicsCommandList* list);
/* pipelines.cpp: the table handle is noted for translated console draws, then bound. */
void STDMETHODCALLTYPE bx_xbox_list_set_graphics_root_descriptor_table(void* self, UINT param, D3D12_GPU_DESCRIPTOR_HANDLE base);
void STDMETHODCALLTYPE bx_xbox_list_set_compute_root_descriptor_table(void* self, UINT param, D3D12_GPU_DESCRIPTOR_HANDLE base);
/* pipelines.cpp: root signatures, widened for translated console shaders when those are enabled. */
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_root_signature(void* self, UINT node_mask, const void* blob, SIZE_T size,
                                                               REFIID riid, void** ppv);
HRESULT STDMETHODCALLTYPE bx_xbox_device_deserialize_graphics_pipeline_state_x(void* self, const void* state, REFIID riid,
                                                                                void** ppv);
HRESULT STDMETHODCALLTYPE bx_xbox_device_deserialize_compute_pipeline_state_x(void* self, const void* state, REFIID riid,
                                                                               void** ppv);
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_derived_graphics_pipeline_state_x(void* self, ID3D12PipelineState* source,
                                                                                   UINT count, const void* descs, REFIID riid,
                                                                                   void** ppv);
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_derived_compute_pipeline_state_x(void* self, ID3D12PipelineState* source,
                                                                                  UINT count, const void* descs, REFIID riid,
                                                                                  void** ppv);
void STDMETHODCALLTYPE bx_xbox_list_set_pipeline_state(void* self, ID3D12PipelineState* pso);
HRESULT STDMETHODCALLTYPE bx_xbox_list_reset(void* self, ID3D12CommandAllocator* allocator, ID3D12PipelineState* pso);
HRESULT STDMETHODCALLTYPE bx_xbox_list_reset_x(void* self, ID3D12CommandAllocator* allocator, ID3D12PipelineState* pso,
                                                UINT flags);
void STDMETHODCALLTYPE bx_xbox_list_sync_x(void* self, UINT sync_flags, UINT control_flags, D3D12_GPU_VIRTUAL_ADDRESS base,
                                           SIZE_T size);
void STDMETHODCALLTYPE bx_xbox_allocator_set_callback_x(void* self, void* callback, UINT64 context);
void* STDMETHODCALLTYPE bx_xbox_list_allocate_from_command_allocator_x(void* self, UINT size, UINT alignment);
HRESULT STDMETHODCALLTYPE bx_xbox_allocator_reset(void* self);
void STDMETHODCALLTYPE bx_xbox_list_draw_instanced(void* self, UINT vertices, UINT instances, UINT first_vertex,
                                                   UINT first_instance);
void STDMETHODCALLTYPE bx_xbox_list_draw_indexed_instanced(void* self, UINT indices, UINT instances, UINT first_index,
                                                           INT base_vertex, UINT first_instance);
void STDMETHODCALLTYPE bx_xbox_list_dispatch(void* self, UINT x, UINT y, UINT z);
void STDMETHODCALLTYPE bx_xbox_list_dispatch_x(void* self, UINT x, UINT y, UINT z, UINT flags);
/* DispatchMesh and DispatchMeshX (slot 100): a translated console mesh pipeline is bound first (#814). */
void STDMETHODCALLTYPE bx_xbox_list_dispatch_mesh(void* self, UINT x, UINT y, UINT z);
void STDMETHODCALLTYPE bx_xbox_list_dispatch_mesh_x(void* self, UINT groups_x, UINT64 flags, UINT64 indirect_args,
                                                    UINT64 payload);
void STDMETHODCALLTYPE bx_xbox_list_copy_resource_x(void* self, ID3D12Resource* dst, ID3D12Resource* src, UINT flags);
void STDMETHODCALLTYPE bx_xbox_list_execute_indirect(void* self, ID3D12CommandSignature* signature, UINT max_commands,
                                                     ID3D12Resource* arguments, UINT64 arguments_offset,
                                                     ID3D12Resource* count, UINT64 count_offset);

/* Map / Unmap: title memory for resources that have it (placed_x.cpp). */
HRESULT STDMETHODCALLTYPE bx_xbox_resource_map(void* self, UINT subresource, const D3D12_RANGE* read, void** data);
void STDMETHODCALLTYPE bx_xbox_resource_unmap(void* self, UINT subresource, const D3D12_RANGE* written);
void bx_xbox_sync_mapped_buffers();
HRESULT STDMETHODCALLTYPE bx_xbox_queue_present_x(void* self, UINT plane_count, const void* planes, const void* parameters);
HRESULT STDMETHODCALLTYPE bx_xbox_queue_copy_page_mappings_batch_x(void* self, UINT batch_count, const void* batches,
                                                                  D3D12_GPU_VIRTUAL_ADDRESS pool, UINT pool_pages,
                                                                  UINT flags);
HRESULT STDMETHODCALLTYPE bx_xbox_queue_copy_page_mappings_x(void* self, D3D12_GPU_VIRTUAL_ADDRESS destination,
                                                            UINT range_count, const void* ranges,
                                                            D3D12_GPU_VIRTUAL_ADDRESS pool, UINT pool_pages, UINT flags);
HRESULT STDMETHODCALLTYPE bx_xbox_queue_clear_page_mappings_x(void* self, D3D12_GPU_VIRTUAL_ADDRESS destination,
                                                             UINT page_count, UINT flags);

/* Page pools (placed_x.cpp). */
HRESULT STDMETHODCALLTYPE bx_xbox_device_register_page_pool_x(void* self, D3D12_GPU_VIRTUAL_ADDRESS address, UINT pages,
                                                              HANDLE* handle);
HRESULT STDMETHODCALLTYPE bx_xbox_device_unregister_page_pool_x(void* self, HANDLE handle);

/* Committed resources with title-visible memory (committed.cpp). */
// CreateCommittedResourceX takes D3D12XBOX_RESOURCE_DESC: the PC D3D12_RESOURCE_DESC followed by
// DccOptions, a struct of CompressionLevel and ColorTransform (authorized GDK header). DccOptions
// selects console colour compression, which the host does not have; it is logged and otherwise ignored.
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_committed_resource_x(void* self, const D3D12_HEAP_PROPERTIES* heap,
                                                                     D3D12_HEAP_FLAGS flags, const void* xbox_desc,
                                                                     D3D12_RESOURCE_STATES state,
                                                                     const D3D12_CLEAR_VALUE* clear, REFIID riid,
                                                                     void** ppv);
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_committed_resource(void* self, const D3D12_HEAP_PROPERTIES* heap,
                                                                   D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC* desc,
                                                                   D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear,
                                                                   REFIID riid, void** ppv);
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_committed_resource1(void* self, const D3D12_HEAP_PROPERTIES* heap,
                                                                    D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC* desc,
                                                                    D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear,
                                                                    ID3D12ProtectedResourceSession* session, REFIID riid,
                                                                    void** ppv);
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_committed_resource2(void* self, const D3D12_HEAP_PROPERTIES* heap,
                                                                    D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC1* desc,
                                                                    D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear,
                                                                    ID3D12ProtectedResourceSession* session, REFIID riid,
                                                                    void** ppv);
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_committed_resource3(void* self, const D3D12_HEAP_PROPERTIES* heap,
                                                                    D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC1* desc,
                                                                    D3D12_BARRIER_LAYOUT layout, const D3D12_CLEAR_VALUE* clear,
                                                                    ID3D12ProtectedResourceSession* session, UINT32 formats,
                                                                    DXGI_FORMAT* castable, REFIID riid, void** ppv);

/* Creates an unordered-access view on the host, or a null view (logged as unimplemented) when the
 * resource is a depth-stencil texture, which the host cannot give one (console_formats.cpp). A
 * nonzero `mark_handle` (the title's descriptor handle) also leaves the console marker of the view
 * as made on the host: its host resource and description, with a shared buffer's offset. */
void bx_xbox_create_host_uav(ID3D12Device* device, ID3D12Resource* host, ID3D12Resource* counter,
                             const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE host_dest,
                             const char* method, uint64_t mark_handle = 0);

/* Entry points that translate console-only formats and Xbox-only bits before the host call (console_formats.cpp). */
D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE bx_xbox_device_get_resource_allocation_info(void* self, UINT mask, UINT count,
                                                                                             const D3D12_RESOURCE_DESC* descs);
D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE bx_xbox_device_get_resource_allocation_info1(
    void* self, UINT mask, UINT count, const D3D12_RESOURCE_DESC* descs, D3D12_RESOURCE_ALLOCATION_INFO1* each);
D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE bx_xbox_device_get_resource_allocation_info2(
    void* self, UINT mask, UINT count, const D3D12_RESOURCE_DESC1* descs, D3D12_RESOURCE_ALLOCATION_INFO1* each);
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_placed_resource(void* self, ID3D12Heap* heap, UINT64 offset,
                                                                const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES state,
                                                                const D3D12_CLEAR_VALUE* clear, REFIID riid, void** ppv);
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_reserved_resource(void* self, const D3D12_RESOURCE_DESC* desc,
                                                                  D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear,
                                                                  REFIID riid, void** ppv);
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_command_queue(void* self, const D3D12_COMMAND_QUEUE_DESC* desc, REFIID riid,
                                                              void** ppv);
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_command_queue1(void* self, const D3D12_COMMAND_QUEUE_DESC* desc, REFIID creator,
                                                               REFIID riid, void** ppv);
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_heap(void* self, const D3D12_HEAP_DESC* desc, REFIID riid, void** ppv);
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_heap1(void* self, const D3D12_HEAP_DESC* desc, ID3D12ProtectedResourceSession* session,
                                                      REFIID riid, void** ppv);
void STDMETHODCALLTYPE bx_xbox_device_get_copyable_footprints(void* self, const D3D12_RESOURCE_DESC* desc, UINT first, UINT count,
                                                              UINT64 base, D3D12_PLACED_SUBRESOURCE_FOOTPRINT* layouts,
                                                              UINT* rows, UINT64* row_bytes, UINT64* total);
void STDMETHODCALLTYPE bx_xbox_device_get_copyable_footprints1(void* self, const D3D12_RESOURCE_DESC1* desc, UINT first, UINT count,
                                                               UINT64 base, D3D12_PLACED_SUBRESOURCE_FOOTPRINT* layouts,
                                                               UINT* rows, UINT64* row_bytes, UINT64* total);
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_placed_resource1(void* self, ID3D12Heap* heap, UINT64 offset,
                                                                 const D3D12_RESOURCE_DESC1* desc, D3D12_RESOURCE_STATES state,
                                                                 const D3D12_CLEAR_VALUE* clear, REFIID riid, void** ppv);
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_placed_resource2(void* self, ID3D12Heap* heap, UINT64 offset,
                                                                 const D3D12_RESOURCE_DESC1* desc, D3D12_BARRIER_LAYOUT layout,
                                                                 const D3D12_CLEAR_VALUE* clear, UINT32 formats,
                                                                 DXGI_FORMAT* castable, REFIID riid, void** ppv);
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_reserved_resource1(void* self, const D3D12_RESOURCE_DESC* desc,
                                                                   D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear,
                                                                   ID3D12ProtectedResourceSession* session, REFIID riid,
                                                                   void** ppv);
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_reserved_resource2(void* self, const D3D12_RESOURCE_DESC* desc,
                                                                   D3D12_BARRIER_LAYOUT layout, const D3D12_CLEAR_VALUE* clear,
                                                                   ID3D12ProtectedResourceSession* session, UINT32 formats,
                                                                   DXGI_FORMAT* castable, REFIID riid, void** ppv);
void STDMETHODCALLTYPE bx_xbox_device_create_shader_resource_view(void* self, ID3D12Resource* resource,
                                                                  const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                                                                  D3D12_CPU_DESCRIPTOR_HANDLE dest);
void STDMETHODCALLTYPE bx_xbox_device_create_unordered_access_view(void* self, ID3D12Resource* resource, ID3D12Resource* counter,
                                                                   const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                                                                   D3D12_CPU_DESCRIPTOR_HANDLE dest);
void STDMETHODCALLTYPE bx_xbox_device_create_render_target_view(void* self, ID3D12Resource* resource,
                                                                const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                                                                D3D12_CPU_DESCRIPTOR_HANDLE dest);
void STDMETHODCALLTYPE bx_xbox_device_create_depth_stencil_view(void* self, ID3D12Resource* resource,
                                                                const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                                                                D3D12_CPU_DESCRIPTOR_HANDLE dest);

/* Console rectangle lists (rect_list.cpp). */
void bx_xbox_rect_pipeline_created(ID3D12PipelineState* host, const D3D12_INPUT_ELEMENT_DESC* elements, UINT count);
D3D12_PRIMITIVE_TOPOLOGY bx_xbox_rect_note_topology(ID3D12GraphicsCommandList* list, D3D12_PRIMITIVE_TOPOLOGY topology);
void bx_xbox_rect_note_vertex_buffers(ID3D12GraphicsCommandList* list, UINT start, UINT count,
                                      const D3D12_VERTEX_BUFFER_VIEW* views);
void bx_xbox_rect_note_pipeline(ID3D12GraphicsCommandList* list, ID3D12PipelineState* host);
void bx_xbox_rect_list_reset(ID3D12GraphicsCommandList* list, ID3D12PipelineState* host);
void bx_xbox_rect_list_forget(ID3D12GraphicsCommandList* list);
bool bx_xbox_rect_list_bound(ID3D12GraphicsCommandList* list);
bool bx_xbox_draw_rect_list(ID3D12GraphicsCommandList* list, UINT vertices, UINT instances, UINT first_vertex,
                            UINT first_instance);
extern "C" void STDMETHODCALLTYPE bx_xbox_list_ia_set_primitive_topology(void* self, D3D12_PRIMITIVE_TOPOLOGY topology);

/* Descriptor heaps with title-visible storage (descriptor_heaps.cpp). */
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_descriptor_heap(void* self, const D3D12_DESCRIPTOR_HEAP_DESC* desc,
                                                                REFIID riid, void** ppv);
UINT STDMETHODCALLTYPE bx_xbox_device_get_descriptor_handle_increment_size(void* self, D3D12_DESCRIPTOR_HEAP_TYPE type);
D3D12_CPU_DESCRIPTOR_HANDLE STDMETHODCALLTYPE bx_xbox_heap_cpu_start(void* self);
D3D12_GPU_DESCRIPTOR_HANDLE STDMETHODCALLTYPE bx_xbox_heap_gpu_start(void* self);
/* The title's description of a heap: the host heap may hold descriptors past the title's (an array
   ring), which the title never sees. */
D3D12_DESCRIPTOR_HEAP_DESC* STDMETHODCALLTYPE bx_xbox_heap_get_desc(void* self, D3D12_DESCRIPTOR_HEAP_DESC* out);
void STDMETHODCALLTYPE bx_xbox_device_copy_descriptors_simple(void* self, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                                             D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type);
void STDMETHODCALLTYPE bx_xbox_device_create_constant_buffer_view(void* self, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc,
                                                                  D3D12_CPU_DESCRIPTOR_HANDLE dest);
void STDMETHODCALLTYPE bx_xbox_device_create_sampler(void* self, const D3D12_SAMPLER_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest);
/* `xbox_desc` is a D3D12XBOX_SAMPLER_DESC. */
void STDMETHODCALLTYPE bx_xbox_device_create_sampler_x(void* self, const void* xbox_desc, D3D12_CPU_DESCRIPTOR_HANDLE dest);
void STDMETHODCALLTYPE bx_xbox_device_copy_descriptors(void* self, UINT dest_ranges, const D3D12_CPU_DESCRIPTOR_HANDLE* dest_starts,
                                                       const UINT* dest_sizes, UINT src_ranges,
                                                       const D3D12_CPU_DESCRIPTOR_HANDLE* src_starts, const UINT* src_sizes,
                                                       D3D12_DESCRIPTOR_HEAP_TYPE type);
void STDMETHODCALLTYPE bx_xbox_list_om_set_render_targets(void* self, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs,
                                                          BOOL single_range, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv);
void STDMETHODCALLTYPE bx_xbox_list_ia_set_vertex_buffers(void* self, UINT start, UINT count,
                                                          const D3D12_VERTEX_BUFFER_VIEW* views);
void STDMETHODCALLTYPE bx_xbox_list_ia_set_index_buffer(void* self, const D3D12_INDEX_BUFFER_VIEW* view);

/* Resources at a title-chosen GPU address (placed_x.cpp): host shadow resources. */
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_placed_resource_x(void* self, D3D12_GPU_VIRTUAL_ADDRESS location,
                                                                  const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES state,
                                                                  const D3D12_CLEAR_VALUE* clear, REFIID riid, void** ppv);
HRESULT STDMETHODCALLTYPE bx_xbox_device_create_placed_resource_x1(void* self, D3D12_GPU_VIRTUAL_ADDRESS location,
                                                                   const D3D12_RESOURCE_DESC1* desc, UINT initial_layout,
                                                                   const D3D12_CLEAR_VALUE* clear, REFIID riid, void** ppv);
D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE bx_xbox_resource_get_gpu_virtual_address(void* self);
/* Xbox views of placed memory; `xbox_desc` is a D3D12XBOX_SHADER/UNORDERED_ACCESS_VIEW_DESC. */
void STDMETHODCALLTYPE bx_xbox_device_create_placed_raw_srv_x(void* self, const D3D12_RESOURCE_DESC* resource_desc,
                                                               const void* xbox_desc, D3D12_CPU_DESCRIPTOR_HANDLE dest);
void STDMETHODCALLTYPE bx_xbox_device_create_placed_raw_uav_x(void* self, const D3D12_RESOURCE_DESC* resource_desc,
                                                               const void* xbox_desc, D3D12_CPU_DESCRIPTOR_HANDLE dest);
void STDMETHODCALLTYPE bx_xbox_device_create_placed_srv_x(void* self, ID3D12Resource* resource, const void* xbox_desc,
                                                           D3D12_CPU_DESCRIPTOR_HANDLE dest);
void STDMETHODCALLTYPE bx_xbox_device_create_placed_uav_x(void* self, ID3D12Resource* resource, const void* xbox_desc,
                                                           D3D12_CPU_DESCRIPTOR_HANDLE dest);
/* Drops the shadow record of a destroyed resource. */
void bx_xbox_placed_forget(IUnknown* host);
/* gpu_writes.cpp, at each ExecuteCommandLists: counts submissions and releases implicit shadows
   retired long enough ago (placed_x.cpp). */
void bx_xbox_placed_note_submission();

/* Command-list slots whose structures carry interface pointers, unwrapped before the host call.
   The Xbox ResourceBarrier also returns the actions it took; 0 is returned. */
UINT STDMETHODCALLTYPE bx_xbox_list_resource_barrier(void* self, UINT count, const D3D12_RESOURCE_BARRIER* barriers);
void STDMETHODCALLTYPE bx_xbox_list_copy_buffer_region(void* self, ID3D12Resource* dst, UINT64 dst_offset,
                                                       ID3D12Resource* src, UINT64 src_offset, UINT64 bytes);
void STDMETHODCALLTYPE bx_xbox_list_copy_resource(void* self, ID3D12Resource* dst, ID3D12Resource* src);
void STDMETHODCALLTYPE bx_xbox_list_resolve_subresource(void* self, ID3D12Resource* dst, UINT dst_sub, ID3D12Resource* src,
                                                        UINT src_sub, DXGI_FORMAT format);
void STDMETHODCALLTYPE bx_xbox_list_copy_texture_region(void* self, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x,
                                                        UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* src,
                                                        const D3D12_BOX* box);
void STDMETHODCALLTYPE bx_xbox_list_copy_texture_region_x(void* self, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x,
                                                          UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* src,
                                                          const D3D12_BOX* box, UINT flags);
/* The buffer side of a texture copy (a placed footprint), resolved with bx_xbox_resolve_buffer;
   `other` is the copy's other resource. False when it cannot be resolved (logged; skip the copy). */
bool bx_xbox_resolve_footprint(D3D12_TEXTURE_COPY_LOCATION& location, ID3D12Resource* other);
/* PC methods that name a buffer with an offset (unified_operands.cpp): forwarded with the buffer
   resolved by bx_xbox_resolve_buffer at recording time, so a remapped title buffer is used where
   its pages are now. */
void STDMETHODCALLTYPE bx_xbox_list_resolve_query_data(void* self, ID3D12QueryHeap* heap, D3D12_QUERY_TYPE type, UINT start,
                                                       UINT count, ID3D12Resource* dst, UINT64 dst_offset);
void STDMETHODCALLTYPE bx_xbox_list_set_predication(void* self, ID3D12Resource* buffer, UINT64 offset,
                                                    D3D12_PREDICATION_OP op);
void STDMETHODCALLTYPE bx_xbox_list_atomic_copy_buffer_uint(void* self, ID3D12Resource* dst, UINT64 dst_offset,
                                                            ID3D12Resource* src, UINT64 src_offset, UINT dependents,
                                                            ID3D12Resource* const* dependent_resources,
                                                            const D3D12_SUBRESOURCE_RANGE_UINT64* dependent_ranges);
void STDMETHODCALLTYPE bx_xbox_list_atomic_copy_buffer_uint64(void* self, ID3D12Resource* dst, UINT64 dst_offset,
                                                              ID3D12Resource* src, UINT64 src_offset, UINT dependents,
                                                              ID3D12Resource* const* dependent_resources,
                                                              const D3D12_SUBRESOURCE_RANGE_UINT64* dependent_ranges);

/* The same unwrap as ResourceBarrier, for structures a plain forward would pass through.
   Interface pointers become the hosted object, descriptor handles and GPU addresses are
   translated. CreateStateObject is not here: its subobject payloads are untyped. */
void STDMETHODCALLTYPE bx_xbox_list_barrier(void* self, UINT32 count, const D3D12_BARRIER_GROUP* groups);
void STDMETHODCALLTYPE bx_xbox_list_begin_render_pass(void* self, UINT count,
                                                      const D3D12_RENDER_PASS_RENDER_TARGET_DESC* render_targets,
                                                      const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* depth_stencil,
                                                      D3D12_RENDER_PASS_FLAGS flags);
void STDMETHODCALLTYPE bx_xbox_list_dispatch_rays(void* self, const D3D12_DISPATCH_RAYS_DESC* desc);
void STDMETHODCALLTYPE bx_xbox_list_build_raytracing_acceleration_structure(
    void* self, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC* desc, UINT post_count,
    const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC* post);
void STDMETHODCALLTYPE bx_xbox_list_emit_raytracing_postbuild_info(
    void* self, const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC* desc, UINT source_count,
    const D3D12_GPU_VIRTUAL_ADDRESS* sources);
void STDMETHODCALLTYPE bx_xbox_list_write_buffer_immediate(void* self, UINT count,
                                                           const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER* params,
                                                           const D3D12_WRITEBUFFERIMMEDIATE_MODE* modes);
void STDMETHODCALLTYPE bx_xbox_list_so_set_targets(void* self, UINT start, UINT count,
                                                   const D3D12_STREAM_OUTPUT_BUFFER_VIEW* views);
}

#include "xbox_tables_generated.h"

#endif
