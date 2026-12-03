//! `bx_shader_translate_pair` through its C entry point.
//!
//! The expected HLSL and layout are the Python prototype's output for the same pair (the golden
//! files of `gfx10-translate`); the expected keys are computed here from the FNV authors'
//! published parameters, not by the bridge.

use dxbc_accc::{
    BX_SHADER_ERR_INVALID_BLOB, BX_SHADER_ERR_UNSUPPORTED, BX_SHADER_OK, BxShaderPairTranslation,
    bx_shader_free_pair_translation, bx_shader_translate_pair,
};
use dxbc_accc::{
    BxShaderComputeTranslation, BxShaderRootLayout, BxShaderRootParameter,
    bx_shader_free_compute_translation, bx_shader_translate_compute_rooted,
    bx_shader_translate_mesh_pair_rooted, bx_shader_translate_pair_rooted,
};

const VS_HEX: &str = include_str!("../../gfx10-translate/tests/goldens/textured.vs.hex");
const PS_HEX: &str = include_str!("../../gfx10-translate/tests/goldens/textured.ps.hex");
const VS_HLSL: &str = include_str!("../../gfx10-translate/tests/goldens/textured.vs.hlsl");
const PS_HLSL: &str = include_str!("../../gfx10-translate/tests/goldens/textured.ps.hlsl");
const LAYOUT: &str = include_str!("../../gfx10-translate/tests/goldens/textured.il");

/// Instruction words as the little-endian bytes of a raw code blob.
fn code(hex: &str) -> Vec<u8> {
    hex.split_whitespace()
        .flat_map(|w| u32::from_str_radix(w, 16).unwrap().to_le_bytes())
        .collect()
}

fn fnv1a64(data: &[u8]) -> u64 {
    let mut h: u64 = 14_695_981_039_346_656_037;
    for b in data {
        h = (h ^ u64::from(*b)).wrapping_mul(1_099_511_628_211);
    }
    h
}

fn text(ptr: *const u8, len: usize) -> String {
    if ptr.is_null() {
        return String::new();
    }
    // SAFETY: the bridge returned `len` bytes at `ptr`.
    String::from_utf8(unsafe { std::slice::from_raw_parts(ptr, len) }.to_vec()).unwrap()
}

fn translate(vs: &[u8], ps: &[u8]) -> (i32, BxShaderPairTranslation) {
    let mut out = std::mem::MaybeUninit::<BxShaderPairTranslation>::uninit();
    // SAFETY: both inputs are readable slices and `out` is writable.
    let status = unsafe {
        bx_shader_translate_pair(
            vs.as_ptr(),
            vs.len(),
            ps.as_ptr(),
            ps.len(),
            out.as_mut_ptr(),
        )
    };
    // SAFETY: the bridge fills `out` in every case.
    (status, unsafe { out.assume_init() })
}

#[test]
fn a_pair_translates_to_the_prototypes_output() {
    let (vs, ps) = (code(VS_HEX), code(PS_HEX));
    let (status, mut t) = translate(&vs, &ps);
    assert_eq!(status, BX_SHADER_OK);
    assert_eq!(text(t.vs_hlsl, t.vs_hlsl_len), VS_HLSL);
    assert_eq!(text(t.ps_hlsl, t.ps_hlsl_len), PS_HLSL);
    assert_eq!(text(t.layout, t.layout_len), LAYOUT);
    assert!(t.reason.is_null() && t.reason_len == 0);
    assert_eq!((t.vs_key, t.ps_key), (fnv1a64(&vs), fnv1a64(&ps)));
    // SAFETY: `t` was filled by the bridge and is freed once.
    unsafe { bx_shader_free_pair_translation(&mut t) };
    assert!(t.vs_hlsl.is_null() && t.ps_hlsl.is_null() && t.layout.is_null());
    assert_eq!(
        (t.vs_hlsl_len, t.ps_hlsl_len, t.layout_len, t.vs_key),
        (0, 0, 0, 0)
    );
    // Freeing a cleared structure, or none, does nothing.
    unsafe { bx_shader_free_pair_translation(&mut t) };
    unsafe { bx_shader_free_pair_translation(std::ptr::null_mut()) };
}

