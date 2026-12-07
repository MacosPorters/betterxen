#pragma once
/*
 * Console graphics pipelines translated at first draw (#720). See console_pipelines.cpp.
 */
#include <windows.h>
#include <d3d12.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

/* HLSL to DXIL with the GDK's PC dxcompiler.dll (entry `main`, vs_6_0 or ps_6_0), through the same
   disk cache as translated shaders. False with the reason in `why` when there is no compiler or it
   refuses the source. */
bool bx_console_compile_hlsl(const char* source, bool pixel, std::vector<uint8_t>& out, std::string& why);

/* True when BX_CONSOLE_SHADERS=1 (opt-in while the draw path is being completed). */
bool bx_console_shaders_enabled();

/* CreateRootSignature on the host device. With console shaders enabled the root signature is
   widened with the register spaces translated shaders use; if the host refuses the widened form,
   the title's own is created and that is logged. `*ppv` is the host object (not wrapped). */
HRESULT bx_console_create_root_signature(ID3D12Device* device, UINT node_mask, const void* blob, SIZE_T size, REFIID riid,
                                         void** ppv);

/* A pipeline the shader gate refused, kept to be translated when it is first drawn or dispatched. */
struct BxConsolePipeline;

/* `stream` is the host form of the title's stream (root signature unwrapped, topology type
   converted) with the title's shader stages still in it. Returns nullptr when console shaders
   are disabled or the pipeline is neither a plain vertex/pixel pair, a mesh/pixel pair (#814),
   nor a compute pipeline. A mesh/pixel pair is drawn like a vertex/pixel pair, by DispatchMesh. */
std::shared_ptr<BxConsolePipeline> bx_console_pipeline_create(ID3D12Device* device, const std::vector<uint8_t>& stream,
                                                              const std::vector<size_t>& stage_offsets,
                                                              const std::vector<const char*>& stage_names, size_t root_offset);

/* A refused compute pipeline (`CreateComputePipelineState` / `CreateComputePipelineStateX`).
   `host_root` is the unwrapped host root signature, `cs` the title's original console CS bytes. */
std::shared_ptr<BxConsolePipeline> bx_console_compute_pipeline_create(ID3D12Device* device, ID3D12RootSignature* host_root,
                                                                      const D3D12_SHADER_BYTECODE& cs);

/* True when `pipeline` is a compute pipeline (as opposed to a vertex/pixel graphics pair). */
bool bx_console_pipeline_is_compute(const BxConsolePipeline* pipeline);

/* Sanitizes rasterizer fields a console title may assume are always supported (conservative
   rasterization, unsupported forced sample counts) against the host device's reported support. */
void bx_host_rasterizer(ID3D12Device* device, D3D12_RASTERIZER_DESC& rasterizer, const char* where);

/* The host pipeline for a draw on `list` with its bound render targets: translated, compiled and
   created on first use. nullptr when the pipeline cannot be translated or created (logged); the
   draw is then skipped by the caller. */
ID3D12PipelineState* bx_console_pipeline_for_draw(BxConsolePipeline* pipeline, ID3D12GraphicsCommandList* list);

/* The host compute pipeline for a dispatch: translated, compiled (`cs_6_0`), and created on first
   use. When non-null, `*out_numthreads` receives `[numthreads(x,y,z)]` for `DispatchX`. */
ID3D12PipelineState* bx_console_pipeline_for_dispatch(BxConsolePipeline* pipeline, std::array<UINT, 3>* out_numthreads);

/* Render-target bookkeeping (host handles), so a host pipeline matches the bound formats. */
void bx_console_rtv_created(SIZE_T host_cpu, DXGI_FORMAT format);
void bx_console_dsv_created(SIZE_T host_cpu, DXGI_FORMAT format);
void bx_console_list_targets(ID3D12GraphicsCommandList* list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* host_rtvs,
                             BOOL single_range, const D3D12_CPU_DESCRIPTOR_HANDLE* host_dsv);
void bx_console_list_forget(ID3D12GraphicsCommandList* list);

/* A descriptor-table entry a translated pipeline's shaders read or write (a `USE` line of its layout). */
enum class BxConsoleUseKind : uint8_t { Cb = 0, Tex = 1, UavBuf = 2, UavTex = 3, Sampler = 4 };
struct BxConsoleUse {
    BxConsoleUseKind kind;
    UINT param;     // root parameter of the table
    UINT entry;     // index in the table
};
/* What a translated pipeline reads, once it has been translated; false before that. */
bool bx_console_pipeline_info(BxConsolePipeline* pipeline, ID3D12Device** device, const BxConsoleUse** uses, size_t* count,
                              const char** key);

/* The typed buffers a translated pipeline reads (#822), in format-code slot order (`entry`, `param`;
   `kind` is unused), and the host root parameter of its format-code constants. False before the
   pipeline is translated. */
bool bx_console_pipeline_formats(BxConsolePipeline* pipeline, const BxConsoleUse** formats, size_t* count, UINT* param);

/* The host root parameter of the bound heaps' descriptor counts (resource, sampler) a translated
   pipeline that indexes the heaps directly reads (#715), or UINT_MAX: none, or not translated yet. */
UINT bx_console_pipeline_heap_param(BxConsolePipeline* pipeline);

/* A table a translated pipeline reads at computed entries (descriptor indexing: `USE TEXARR <root
   parameter> <dim>` and `USE BUFARR <root parameter>` lines). Each draw or dispatch reads it through
   an array slice of `span` + 1 host entries (console_descriptors.cpp), bound to root parameter
   `host_param`, which widen() appended for the table. */
