#ifndef BETTERXEN_BX_SHADER_BRIDGE_H
#define BETTERXEN_BX_SHADER_BRIDGE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * C ABI contract between Track C (d3d12_xs.dll) and Track D (shader-transpiler).
 * Used at Create*PipelineState / CreateStateObject time to inspect shader blobs
 * (DXBC+DXIL vs DXBC+ACCC/FSPX RDNA2 ISA) and translate console-compiled shaders
 * into DXIL the host Direct3D 12 layer can consume (or report unsupported forms cleanly).
 */

typedef enum bx_shader_kind {
    BX_SHADER_UNKNOWN       = 0,
    BX_SHADER_DXBC_DXIL     = 1, /* Standard DXIL inside DXBC container (fast path to the host) */
    BX_SHADER_DXBC_LEGACY   = 2, /* Legacy SM5 SHDR/SHEX inside DXBC */
    BX_SHADER_DXBC_ACCC     = 3, /* Console-compiled AMD RDNA2 (ACCC / FSPX) without DXIL */
    BX_SHADER_DXBC_DUAL     = 4  /* Contains both DXIL and ACCC chunks */
} bx_shader_kind_t;

typedef enum bx_shader_stage {
    BX_STAGE_UNKNOWN = 0,
    BX_STAGE_PIXEL   = 1,
    BX_STAGE_VERTEX  = 2,
    BX_STAGE_GEOM    = 3,
    BX_STAGE_HULL    = 4,
    BX_STAGE_DOMAIN  = 5,
    BX_STAGE_COMPUTE = 6,
    BX_STAGE_LIBRARY = 7,
    BX_STAGE_MESH    = 8,
    BX_STAGE_AMP     = 9
} bx_shader_stage_t;

typedef struct bx_shader_inspection {
    bx_shader_kind_t kind;
    bx_shader_stage_t stage;
    uint32_t shader_model_major;
    uint32_t shader_model_minor;
    uint32_t container_size;
    uint32_t dxil_chunk_size;
    uint32_t accc_chunk_size;
    uint32_t has_root_signature;
    uint8_t  digest_hash[16]; /* DXBC header digest or SHA-like key for caching */
} bx_shader_inspection_t;

typedef enum bx_shader_status {
    BX_SHADER_OK               = 0,
    BX_SHADER_ERR_INVALID_BLOB = 1,
    BX_SHADER_ERR_UNSUPPORTED  = 2,
    BX_SHADER_ERR_TRANSLATE    = 3,
    BX_SHADER_ERR_OOM          = 4
} bx_shader_status_t;

/* Inspect a raw shader bytecode blob without allocating. */
bx_shader_status_t bx_shader_inspect(
    const uint8_t* bytes,
    size_t len,
    bx_shader_inspection_t* out_info
);

/*
 * Convert an incoming console shader blob into a DXBC/DXIL blob the host can consume.
 * On BX_SHADER_OK, caller must free `*out_bytes` with `bx_shader_free_buffer`.
 */
bx_shader_status_t bx_shader_prepare_for_host(
    const uint8_t* in_bytes,
    size_t in_len,
    uint8_t** out_bytes,
    size_t* out_len
);

void bx_shader_free_buffer(uint8_t* ptr, size_t len);

/*
 * Translation of a console graphics pipeline's vertex and pixel shader to HLSL (#720).
 *
 * The inputs are the two stages as the title hands them to a pipeline: RDNA 2 code in the
 * console's shader container, or the bare code. d3d12_xs calls this when such a pipeline is
 * first drawn and compiles the HLSL with a DXC library (entry point `main`, profiles `vs_6_0`
 * and `ps_6_0`). The two keys identify the pair, in logs and wherever a caller wants a name for
 * it (`<vs_key>_<ps_key>`, 16 lower-case hex digits each). How compiled shaders are cached is the
 * caller's business: d3d12_xs names them by a hash of the HLSL, so that a change of the
 * translator can never reuse an old result.
 *
 * All text is UTF-8 without a terminator. A buffer that is not NULL belongs to the caller, who
 * frees it with bx_shader_free_buffer(ptr, len); bx_shader_free_pair_translation frees all of
 * them and clears the structure.
 */