#[test]
fn a_refusal_carries_its_reason_and_the_keys() {
    // image_store v0, v[1:2], s[20:27] dmask:0x1 dim:2D ; s_endpgm (llvm-mc, gfx1030): the
    // translator has no rule for image stores.
    let (vs, ps) = (code(VS_HEX), code("f0200108 00050001 bf810000"));
    let (status, mut t) = translate(&vs, &ps);
    assert_eq!(status, BX_SHADER_ERR_UNSUPPORTED);
    let reason = text(t.reason, t.reason_len);
    assert!(reason.contains("image_store"), "{reason}");
    assert!(t.vs_hlsl.is_null() && t.ps_hlsl.is_null() && t.layout.is_null());
    assert_eq!((t.vs_key, t.ps_key), (fnv1a64(&vs), fnv1a64(&ps)));
    // SAFETY: as above.
    unsafe { bx_shader_free_pair_translation(&mut t) };
    assert!(t.reason.is_null());
}

#[test]
fn unreadable_inputs_are_invalid() {
    let (vs, ps) = (code(VS_HEX), code(PS_HEX));
    // An empty stage.
    let (status, t) = translate(&vs, &[]);
    assert_eq!(status, BX_SHADER_ERR_INVALID_BLOB);
    assert!(t.vs_hlsl.is_null() && t.reason.is_null());
    // A container (DXBC magic) that holds no console code.
    let mut not_code = b"DXBC".to_vec();
    not_code.extend([0u8; 60]);
    let (status, t) = translate(&not_code, &ps);
    assert_eq!(status, BX_SHADER_ERR_INVALID_BLOB);
    assert!(t.vs_hlsl.is_null() && t.reason.is_null());
    // No output structure, and NULL inputs with a length.
    // SAFETY: a null `out` is not written; null inputs are not read.
    unsafe {
        assert_eq!(
            bx_shader_translate_pair(
                vs.as_ptr(),
                vs.len(),
                ps.as_ptr(),
                ps.len(),
                std::ptr::null_mut()
            ),
            BX_SHADER_ERR_INVALID_BLOB
        );
        let mut out = std::mem::MaybeUninit::<BxShaderPairTranslation>::uninit();
        assert_eq!(
            bx_shader_translate_pair(
                std::ptr::null(),
                16,
                ps.as_ptr(),
                ps.len(),
                out.as_mut_ptr()
            ),
            BX_SHADER_ERR_INVALID_BLOB
        );
    }
}

// One root SRV at t5: s0 = s8 ; s1 = s9 | (1 << 16) ; s2 = -1 ; s3 = 0x11014fac ; v1 = v0 + v0 ;
// buffer_load_dwordx3 v[1:3], v1, s[0:3], 8 offen offset:4 ; v4 = 1.0 ; exp pos0 ; s_endpgm
// (our own assembly through llvm-mc; the same program as gfx10-translate's root-buffer test).
const ROOT_SRV_VS: &str = "be800308 8801ff09 00010000 be8203c1 be8303ff 11014fac 4a020100 e03c1004 88000101 7e0802f2 f80008cf 04030201 bf810000";
/// v_mov_b32 v0, 1.0 ; exp mrt0 v0, v0, v0, v0 done vm ; s_endpgm
const FLAT_PS: &str = "7e0002f2 f800180f 00000000 bf810000";

fn translate_rooted(
    vs: &[u8],
    ps: &[u8],
    layout: *const BxShaderRootLayout,
) -> (i32, BxShaderPairTranslation) {
    let mut out = std::mem::MaybeUninit::<BxShaderPairTranslation>::uninit();
    // SAFETY: the inputs are readable slices, `layout` is null or valid, `out` is writable.
    let status = unsafe {
        bx_shader_translate_pair_rooted(
            vs.as_ptr(),
            vs.len(),
            ps.as_ptr(),
            ps.len(),
            layout,
            out.as_mut_ptr(),
        )
    };
    // SAFETY: the bridge fills `out` in every case.
    (status, unsafe { out.assume_init() })
}

