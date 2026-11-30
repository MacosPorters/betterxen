#pragma once
/*
 * Experimental translation of deserialized console pipelines (raw RDNA 2 code) for the first
 * frames of a project-authorized target build. See console_translate.cpp.
 */
#include <windows.h>
#include <d3d12.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

/* Records a created root signature's serialized form (host object -> description). */
void bx_console_root_signature_created(ID3D12RootSignature* host, const void* blob, size_t size);

/* The 1.1-converted description of a recorded root signature, or nullptr. */
const D3D12_ROOT_SIGNATURE_DESC1* bx_console_root_signature_desc(ID3D12RootSignature* host);

/* Writes a compact description of a recorded root signature. */
void bx_console_describe_root_signature(ID3D12RootSignature* host, char* out, size_t room);

/* True when BX_CONSOLE_SHADER_CACHE names a folder of translated shaders (opt-in). */
bool bx_console_translation_enabled();

/* With translation enabled: a serialized root signature widened with the translator's register
   space (overlapping CBV/SRV ranges per descriptor table, one static sampler). The caller
   creates the host root signature from it and falls back to the original on failure. */
ID3DBlob* bx_console_widen_root_signature(const void* blob, size_t size);

/* A console graphics pipeline whose stages have translated shaders in the cache. */
struct BxTranslated;

/* Looks the VS/PS pair up in the cache; nullptr when either is missing. */
std::shared_ptr<BxTranslated> bx_console_translate_graphics(ID3D12Device* device, ID3D12RootSignature* host_root,
                                                            const void* vs, size_t vs_size, const void* ps,
                                                            size_t ps_size);

/* True when the translated vertex shader takes its attributes from the pipeline's own input
   layout (the console vertex-fetch call); the host pipeline is then built from the title's
   stream, and bx_console_set_pipeline hands it over (the reference is taken). */
bool bx_console_uses_stream_layout(const BxTranslated* translated);
const void* bx_console_shader(const BxTranslated* translated, bool pixel, size_t* size);
void bx_console_set_pipeline(BxTranslated* translated, ID3D12PipelineState* host);
/* Hands over the title's stream (shaders already substituted) and its input elements; host
   pipelines are then created from it per bound target formats. Offsets are payload offsets of
   the input layout, render-target formats, depth format and topology type (SIZE_MAX: absent). */
void bx_console_set_stream(BxTranslated* translated, std::vector<uint8_t>&& stream,
                           std::vector<D3D12_INPUT_ELEMENT_DESC>&& elements, size_t layout_at, size_t rt_at, size_t ds_at,
                           size_t topology_at);
void bx_console_note_ib(ID3D12GraphicsCommandList* list, const D3D12_INDEX_BUFFER_VIEW* view);
/* The title set a viewport (true) or scissor rectangle (false) on this list since its reset. */
void bx_console_note_raster(ID3D12GraphicsCommandList* list, bool viewport);
void bx_console_note_viewport(ID3D12GraphicsCommandList* list, UINT count, const D3D12_VIEWPORT* viewports);
void bx_console_note_scissor(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RECT* rects);
void bx_console_note_topology(ID3D12GraphicsCommandList* list, D3D12_PRIMITIVE_TOPOLOGY topology);
/* Diagnostic: logs the state a translated draw runs with (first few per pipeline). */
void bx_console_draw_state(const char* key, ID3D12GraphicsCommandList* list, UINT count, UINT instances, UINT start, INT base,
                           bool indexed);
void bx_console_stream_state(const char* key, const char* text);
/* A non-indexed draw on a list whose topology is the console rectangle list: draws each
   rectangle as a four-vertex triangle strip built from the title's three vertices. True when the
   draw was handled (the caller then skips its own draw). */
bool bx_console_draw_rect_list(BxTranslated* translated, ID3D12GraphicsCommandList* list, UINT vertices, UINT instances,
                               UINT first_vertex, UINT first_instance);
/* Diagnostic: the distinct render targets translated draws went into (at most `max`). */
int bx_console_debug_targets(ID3D12Resource** out, int max);

/* placed_x.cpp: makes sure [va, va + size) of plain title memory has a host buffer behind it. */
/* Writes a sampled console texture from title memory; returns the resource to view (a detiled
   copy for tiled textures, otherwise `host`). */
extern "C" ID3D12Resource* bx_xbox_upload_linear_texture(ID3D12Resource* host);
extern "C" bool bx_xbox_back_title_buffer(ID3D12Device* device, uint64_t va, uint64_t size);

/* Render-target bookkeeping, so translated pipelines are created with the bound formats. */
void bx_console_rtv_created(SIZE_T host_cpu, DXGI_FORMAT format, ID3D12Resource* resource = nullptr);
void bx_console_dsv_created(SIZE_T host_cpu, DXGI_FORMAT format);
void bx_console_list_set_render_targets(ID3D12GraphicsCommandList* list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs,
                                        BOOL single_range, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv);

/* Draw-time evidence (BX_PSO_PROFILE=1, local only). Handles are title descriptor addresses. */
void bx_console_note_cbv(uint64_t title_handle, uint64_t va, UINT size);
void bx_console_note_srv(uint64_t title_handle, ID3D12Resource* host, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc);
void bx_console_note_table(ID3D12GraphicsCommandList* list, UINT param, uint64_t title_handle);
void bx_console_note_vb(ID3D12GraphicsCommandList* list, UINT start, UINT count, const D3D12_VERTEX_BUFFER_VIEW* views);
void bx_console_evidence(const char* key, ID3D12GraphicsCommandList* list, UINT vertices);
const char* bx_console_key(const BxTranslated* translated);

/* Inline console descriptors: draws are recorded per list and decoded when it is submitted. */
void bx_console_list_reset(ID3D12GraphicsCommandList* list);
void bx_console_record_draw(const std::shared_ptr<BxTranslated>& translated, ID3D12GraphicsCommandList* list);
void bx_console_submit(ID3D12CommandList* const* lists, UINT count);

/* Descriptor markers in title memory (see console_translate.cpp, part 5). */
void bx_console_mark_cbv(uint64_t dest, const D3D12_CONSTANT_BUFFER_VIEW_DESC& host_desc, uint64_t title_va);
void bx_console_mark_srv(uint64_t dest, ID3D12Resource* host, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                         uint64_t title_va = 0, uint64_t title_size = 0);
void bx_console_copy_title(uint64_t dest, uint64_t src, UINT count);

/* placed_x.cpp: copies a title-memory range to the host shadow its address resolves to. */
extern "C" bool bx_xbox_sync_title_range(uint64_t title_va, uint64_t size);
extern "C" uint64_t bx_xbox_shadow_title_va(ID3D12Resource* host);

void bx_console_note_root_srv(ID3D12GraphicsCommandList* list, UINT param, uint64_t title_va);

/* Binds a translated pipeline to a host list before a draw; false when it cannot be created. */
bool bx_console_apply(BxTranslated* translated, ID3D12GraphicsCommandList* list);