typedef struct bx_shader_pair_translation {
    /* 64-bit FNV-1a (offset basis 0xcbf29ce484222325, prime 0x100000001b3) of each input, as
       passed. Set whenever both inputs are readable, also when translation is refused. */
    uint64_t vs_key;
    uint64_t ps_key;
    /* On BX_SHADER_OK: the two HLSL sources. */
    uint8_t* vs_hlsl;
    size_t   vs_hlsl_len;
    uint8_t* ps_hlsl;
    size_t   ps_hlsl_len;
    /*
     * On BX_SHADER_OK: what the host pipeline needs, one line each, '\n' after every line:
     *   FETCH <n>                           the vertex shader reads its n attributes through the
     *                                       console vertex-fetch call; the host input layout is
     *                                       the pipeline's own, with semantics ATTR0..ATTR<n-1>
     *   ATTR <semantic index> <DXGI_FORMAT> <slot> <byte offset>
     *                                       an input element (semantic name ATTR) the vertex
     *                                       shader loads itself from vertex buffer <slot>
     *   USE CB <entry>                      a constant buffer: entry <entry> of root parameter
     *   USE CB <root parameter> <entry>     0's descriptor table (two numbers: of that root
     *   USE TEX <entry>                     parameter's), declared as register b<entry> or
     *   USE TEX <root parameter> <entry>    t<entry> in space 100 + <root parameter>
     * Unknown lines must be ignored by the caller, so lines can be added.
     */
    uint8_t* layout;
    size_t   layout_len;
    /* On BX_SHADER_ERR_UNSUPPORTED: one line saying what the translator does not model yet. */
    uint8_t* reason;
    size_t   reason_len;
} bx_shader_pair_translation_t;

/*
 * BX_SHADER_OK: translated. BX_SHADER_ERR_UNSUPPORTED: an input uses something not modelled
 * (`reason` says what); the pipeline then stays untranslated. BX_SHADER_ERR_INVALID_BLOB: a NULL
 * or empty input, a NULL `out`, or an input in a `DXBC` container that holds no console code.
 * Bare code has no magic to check: bytes that are not shader code are decoded as code and come
 * back BX_SHADER_ERR_UNSUPPORTED (an unknown or unmodelled instruction), not invalid.
 * BX_SHADER_ERR_TRANSLATE: an internal failure. `*out` is cleared first in every case.
 * Thread-safe; holds no state between calls.
 */
bx_shader_status_t bx_shader_translate_pair(
    const uint8_t* vs_bytes,
    size_t vs_len,
    const uint8_t* ps_bytes,
    size_t ps_len,
    bx_shader_pair_translation_t* out
);

void bx_shader_free_pair_translation(bx_shader_pair_translation_t* translation);

/*
 * The same translation, given the layout of the pipeline's root signature (#715).
 *
 * A console shader receives its root arguments as packed 32-bit values in root-parameter order:
 * a descriptor-table parameter is one value (a 32-bit table pointer), a root CBV, SRV or UAV two
 * (a 64-bit address, low half first), a constants parameter one per constant. Value d is in
 * user-data register s(8 + d) of a vertex or pixel shader, or, when the root signature has
 * D3D12XBOX_ROOT_SIGNATURE_FLAG_FORCE_MEMORY_BASED_ABI, at byte 4 * d of root data the shader
 * reads from memory (docs/research/console-shader-abi.md). Which parameter a shader reads
 * therefore depends on the parameters before it, and bx_shader_translate_pair, which is not told
 * them, treats every parameter as a table.
 *
 * With a layout:
 *   - a descriptor table is translated as before: entry k of root parameter i is register k of
 *     space 100 + i, and is named in a `USE CB` / `USE TEX` layout line;
 *   - a root CBV, SRV or UAV is declared at the title's own register and space, as given here
 *     (b, t or u), so the root signature needs no change for it;
 *   - a constants parameter is declared as a constant buffer at its own register and space;
 *   - each root parameter of the last two kinds that a shader reads adds one layout line,
 *     `USE ROOT <root parameter>`.
 */
typedef struct bx_shader_root_parameter {
    uint32_t type;              /* D3D12_ROOT_PARAMETER_TYPE: 0 table, 1 constants, 2 CBV, 3 SRV, 4 UAV */
    uint32_t num_32bit_values;  /* constants: how many; otherwise 0 */
    uint32_t shader_register;   /* constants and root descriptors: the register; tables: 0 */
    uint32_t register_space;    /* constants and root descriptors: the space; tables: 0 */
} bx_shader_root_parameter_t;

typedef struct bx_shader_root_layout {
    const bx_shader_root_parameter_t* parameters;   /* in root-parameter order */
    uint32_t parameter_count;
    uint32_t flags;             /* the root signature's D3D12_ROOT_SIGNATURE_FLAGS, Xbox bits included */
} bx_shader_root_layout_t;

/*
 * As bx_shader_translate_pair, with `layout` describing the pipeline's root signature. A NULL
 * `layout` gives exactly bx_shader_translate_pair. BX_SHADER_ERR_INVALID_BLOB also covers a
 * layout whose `parameters` is NULL with a non-zero count, or a parameter of an unknown type.
 * A shader that reads root data the layout does not account for is BX_SHADER_ERR_UNSUPPORTED.
 */
bx_shader_status_t bx_shader_translate_pair_rooted(
    const uint8_t* vs_bytes,
    size_t vs_len,
    const uint8_t* ps_bytes,
    size_t ps_len,
    const bx_shader_root_layout_t* layout,
    bx_shader_pair_translation_t* out
);