#[test]
fn a_root_layout_changes_what_the_registers_mean() {
    let (vs, ps) = (code(ROOT_SRV_VS), code(FLAT_PS));
    // Without a layout s8 is taken for a table pointer, and building a buffer from it is refused.
    let (status, mut t) = translate_rooted(&vs, &ps, std::ptr::null());
    assert_eq!(status, BX_SHADER_ERR_UNSUPPORTED);
    unsafe { bx_shader_free_pair_translation(&mut t) };
    // With the layout "one root SRV at t5, space 3" it is that parameter's buffer.
    let parameters = [BxShaderRootParameter {
        r#type: 3,
        num_32bit_values: 0,
        shader_register: 5,
        register_space: 3,
    }];
    let layout = BxShaderRootLayout {
        parameters: parameters.as_ptr(),
        parameter_count: 1,
        flags: 0,
    };
    let (status, mut t) = translate_rooted(&vs, &ps, &layout);
    assert_eq!(status, BX_SHADER_OK);
    let hlsl = text(t.vs_hlsl, t.vs_hlsl_len);
    assert!(
        hlsl.contains("ByteAddressBuffer rootbuf0 : register(t5, space3);"),
        "{hlsl}"
    );
    assert!(hlsl.contains("uint vertex_id : SV_VertexID"), "{hlsl}");
    assert_eq!(text(t.layout, t.layout_len), "USE ROOT 0\n");
    unsafe { bx_shader_free_pair_translation(&mut t) };
    // The memory-based flag changes where root data is read: this register-form shader then
    // reads nothing the layout accounts for and is refused.
    let memory = BxShaderRootLayout {
        flags: 0x0100_0000,
        ..layout
    };
    let (status, mut t) = translate_rooted(&vs, &ps, &memory);
    assert_eq!(status, BX_SHADER_ERR_UNSUPPORTED);
    unsafe { bx_shader_free_pair_translation(&mut t) };
}

#[test]
fn inconsistent_layouts_are_invalid() {
    let (vs, ps) = (code(ROOT_SRV_VS), code(FLAT_PS));
    // A count without parameters.
    let missing = BxShaderRootLayout {
        parameters: std::ptr::null(),
        parameter_count: 2,
        flags: 0,
    };
    let (status, t) = translate_rooted(&vs, &ps, &missing);
    assert_eq!(status, BX_SHADER_ERR_INVALID_BLOB);
    assert!(t.vs_hlsl.is_null() && t.reason.is_null());
    // A parameter type Direct3D 12 does not have.
    let parameters = [BxShaderRootParameter {
        r#type: 9,
        num_32bit_values: 0,
        shader_register: 0,
        register_space: 0,
    }];
    let unknown = BxShaderRootLayout {
        parameters: parameters.as_ptr(),
        parameter_count: 1,
        flags: 0,
    };
    assert_eq!(
        translate_rooted(&vs, &ps, &unknown).0,
        BX_SHADER_ERR_INVALID_BLOB
    );
    // An empty signature is a layout like any other: the shader reads past it and is refused.
    let empty = BxShaderRootLayout {
        parameters: std::ptr::null(),
        parameter_count: 0,
        flags: 0,
    };
    let (status, mut t) = translate_rooted(&vs, &ps, &empty);
    assert_eq!(status, BX_SHADER_ERR_UNSUPPORTED);
    unsafe { bx_shader_free_pair_translation(&mut t) };
}