inline constexpr UINT kBxSliceStride = 4;
inline constexpr UINT kBxSliceMeta = 1;
inline constexpr UINT kBxSlice2d = 2;
inline constexpr UINT kBxSliceBuffer = 3;
inline constexpr UINT kBxSlice1d = 4;
inline constexpr UINT kBxSlice2dArray = 5;
struct BxConsoleArray {
    UINT param;        // the title's root parameter of the table
    UINT span;         // entries of the table the slice holds (at most kArrayEntries)
    UINT host_param;   // the host root parameter of the slice
    uint32_t texture_dims;  // bits indexed by the MIMG dimension field
    bool buffers;      // read as buffers
};
/* The tables a translated pipeline reads at computed entries. False before the pipeline is ready. */
bool bx_console_pipeline_arrays(BxConsolePipeline* pipeline, const BxConsoleArray** arrays, size_t* count);
/* Host descriptors a shader-visible CBV/SRV/UAV heap gets past the title's, for array slices: 0 when
   console shaders or descriptor indexing (BX_TEXTURE_ARRAYS=0) are off. */
UINT bx_console_array_ring_size();
/* The heap with this host object is being released: its array slices are forgotten. */
void bx_console_forget_array_ring(const void* host_heap);

/* console_descriptors.cpp: descriptors the title copies itself. `title_handle` is the title's
   descriptor handle (an address in its descriptor memory). */
void bx_console_mark_cbv(uint64_t title_handle, uint64_t title_va, const D3D12_CONSTANT_BUFFER_VIEW_DESC& host_desc);
/* As bx_console_mark_cbv, for a constant view whose host fallback lies in `owner`, a resource the
   shim may release early (bx_console_forget_resource). `typed`: the buffer view the title made, when
   the constant view stands for one (its format is what typed buffer loads unpack, #822). `bytes`: the
   buffer view's size, which may exceed the constant view's 64 KiB (array slices read all of it). */
void bx_console_mark_cbv_of(uint64_t title_handle, uint64_t title_va, const D3D12_CONSTANT_BUFFER_VIEW_DESC& host_desc,
                            ID3D12Resource* owner, const D3D12_SHADER_RESOURCE_VIEW_DESC* typed = nullptr, uint64_t bytes = 0);
void bx_console_mark_srv(uint64_t title_handle, ID3D12Resource* host, const D3D12_SHADER_RESOURCE_VIEW_DESC* host_desc);
/* `host` null with a description marks a null view, resolved as one: the view the host was given
   instead of one it cannot make (an unordered-access view of a depth-stencil texture). */
void bx_console_mark_uav(uint64_t title_handle, ID3D12Resource* host, ID3D12Resource* counter,
                         const D3D12_UNORDERED_ACCESS_VIEW_DESC* host_desc);
/* The shim is releasing `resource` (placed_x.cpp, implicit shadows): views marked with it stop
   referencing it. A marker of such a view resolves to a null view from then on. */
void bx_console_forget_resource(ID3D12Resource* resource);
/* Direct3D copied `count` descriptors between title handles: the title-side bytes follow. */
void bx_console_mark_sampler(uint64_t title_handle, const D3D12_SAMPLER_DESC& host_desc);
/* Drops what is known about the host sampler slots of a released descriptor heap. */
void bx_console_forget_sampler_slots(uint64_t base, uint64_t bytes);
void bx_console_copy_title(uint64_t dest, uint64_t src, UINT count, UINT stride);
void bx_console_note_table(ID3D12GraphicsCommandList* list, UINT param, uint64_t title_handle);
void bx_console_note_compute_table(ID3D12GraphicsCommandList* list, UINT param, uint64_t title_handle);
void bx_console_record_draw(ID3D12GraphicsCommandList* list, const std::shared_ptr<BxConsolePipeline>& pipeline);
void bx_console_record_dispatch(ID3D12GraphicsCommandList* list, const std::shared_ptr<BxConsolePipeline>& pipeline);
/* False when a table entry the translated compute pipeline uses holds no view of the kind its
   shader declares at the time of the dispatch: the dispatch is then skipped (logged) rather than
   run on a binding the host leaves undefined. */
bool bx_console_dispatch_bound(ID3D12GraphicsCommandList* list, const std::shared_ptr<BxConsolePipeline>& pipeline);
/* At a translated draw (`compute` false) or dispatch: writes the format code of each typed buffer the
   pipeline reads (#822) to its root constants on `list`, from the views in the tables bound now. A
   view whose format typed loads do not translate gets code 0 (raw dwords) and is logged once per
   format. */
void bx_console_set_buffer_formats(ID3D12GraphicsCommandList* list, const std::shared_ptr<BxConsolePipeline>& pipeline,
                                   bool compute);
void bx_console_descriptors_reset(ID3D12GraphicsCommandList* list);
/* Before `queue` executes `host_lists`: writes the views their translated draws/dispatches use. Texture
   contents copied for those views are uploaded by a list of the shim's own, executed on `queue`
   first. */
void bx_console_submit(ID3D12CommandQueue* queue, ID3D12CommandList* const* host_lists, UINT count);
/* The lists of the submission bx_console_submit prepared were all given to the host queue: the upload
   ring's copies for it are fenced from here. Call on every path after bx_console_submit. */
void bx_console_submitted(ID3D12CommandQueue* queue);