/*
 * Result of translating a single console compute shader to HLSL (#746).
 *
 * Buffers are allocated by the bridge and freed together by `bx_shader_free_compute_translation`.
 * `cs_key` is FNV-1a 64 of the input compute shader bytes. `numthreads` holds `[numthreads(x,y,z)]`
 * read from the container's `PSV0` chunk (`PSVRuntimeInfo2`).
 */
typedef struct bx_shader_compute_translation {
    uint64_t cs_key;
    uint32_t numthreads[3];
    uint32_t reserved;
    uint8_t* cs_hlsl;
    size_t   cs_hlsl_len;
    /*
     * Layout lines, one per line:
     *   USE CB [root parameter] <entry>     constant buffer in space 100 + <root parameter>
     *   USE TEX [root parameter] <entry>    texture SRV in space 100 + <root parameter>
     *   USE UAVBUF [root parameter] <entry> RWByteAddressBuffer UAV in space 100 + <root parameter>
     *   USE UAVTEX [root parameter] <entry> RWTexture* UAV in space 100 + <root parameter>
     *   USE ROOT <root parameter>           root CBV/SRV/UAV or constants at the title's register
     * Unknown lines must be ignored by the caller.
     */
    uint8_t* layout;
    size_t   layout_len;
    /* On BX_SHADER_ERR_UNSUPPORTED: one line saying what the translator does not model yet. */
    uint8_t* reason;
    size_t   reason_len;
} bx_shader_compute_translation_t;

/*
 * Translate a console compute shader (DXBC container carrying PSV0 and ACCC/FSPX or XBCH/FSSM
 * RDNA 2 code) to HLSL, given the layout of the pipeline's root signature (`layout` may be NULL).
 * Return statuses and ownership match `bx_shader_translate_pair_rooted`.
 */
bx_shader_status_t bx_shader_translate_compute_rooted(
    const uint8_t* cs_bytes,
    size_t cs_len,
    const bx_shader_root_layout_t* layout,
    bx_shader_compute_translation_t* out
);

void bx_shader_free_compute_translation(bx_shader_compute_translation_t* translation);

/*
 * Translation of a console mesh-shader pipeline's mesh shader and pixel shader to HLSL (#814).
 *
 * The inputs are the two stages as the title hands them to a pipeline (an MS and a PS subobject).
 * The mesh shader must be a console container whose `PSV0` part gives its `[numthreads]`, the
 * most vertices and primitives it outputs, and a triangle topology; the pixel shader is as for
 * bx_shader_translate_pair. `layout` is the pipeline's root signature, as for
 * bx_shader_translate_pair_rooted (NULL: every root parameter is taken for a table).
 *
 * The result reuses bx_shader_pair_translation_t with the mesh shader in the vertex shader's
 * fields: `vs_key` is the FNV-1a 64 of the mesh shader as passed and `vs_hlsl` its HLSL, compiled
 * with entry point `main` and profile `ms_6_5`; `ps_hlsl` is compiled with `ps_6_0`, as for a
 * pair. The group size and output counts are declared in the mesh shader's HLSL. `layout` holds
 * the `USE` lines of bx_shader_translate_pair_rooted and bx_shader_translate_compute_rooted, and
 * no `FETCH` or `ATTR` lines (a mesh shader has no input layout). Unknown lines must be ignored.
 *
 * A pipeline with no pixel shader (a depth-only pass) passes `ps_bytes` NULL or `ps_len` 0, an
 * exception to the rule that a NULL or empty input is BX_SHADER_ERR_INVALID_BLOB: then `ps_key` is
 * 0 and `ps_hlsl` is NULL with `ps_hlsl_len` 0 (the caller makes its pipeline with the mesh shader
 * alone). Older bridges return BX_SHADER_ERR_INVALID_BLOB for it.
 *
 * Statuses, ownership and thread safety are those of bx_shader_translate_pair_rooted, and the
 * result is freed with bx_shader_free_pair_translation. A mesh shader container without the
 * `PSV0` facts above, or with outputs D3D12 cannot express, is BX_SHADER_ERR_UNSUPPORTED with
 * the reason.
 *
 * The export is listed in abi/defs/bx_shader_bridge.def by the change that implements it: the
 * bridge DLL is linked with that file, so a listed name without an implementation fails the link.
 */
bx_shader_status_t bx_shader_translate_mesh_pair_rooted(
    const uint8_t* ms_bytes,
    size_t ms_len,
    const uint8_t* ps_bytes,
    size_t ps_len,
    const bx_shader_root_layout_t* layout,
    bx_shader_pair_translation_t* out
);

#ifdef __cplusplus
}
#endif

#endif /* BETTERXEN_BX_SHADER_BRIDGE_H */