fn build_dxbc(chunks: &[(&[u8; 4], &[u8])]) -> Vec<u8> {
    let count = chunks.len();
    let mut out = vec![0u8; 32 + 4 * count];
    out[..4].copy_from_slice(b"DXBC");
    out[20..24].copy_from_slice(&1u32.to_le_bytes());
    out[28..32].copy_from_slice(&(count as u32).to_le_bytes());
    for (i, (tag, payload)) in chunks.iter().enumerate() {
        let off = out.len() as u32;
        out[32 + 4 * i..36 + 4 * i].copy_from_slice(&off.to_le_bytes());
        out.extend_from_slice(*tag);
        out.extend_from_slice(&(payload.len() as u32).to_le_bytes());
        out.extend_from_slice(payload);
    }
    let total = out.len() as u32;
    out[24..28].copy_from_slice(&total.to_le_bytes());
    out
}

#[test]
fn compute_container_translates_through_c_abi() {
    let mut sec6 = Vec::new();
    sec6.extend_from_slice(&0xD580_0000u32.to_le_bytes());
    sec6.extend_from_slice(&[0u8; 8]);
    sec6.extend_from_slice(&code(
        "d7460000 04010c06 be880404 be8a03c1 be8b03ff 31016fac 34000082 e0701000 80020000 bf810000",
    ));
    let table_end = 16 + 16;
    let total_fspx = table_end + sec6.len();
    let mut fspx = Vec::new();
    fspx.extend_from_slice(b"FSPX");
    fspx.extend_from_slice(&1u32.to_le_bytes());
    fspx.extend_from_slice(&1u32.to_le_bytes());
    fspx.extend_from_slice(&(total_fspx as u32).to_le_bytes());
    fspx.extend_from_slice(&6u32.to_le_bytes());
    fspx.extend_from_slice(&(table_end as u32).to_le_bytes());
    fspx.extend_from_slice(&(sec6.len() as u32).to_le_bytes());
    fspx.extend_from_slice(&0u32.to_le_bytes());
    fspx.extend_from_slice(&sec6);

    let mut psv0 = vec![0u8; 4 + 48];
    psv0[0..4].copy_from_slice(&48u32.to_le_bytes());
    psv0[4 + 36..4 + 40].copy_from_slice(&64u32.to_le_bytes());
    psv0[4 + 40..4 + 44].copy_from_slice(&1u32.to_le_bytes());
    psv0[4 + 44..4 + 48].copy_from_slice(&1u32.to_le_bytes());

    let blob = build_dxbc(&[(b"PSV0", &psv0), (b"ACCC", &fspx)]);
    let parameters = [BxShaderRootParameter {
        r#type: 4, // UAV
        num_32bit_values: 0,
        shader_register: 0,
        register_space: 0,
    }];
    let layout = BxShaderRootLayout {
        parameters: parameters.as_ptr(),
        parameter_count: 1,
        flags: 0,
    };
    let mut out = std::mem::MaybeUninit::<BxShaderComputeTranslation>::uninit();
    // SAFETY: valid slices, layout, and writable output struct.
    let status = unsafe {
        bx_shader_translate_compute_rooted(blob.as_ptr(), blob.len(), &layout, out.as_mut_ptr())
    };
    assert_eq!(status, BX_SHADER_OK);
    // SAFETY: initialized by the bridge call.
    let mut t = unsafe { out.assume_init() };
    assert_eq!(t.cs_key, fnv1a64(&blob));
    assert_eq!(t.numthreads, [64, 1, 1]);
    let hlsl = text(t.cs_hlsl, t.cs_hlsl_len);
    assert!(hlsl.contains("[numthreads(64, 1, 1)]"), "{hlsl}");
    assert!(
        hlsl.contains("RWByteAddressBuffer rootbuf0 : register(u0, space0);"),
        "{hlsl}"
    );
    assert_eq!(text(t.layout, t.layout_len), "USE ROOT 0\n");
    // SAFETY: filled by bridge and freed once.
    unsafe { bx_shader_free_compute_translation(&mut t) };
    assert!(t.cs_hlsl.is_null() && t.layout.is_null() && t.cs_key == 0);
    unsafe { bx_shader_free_compute_translation(std::ptr::null_mut()) };
}

