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

/* Render-target bookkeeping, so translated pipelines are created with the bound formats. */
void bx_console_rtv_created(SIZE_T host_cpu, DXGI_FORMAT format);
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
