#pragma once
/* Console texture layouts through the GDK's own XG library.
 *
 * Console textures are laid out in tiled swizzle modes (D3D12XBOX_TEXTURE_LAYOUT / XG_TEXTURE_LAYOUT,
 * 0x100 | XG_SWIZZLE_MODE). A title sizes its loads and placements from those layouts, so a
 * linear answer makes it read less than the tiled data it stored. The layouts are computed by
 * Microsoft's xg_xs.dll from the collaborator's own GDK, staged by `bx-cli run` in place of
 * BetterXen's xg_xs shim (which exports only the two functions titles import). Nothing from the
 * GDK is shipped. Without it these helpers report that no console layout is available.
 */
#include <windows.h>
#include <d3d12.h>
#include <cstdint>

/* True when Microsoft's XG library is the loaded xg_xs.dll (it exports XGComputeTexture2DLayout). */
bool bx_gdk_xg_available();

/* A console texture layout (Layout >= 0x100) that the GDK's XG can describe. */
bool bx_is_console_texture_layout(const D3D12_RESOURCE_DESC& desc);

/* A texture whose Layout is D3D12_TEXTURE_LAYOUT_UNKNOWN. On the console that selects the default
   tiling mode (GDK documentation of XG_RESOURCE_DESC::Layout), which XG computes when given the
   same value, so its size is the tiled one, not the host's. */
bool bx_is_console_default_texture(const D3D12_RESOURCE_DESC& desc);

/* Size and base alignment of `desc` in its console layout: an explicit one, or the default tiling
   for a texture with Layout UNKNOWN. False when XG is not available or refuses the description;
   `size` and `alignment` are then untouched. */
bool bx_gdk_xg_layout_size(const D3D12_RESOURCE_DESC& desc, uint64_t* size, uint64_t* alignment);

/* Untiles every subresource of a texture laid out as `desc` (a console layout) from title memory at
   `tiled` into CPU memory at `base`, subresource i at footprints[i] (D3D12 placed-footprint form,
   as GetCopyableFootprints gives them for the host texture), through XG's CopyFromSubresource.
   *subresources is the number untiled. E_NOTIMPL when XG is not available or the format has no
   known element size; the caller checks that the XG size of `desc` is readable at `tiled`. */
HRESULT bx_gdk_xg_detile(const D3D12_RESOURCE_DESC& desc, const void* tiled, uint8_t* base,
                         const D3D12_PLACED_SUBRESOURCE_FOOTPRINT* footprints, const UINT* rows, UINT count, UINT* subresources);

/* XG texture computers created so far (each layout query or untiling creates one). */
uint64_t bx_gdk_xg_computers_created();

/* Bytes per element (a texel, or a 4x4 block of a BC format) of the formats textures are copied
   for, or 0. *block is set for BC formats. */
UINT bx_texture_element_bytes(DXGI_FORMAT format, bool* block);

/* Enables XG's internal lock (XGEnableExclusiveLocking) before any texture computer is created,
   so the title's threads and the shim can both create computers. Called at device creation. */
extern "C" void bx_gdk_xg_enable_locking();