/// A console container of `words` (an FSPX section 6) with a `PSV0` part. `mesh`: the
/// `PSVRuntimeInfo0` mesh outputs and `PSVRuntimeInfo1` stage (13) and topology (2, triangles),
/// at the byte offsets of the public DXC `DxilPipelineStateValidation.h`.
fn mesh_container(words: &str, numthreads: [u32; 3], mesh: Option<(u16, u16)>) -> Vec<u8> {
    let sec6 = code(words);
    let table_end = 16 + 16;
    let mut fspx = Vec::new();
    fspx.extend_from_slice(b"FSPX");
    fspx.extend_from_slice(&1u32.to_le_bytes());
    fspx.extend_from_slice(&1u32.to_le_bytes());
    fspx.extend_from_slice(&((table_end + sec6.len()) as u32).to_le_bytes());
    fspx.extend_from_slice(&6u32.to_le_bytes());
    fspx.extend_from_slice(&(table_end as u32).to_le_bytes());
    fspx.extend_from_slice(&(sec6.len() as u32).to_le_bytes());
    fspx.extend_from_slice(&0u32.to_le_bytes());
    fspx.extend_from_slice(&sec6);
    let mut psv0 = vec![0u8; 4 + 48];
    psv0[0..4].copy_from_slice(&48u32.to_le_bytes());
    if let Some((vertices, primitives)) = mesh {
        psv0[4 + 12..4 + 14].copy_from_slice(&vertices.to_le_bytes());
        psv0[4 + 14..4 + 16].copy_from_slice(&primitives.to_le_bytes());
        psv0[4 + 24] = 13;
        psv0[4 + 27] = 2;
    }
    for (i, n) in numthreads.iter().enumerate() {
        psv0[4 + 36 + 4 * i..4 + 40 + 4 * i].copy_from_slice(&n.to_le_bytes());
    }
    build_dxbc(&[(b"PSV0", &psv0), (b"ACCC", &fspx)])
}

fn translate_mesh(ms: &[u8], ps: &[u8]) -> (i32, BxShaderPairTranslation) {
    let mut out = std::mem::MaybeUninit::<BxShaderPairTranslation>::uninit();
    // SAFETY: both inputs are readable slices and `out` is writable.
    let status = unsafe {
        bx_shader_translate_mesh_pair_rooted(
            ms.as_ptr(),
            ms.len(),
            ps.as_ptr(),
            ps.len(),
            std::ptr::null(),
            out.as_mut_ptr(),
        )
    };
    // SAFETY: the bridge fills `out` in every case.
    (status, unsafe { out.assume_init() })
}

/// gfx10-translate's `MESH_TRIANGLE` test program (thread 0 allocates three vertices and one
/// triangle) and a pixel shader exporting interpolated `attr0.x`.
const MESH_TRIANGLE: &str = "d7650000 020100c1 d7660000 020200c1 9381ff03 00040018 d7460000 \
04010c01 7e000505 90008700 b0021003 be84047e 7da40080 bf880002 befc0302 bf900009 befe0404 \
7d880081 be86246a bf880004 7e0202ff 00200400 f8000941 00000001 befe0404 7da80083 bf880008 \
7e040d00 7e060c00 7e080280 7e0c02f2 f80008cf 06040302 f800020f 06040203 bf810000";
const PS_ATTR0: &str = "c8080000 c8090001 f800180f 02020202 bf810000";

#[test]
fn a_mesh_pair_translates_through_c_abi() {
    let ms = mesh_container(MESH_TRIANGLE, [128, 1, 1], Some((128, 128)));
    let ps = code(PS_ATTR0);
    let (status, mut t) = translate_mesh(&ms, &ps);
    let reason = text(t.reason, t.reason_len);
    assert_eq!(status, BX_SHADER_OK, "{reason}");
    assert_eq!((t.vs_key, t.ps_key), (fnv1a64(&ms), fnv1a64(&ps)));
    // The mesh shader is in the vertex shader's fields.
    let ms_hlsl = text(t.vs_hlsl, t.vs_hlsl_len);
    for expected in [
        "[outputtopology(\"triangle\")]",
        "[numthreads(128, 1, 1)]",
        "out vertices MSOut bx_verts[128], out indices uint3 bx_tris[128]",
        "SetMeshOutputCounts(bx_nv, bx_np);",
    ] {
        assert!(
            ms_hlsl.contains(expected),
            "missing `{expected}` in:\n{ms_hlsl}"
        );
    }
    assert!(text(t.ps_hlsl, t.ps_hlsl_len).contains(": PARAM0"));
    assert_eq!(text(t.layout, t.layout_len), "");
    // SAFETY: filled by the bridge and freed once.
    unsafe { bx_shader_free_pair_translation(&mut t) };
    assert!(t.vs_hlsl.is_null() && t.ps_hlsl.is_null() && t.vs_key == 0);
}

#[test]
fn a_mesh_shader_without_mesh_facts_is_refused_with_the_reason() {
    // PSV0 without the mesh stage: not a mesh shader container.
    let ms = mesh_container(MESH_TRIANGLE, [128, 1, 1], None);
    let ps = code(PS_ATTR0);
    let (status, mut t) = translate_mesh(&ms, &ps);
    assert_eq!(status, BX_SHADER_ERR_UNSUPPORTED);
    assert!(text(t.reason, t.reason_len).contains("PSV0"));
    assert!(t.vs_hlsl.is_null());
    unsafe { bx_shader_free_pair_translation(&mut t) };
    // A NULL output or an empty input is invalid.
    let status = unsafe {
        bx_shader_translate_mesh_pair_rooted(
            ms.as_ptr(),
            ms.len(),
            ps.as_ptr(),
            ps.len(),
            std::ptr::null(),
            std::ptr::null_mut(),
        )
    };
    assert_eq!(status, BX_SHADER_ERR_INVALID_BLOB);
    // An empty mesh shader is invalid; an empty pixel shader is a depth-only pass (below).
    let (status, mut t) = translate_mesh(&[], &ps);
    assert_eq!(status, BX_SHADER_ERR_INVALID_BLOB);
    unsafe { bx_shader_free_pair_translation(&mut t) };
}

/// A mesh-shader pipeline with no pixel shader (a depth-only pass): `ps_bytes` NULL or `ps_len`
/// 0 gives the mesh shader's HLSL, `ps_key` 0 and no pixel-shader HLSL
/// (abi/include/bx_shader_bridge.h).
#[test]
fn a_mesh_shader_without_a_pixel_shader_translates_alone() {
    let ms = mesh_container(MESH_TRIANGLE, [128, 1, 1], Some((128, 128)));
    for null in [true, false] {
        let mut out = std::mem::MaybeUninit::<BxShaderPairTranslation>::uninit();
        let empty: [u8; 0] = [];
        // SAFETY: `ms` is readable, the pixel shader is NULL or empty, `out` is writable.
        let status = unsafe {
            bx_shader_translate_mesh_pair_rooted(
                ms.as_ptr(),
                ms.len(),
                if null {
                    std::ptr::null()
                } else {
                    empty.as_ptr()
                },
                0,
                std::ptr::null(),
                out.as_mut_ptr(),
            )
        };
        // SAFETY: the bridge fills `out` in every case.
        let mut t = unsafe { out.assume_init() };
        assert_eq!(status, BX_SHADER_OK, "{}", text(t.reason, t.reason_len));
        assert_eq!((t.vs_key, t.ps_key), (fnv1a64(&ms), 0));
        assert!(text(t.vs_hlsl, t.vs_hlsl_len).contains("SetMeshOutputCounts(bx_nv, bx_np);"));
        assert!(t.ps_hlsl.is_null() && t.ps_hlsl_len == 0);
        // SAFETY: filled by the bridge and freed once.
        unsafe { bx_shader_free_pair_translation(&mut t) };
    }
}
