//! The translator against its reference. The golden files hold small VS/PS pairs written in
//! GFX10.3 assembly, assembled by the public LLVM assembler, with the HLSL and input layout the
//! Python prototype (scripts/console-shader/translate.py) produces for them; regenerate them
//! with scripts/console-shader/gen_translate_goldens.py. Between them the cases use every rule
//! the translator has. Refusals are checked separately.

use gfx10_translate::decode::decode;
use gfx10_translate::translate::{Stage, Translator, translate_compute_rooted, translate_pair};

fn words(hex: &str) -> Vec<u32> {
    hex.split_whitespace()
        .map(|w| u32::from_str_radix(w, 16).unwrap())
        .collect()
}

fn golden(case: &str, vs: &str, ps: &str, vs_hlsl: &str, ps_hlsl: &str, il: &str) {
    let vs = decode(&words(vs)).unwrap_or_else(|e| panic!("{case} VS: {e}"));
    let ps = decode(&words(ps)).unwrap_or_else(|e| panic!("{case} PS: {e}"));
    let t = translate_pair(&vs, &ps).unwrap_or_else(|e| panic!("{case}: {e}"));
    assert_eq!(t.vs_hlsl, vs_hlsl, "{case} VS HLSL");
    assert_eq!(t.ps_hlsl, ps_hlsl, "{case} PS HLSL");
    assert_eq!(t.layout, il, "{case} layout");
}

macro_rules! golden_case {
    ($test:ident, $name:literal) => {
        #[test]
        fn $test() {
            golden(
                $name,
                include_str!(concat!("goldens/", $name, ".vs.hex")),
                include_str!(concat!("goldens/", $name, ".ps.hex")),
                include_str!(concat!("goldens/", $name, ".vs.hlsl")),
                include_str!(concat!("goldens/", $name, ".ps.hlsl")),
                include_str!(concat!("goldens/", $name, ".il")),
            );
        }
    };
}

golden_case!(textured_pair_matches_the_prototype, "textured");
golden_case!(alu_families_match_the_prototype, "alu");
golden_case!(vertex_buffers_match_the_prototype, "buffers");

#[test]
fn converts_and_packs_half_words() {
    // llvm-mc, gfx1030: convert v1, convert -v2, then pack the two low halves.
    let insts = decode(&words(
        "7e001501 d58a0003 22010102 d7110004 02020700 bf810000",
    ))
    .unwrap();
    let hlsl = translate_compute_rooted(&insts, [32, 1, 1], None)
        .unwrap()
        .cs_hlsl;
    assert!(hlsl.contains("v0 = f32tof16(asfloat(v1));"), "{hlsl}");
    assert!(
        hlsl.contains("v3 = f32tof16(asfloat((asuint(-asfloat(v2)))));"),
        "{hlsl}"
    );
    assert!(hlsl.contains("v4 = (v0 & 0xffffu) | (v3 << 16);"), "{hlsl}");
}

#[test]
fn preserves_vector_carry_inputs_and_scalar_xor_condition() {
    // llvm-mc, gfx1030: e32 carry in/out, e64 reversed subtraction with carry,
    // e64 add without carry-in, and XOR of a scalar pair with a sign-extended -1.
    let insts = decode(&words(
        "50060501 d52a0200 01aa0501 d70f0403 02020501 8986c108 bf810000",
    ))
    .unwrap();
    let hlsl = translate_compute_rooted(&insts, [64, 1, 1], None)
        .unwrap()
        .cs_hlsl;
    assert!(hlsl.contains("bool bx_ci = vcc;"), "{hlsl}");
    assert!(hlsl.contains("uint bx_a = v2; uint bx_b = v1;"), "{hlsl}");
    assert!(
        hlsl.contains("m2 = exec && (bx_b > bx_a || (bx_ci && bx_a == bx_b));"),
        "{hlsl}"
    );
    assert!(
        hlsl.contains("m4 = exec && (bx_r < bx_a || (bx_ci && bx_r == 0xffffffffu));"),
        "{hlsl}"
    );
    assert!(hlsl.contains("s6 = s8 ^ 4294967295u;"), "{hlsl}");
    assert!(hlsl.contains("s7 = s9 ^ 4294967295u;"), "{hlsl}");
    assert!(hlsl.contains("scc = (s6 | s7) != 0u;"), "{hlsl}");
}

/// Translates one stage given as instruction words, returning the refusal if any.
fn refusal(stage: Stage, hex: &str) -> Option<String> {
    let insts = decode(&words(hex)).unwrap();
    Translator::new(stage).run(&insts).err().map(|e| e.0)
}

// Encodings from llvm-mc (gfx1030); each program ends in s_endpgm (bf810000).
#[test]
fn refuses_what_it_does_not_model() {
    // v_add_nc_u32_e64 v0, v1, v2 clamp: saturating integer arithmetic is refused, not dropped
    // (float clamp and omod are translated; see vop3_float_modifiers).
    assert!(
        refusal(Stage::Pixel, "d5258000 02020501 bf810000")
            .unwrap()
            .starts_with("modifier in")
    );
    // s_load_dwordx8 s[8:15], s[4:5], 0x20: a texture from a descriptor table the model does not
    // know. (A 4-dword load from such a table is a sampler and is accepted.)
    assert!(
        refusal(Stage::Pixel, "f40c0202 fa000020 bf810000")
            .unwrap()
            .starts_with("descriptor load from")
    );
    assert_eq!(refusal(Stage::Pixel, "f4080002 fa000010 bf810000"), None);
    // s_swappc_b64 s[4:5], s[4:5] in a pixel shader.
    assert!(refusal(Stage::Pixel, "be842104 bf810000").is_some());
}

#[test]
fn a_pixel_shader_reading_an_attribute_the_vertex_shader_does_not_export_is_refused() {
    // VS: s_swappc_b64 s[4:5], s[4:5]; exp pos0, v4, v5, v6, v7 done; s_endpgm
    // PS: v_interp_mov_f32_e32 v2, p0, attr1.x; exp mrt0, v2, off, off, off done; s_endpgm
    let vs = decode(&words("be842104 f80008cf 07060504 bf810000")).unwrap();
    let ps = decode(&words("c80a0402 f8000801 00000002 bf810000")).unwrap();
    let err = translate_pair(&vs, &ps).unwrap_err();
    assert_eq!(err.0, "PS reads attr1 that the VS does not export");
}

#[test]
fn s_movk_sign_extends() {
    // s_movk_i32 s0, 0xffff; v_mov_b32_e32 v0, s0; exp mrt0, v0, off, off, off done; s_endpgm
    let insts = decode(&words("b000ffff 7e000200 f8000801 00000000 bf810000")).unwrap();
    let mut t = Translator::new(Stage::Pixel);
    t.run(&insts).unwrap();
    let (vs, params) = gfx10_translate::translate::build_vs(&{
        let mut v = Translator::new(Stage::Vertex);
        v.run(&decode(&words("be842104 f80008cf 07060504 bf810000")).unwrap())
            .unwrap();
        v
    })
    .unwrap();
    let ps = gfx10_translate::translate::build_ps(&t, &params).unwrap();
    assert!(vs.contains("o.pos"));
    assert!(ps.contains("s0 = 4294967295u;"), "{ps}");
}

/// The multiply-add family (not in the prototype). Encodings from llvm-mc (v_mac/v_mad/v_madak/
/// v_madmk for gfx1010, v_fmaak/v_fmamk for gfx1030); the expected HLSL follows the ISA's
/// definitions (D = S0*S1 + D; S0*S1 + S2; S0*S1 + K; S0*K + S1), written out here.
#[test]
fn multiply_add_family() {
    let cases = [
        (
            "3e000501",
            "v0 = asuint(mad(asfloat(v1), asfloat(v2), asfloat(v0)));",
        ),
        (
            "d51f0000 22020501",
            "v0 = asuint(mad(asfloat((asuint(-asfloat(v1)))), asfloat(v2), asfloat(v0)));",
        ),
        (
            "d5410000 040e0501",
            "v0 = asuint(mad(asfloat(v1), asfloat(v2), asfloat(v3)));",
        ),
        (
            "42000501 3f800000",
            "v0 = asuint(mad(asfloat(v1), asfloat(v2), asfloat(0x3f800000u)));",
        ),
        (
            "40000501 40000000",
            "v0 = asuint(mad(asfloat(v1), asfloat(0x40000000u), asfloat(v2)));",
        ),
        (
            "5a000501 3f800000",
            "v0 = asuint(mad(asfloat(v1), asfloat(v2), asfloat(0x3f800000u)));",
        ),
        (
            "58000501 40000000",
            "v0 = asuint(mad(asfloat(v1), asfloat(0x40000000u), asfloat(v2)));",
        ),
    ];
    // VS: s_swappc_b64 s[4:5], s[4:5]; exp pos0, v4, v5, v6, v7 done; s_endpgm
    let vs = decode(&words("be842104 f80008cf 07060504 bf810000")).unwrap();
    for (hex, line) in cases {
        // PS: <instruction>; exp mrt0, v0, off, off, off done; s_endpgm
        let ps = decode(&words(&format!("{hex} f8000801 00000000 bf810000"))).unwrap();
        let t = translate_pair(&vs, &ps).unwrap_or_else(|e| panic!("{hex}: {e}"));
        assert!(
            t.ps_hlsl.contains(&format!("    {line}\n")),
            "{hex}:\n{}",
            t.ps_hlsl
        );
    }
}

/// Extensions beyond the prototype: 32-lane execution-mask bookkeeping has no HLSL counterpart
/// (as the 64-lane form), and a compressed export with its second half disabled exports zeros
/// there. Encodings from llvm-mc (gfx1030, wave32).
#[test]
fn wave32_mask_bookkeeping_and_half_compressed_exports() {
    let vs = decode(&words("be842104 f80008cf 07060504 bf810000")).unwrap();
    // s_mov_b32 s94, exec_lo; s_wqm_b32 exec_lo, exec_lo; v_mov_b32_e32 v0, s2;
    // s_and_b32 exec_lo, exec_lo, s94; exp mrt0, v0, v0, off, off done compr vm; s_endpgm
    let ps = decode(&words(
        "bede037e befe097e 7e000202 877e5e7e f8001c03 00000000 bf810000",
    ))
    .unwrap();
    let t = translate_pair(&vs, &ps).unwrap_or_else(|e| panic!("{e}"));
    assert!(t.ps_hlsl.contains("    v0 = s2;\n"), "{}", t.ps_hlsl);
    assert!(
        t.ps_hlsl.contains(
            "float4 exp0_mrt0 = float4(f16tof32(v0 & 0xffffu), f16tof32(v0 >> 16), 0.0f, 0.0f);"
        ),
        "{}",
        t.ps_hlsl
    );
    assert!(
        !t.ps_hlsl.contains("s94 ="),
        "the mask copy must not be emitted:\n{}",
        t.ps_hlsl
    );
}

/// VOP3 modifiers (#719): input abs then neg on float sources, omod then clamp on a float
/// result; clamp on an integer instruction (saturating arithmetic) stays refused. Encodings from
/// llvm-mc (gfx1030).
#[test]
fn vop3_float_modifiers() {
    let vs = decode(&words("be842104 f80008cf 07060504 bf810000")).unwrap();
    let hlsl = |inst: &str| {
        let ps = decode(&words(&format!("{inst} f8000801 00000000 bf810000"))).unwrap();
        translate_pair(&vs, &ps).map(|t| t.ps_hlsl)
    };

    // v_max_f32_e64 v0, v1, v2 clamp
    let t = hlsl("d5108000 02020501").unwrap();
    assert!(
        t.contains("    v0 = asuint(saturate(max(asfloat(v1), asfloat(v2))));\n"),
        "{t}"
    );
    // v_mul_f32_e64 v0, v1, v2 mul:2
    let t = hlsl("d5080000 0a020501").unwrap();
    assert!(
        t.contains("    v0 = asuint((asfloat(v1) * asfloat(v2)) * 2.0f);\n"),
        "{t}"
    );
    // v_add_f32_e64 v0, v1, v2 mul:4  and  div:2. omod is applied to the result, before clamp.
    let t = hlsl("d5030000 12020501").unwrap();
    assert!(
        t.contains("    v0 = asuint((asfloat(v1) + asfloat(v2)) * 4.0f);\n"),
        "{t}"
    );
    let t = hlsl("d5030000 1a020501").unwrap();
    assert!(
        t.contains("    v0 = asuint((asfloat(v1) + asfloat(v2)) * 0.5f);\n"),
        "{t}"
    );
    // v_add_f32_e64 v0, |v1|, -|v2|: abs first, then neg.
    let t = hlsl("d5030300 42020501").unwrap();
    assert!(t.contains("asfloat((asuint(abs(asfloat(v1)))))"), "{t}");
    assert!(
        t.contains("asfloat((asuint(-asfloat((asuint(abs(asfloat(v2))))))))"),
        "{t}"
    );
    // v_mul_legacy_f32_e64 v0, |v1|, |v2|
    let t = hlsl("d5070300 02020501").unwrap();
    assert!(
        t.contains("abs(asfloat(v1))") && t.contains("abs(asfloat(v2))"),
        "{t}"
    );
    // v_add_nc_u32_e64 v0, v1, v2 clamp: integer saturation is a different operation.
    let err = hlsl("d5258000 02020501").unwrap_err();
    assert!(err.0.starts_with("modifier in"), "{err}");
}

/// SDWA and DPP (#719). Instruction words are `llvm-mc -arch=amdgcn -mcpu=gfx1030 -show-encoding`.
/// The HLSL is the RDNA 2 definition: SDWA selects a byte or word, sign- or zero-extends it,
/// then runs the operation, then writes that slice back (pad, sign-extend, or preserve). DPP16
/// reads src0 from another lane in the quad or in the row of 16; an out-of-row shift reads 0
/// when bound control is set, and leaves the destination unchanged when it is clear. DPP8 reads
/// within a group of 8.
#[test]
fn sdwa_and_dpp_forms() {
    let line = |inst: &str, stmt: &str| {
        let h = pixel_hlsl(&format!("{inst} f8000801 00000000 bf810000"));
        assert!(h.contains(stmt), "missing `{stmt}` in\n{h}");
    };

    // v_and_b32_sdwa v0, v1, v2 dst_sel:BYTE_0 dst_unused:UNUSED_PRESERVE src0_sel:BYTE_0 src1_sel:BYTE_0
    line(
        "360004f9 00001001",
        "v0 = ((v0 & 0xffffff00u) | (((v1 & 0xffu) & (v2 & 0xffu)) & 0xffu));",
    );
    // v_and_b32_sdwa v0, sext(v1), sext(v2) src0_sel:BYTE_0 src1_sel:BYTE_1  (dest is the whole dword)
    line(
        "360004f9 09081601",
        "v0 = ((uint)(((int)((v1 & 0xffu) << 24)) >> 24) & (uint)(((int)(((v2 >> 8) & 0xffu) << 24)) >> 24));",
    );
    // v_mov_b32_sdwa v0, v1 dst_sel:WORD_1 dst_unused:UNUSED_PAD src0_sel:WORD_0
    line(
        "7e0002f9 00040501",
        "v0 = (((v1 & 0xffffu) & 0xffffu) << 16);",
    );
    // v_mov_b32_sdwa v0, sext(v1) dst_sel:DWORD src0_sel:BYTE_3
    line(
        "7e0002f9 000b0601",
        "v0 = (uint)(((int)(((v1 >> 24) & 0xffu) << 24)) >> 24);",
    );
    // v_add_f32_sdwa v0, v1, v2 clamp mul:2
    line(
        "060004f9 06067601",
        "v0 = asuint(saturate((asfloat(v1) + asfloat(v2)) * 2.0f));",
    );
    // v_add_f32_sdwa v0, |v1|, -v2
    line(
        "060004f9 16261601",
        "v0 = asuint(asfloat((asuint(abs(asfloat(v1))))) + asfloat((asuint(-asfloat(v2)))));",
    );
    // v_add_f32_sdwa v0, s1, v2   and   v0, v1, 2   and   v0, 1.0, v2
    line(
        "060004f9 06861601",
        "v0 = asuint(asfloat(s1) + asfloat(v2));",
    );
    line(
        "060104f9 86061601",
        "v0 = asuint(asfloat(v1) + asfloat(2u));",
    );
    line(
        "060004f9 068616f2",
        "v0 = asuint(asfloat(asuint(1.0f)) + asfloat(v2));",
    );
    // v_add_f32_sdwa v0, v1, v2 dst_sel:BYTE_1 dst_unused:UNUSED_SEXT src0_sel:BYTE_0 src1_sel:BYTE_0
    line(
        "060004f9 00000901",
        "v0 = ((uint)(((int)((asuint(asfloat((v1 & 0xffu)) + asfloat((v2 & 0xffu))) & 0xffu) << 24)) >> 24) << 8);",
    );

    // v_add_f32_dpp v0, v1, v2 quad_perm:[0,1,2,3] row_mask:0xf bank_mask:0xf
    // Each pair of bits of 0xe4 is the source lane inside the group of 4.
    line(
        "060004fa ff00e401",
        "v0 = asuint(asfloat(WaveReadLaneAt(v1, (WaveGetLaneIndex() & ~3u) + ((0xe4u >> ((WaveGetLaneIndex() & 3u) << 1)) & 3u))) + asfloat(v2));",
    );
    // quad_perm:[1,0,3,2] is 0xb1.
    line(
        "060004fa ff00b101",
        "((0xb1u >> ((WaveGetLaneIndex() & 3u) << 1)) & 3u)",
    );
    // |v1| is applied to the lane that was read.
    line(
        "060004fa ff20e401",
        "asfloat((asuint(abs(asfloat(WaveReadLaneAt(v1,",
    );
    // row_shr:1 with bound control set: a lane in the first column of its row of 16 reads 0.
    line(
        "060004fa ff091101",
        "v0 = asuint(asfloat((((WaveGetLaneIndex() & 15u) >= 1u) ? WaveReadLaneAt(v1, (WaveGetLaneIndex() & ~15u) + ((WaveGetLaneIndex() & 15u) - (((WaveGetLaneIndex() & 15u) >= 1u) ? 1u : 0u))) : 0u)) + asfloat(v2));",
    );
    // The same shift with bound control clear disables the write. v0 keeps its old value,
    // which is not the lane's own source v1.
    line(
        "060004fa ff011101",
        "v0 = (((WaveGetLaneIndex() & 15u) >= 1u)) ? (asuint(asfloat(WaveReadLaneAt(v1, (WaveGetLaneIndex() & ~15u) + ((WaveGetLaneIndex() & 15u) - (((WaveGetLaneIndex() & 15u) >= 1u) ? 1u : 0u)))) + asfloat(v2))) : v0;",
    );
    // v_mov_b32_dpp v1, v0 row_shr:1 row_mask:0xf bank_mask:0xf, bound control clear.
    // The destination is v1 and the source is v0, so keeping v1 is not a read of v0.
    line(
        "7e0202fa ff011100",
        "v1 = (((WaveGetLaneIndex() & 15u) >= 1u)) ? (WaveReadLaneAt(v0, (WaveGetLaneIndex() & ~15u) + ((WaveGetLaneIndex() & 15u) - (((WaveGetLaneIndex() & 15u) >= 1u) ? 1u : 0u)))) : v1;",
    );
    // row_shr:1 row_mask:0xf bank_mask:0x1, bound control clear. Bank 0 is lanes 0-3 of the
    // row and the same bank of the next row (16-19). Lanes 4, 8 and 12 are the old reading
    // of `lane & 3` and stay inactive. An out-of-row source keeps v0.
    line(
        "060004fa f1011101",
        "v0 = (((0xfu >> (WaveGetLaneIndex() >> 4)) & 1u) != 0u && ((0x1u >> ((WaveGetLaneIndex() >> 2) & 3u)) & 1u) != 0u && ((WaveGetLaneIndex() & 15u) >= 1u)) ? (asuint(asfloat(WaveReadLaneAt(v1, (WaveGetLaneIndex() & ~15u) + ((WaveGetLaneIndex() & 15u) - (((WaveGetLaneIndex() & 15u) >= 1u) ? 1u : 0u)))) + asfloat(v2))) : v0;",
    );
    let bank0: Vec<u32> = (0..32u32)
        .filter(|&lane| (0x1u32 >> ((lane >> 2) & 3)) & 1 == 1)
        .collect();
    assert_eq!(bank0, [0, 1, 2, 3, 16, 17, 18, 19]);
    // row_shl:4 row_mask:0x3 bank_mask:0xf. A disabled row or bank keeps the old destination.
    // bank_mask 0xf is every bank under `(lane >> 2) & 3` as well. Bound control is clear, so
    // a shift that leaves the row also keeps v0.
    line(
        "060004fa 3f010401",
        "v0 = (((0x3u >> (WaveGetLaneIndex() >> 4)) & 1u) != 0u && ((0xfu >> ((WaveGetLaneIndex() >> 2) & 3u)) & 1u) != 0u && (((WaveGetLaneIndex() & 15u) + 4u) < 16u)) ? (asuint(asfloat(WaveReadLaneAt(v1, (WaveGetLaneIndex() & ~15u) + ((WaveGetLaneIndex() & 15u) + ((((WaveGetLaneIndex() & 15u) + 4u) < 16u) ? 4u : 0u)))) + asfloat(v2))) : v0;",
    );
    // row_ror:2, row_mirror, row_half_mirror, row_share:3, row_xmask:5. None of these leaves the row.
    line(
        "060004fa ff012201",
        "WaveReadLaneAt(v1, (WaveGetLaneIndex() & ~15u) + ((WaveGetLaneIndex() + 14u) & 15u))",
    );
    line(
        "060004fa ff014001",
        "WaveReadLaneAt(v1, WaveGetLaneIndex() ^ 15u)",
    );
    line(
        "060004fa ff014101",
        "WaveReadLaneAt(v1, WaveGetLaneIndex() ^ 7u)",
    );
    line(
        "060004fa ff015301",
        "WaveReadLaneAt(v1, (WaveGetLaneIndex() & ~15u) + 3u)",
    );
    line(
        "060004fa ff016501",
        "WaveReadLaneAt(v1, WaveGetLaneIndex() ^ 5u)",
    );
    // v_mov_b32_dpp v0, v1 dpp8:[0,1,2,3,4,5,6,7]
    // Selectors are 3-bit fields, lane 0 in the low bits of 0xfac688.
    line(
        "7e0002e9 fac68801",
        "v0 = WaveReadLaneAt(v1, (WaveGetLaneIndex() & ~7u) + ((0xfac688u >> ((WaveGetLaneIndex() & 7u) * 3u)) & 7u));",
    );
    // dpp8:[7,6,5,4,3,2,1,0] fi:1. In straight-line code every lane is active, so fi does not
    // change the read; the selectors are 0x53977.
    line(
        "7e0002ea 05397701",
        "v0 = WaveReadLaneAt(v1, (WaveGetLaneIndex() & ~7u) + ((0x53977u >> ((WaveGetLaneIndex() & 7u) * 3u)) & 7u));",
    );

    // v_cmp_lt_f32_sdwa vcc_lo, v1, v2 src0_sel:BYTE_0 src1_sel:WORD_0
    let h = pixel_hlsl("7c0204f9 04000001 f8000801 00000000 bf810000");
    assert!(
        h.contains("vcc = exec && (asfloat((v1 & 0xffu)) < asfloat((v2 & 0xffffu)));"),
        "{h}"
    );
    // v_cmp_gt_u32_sdwa s4, sext(v1), v2 src0_sel:BYTE_2 src1_sel:DWORD
    let h = pixel_hlsl("7d8804f9 060a8401 f8000801 00000000 bf810000");
    assert!(
        h.contains("m4 = exec && ((uint)(((int)(((v1 >> 16) & 0xffu) << 24)) >> 24) > v2);"),
        "{h}"
    );

    // v_fma_mixlo_f16 v0, v1, v2, v3 op_sel:[1,0,0] op_sel_hi:[1,0,0]
    // op_sel_hi says src0 is f16; op_sel says that f16 is the high half.
    line(
        "cc210800 0c0e0501",
        "v0 = (v0 & 0xffff0000u) | f32tof16(mad(f16tof32((v1 >> 16) & 0xffffu), asfloat(v2), asfloat(v3)));",
    );
    // clamp saturates the f32 mad, then the low half is packed.
    line(
        "cc218000 0c0e0501",
        "v0 = (v0 & 0xffff0000u) | f32tof16(saturate(mad(f16tof32(v1 & 0xffffu), asfloat(v2), asfloat(v3))));",
    );
    // v_fma_mixhi_f16 v0, v1, v2, v3 op_sel:[0,1,0] op_sel_hi:[0,1,0]
    line(
        "cc221000 140e0501",
        "v0 = (v0 & 0xffffu) | (f32tof16(mad(asfloat(v1), f16tof32((v2 >> 16) & 0xffffu), asfloat(v3))) << 16);",
    );
}

/// Patterns the ISA leaves reserved, or that this translator does not model, are refused
/// rather than translated as the unmodified operation. The SDWA/DPP words that llvm-mc will
/// not assemble (selector 7, `row_bcast`, a VOPC DPP) are the llvm-mc encoding of a legal
/// neighbour with that one field replaced.
#[test]
fn refuses_unmodeled_sdwa_and_dpp() {
    // v_and_b32_sdwa v0, v1, v2 clamp: integer clamp is saturating arithmetic.
    let err = refusal(Stage::Pixel, "360004f9 06063601 bf810000").unwrap();
    assert!(err.starts_with("modifier in"), "{err}");
    // The byte-preserve AND with src0_sel forced to the reserved value 7.
    let err = refusal(Stage::Pixel, "360004f9 00071001 bf810000").unwrap();
    assert!(err.starts_with("unmodeled SDWA selector"), "{err}");
    // abs on an integer SDWA source (src0_abs set on the same AND).
    let err = refusal(Stage::Pixel, "360004f9 00201001 bf810000").unwrap();
    assert!(err.starts_with("modifier in"), "{err}");
    // row_shr:1 with dpp_ctrl replaced by 0x142 (row_bcast:15), which gfx1030 will not assemble.
    let err = refusal(Stage::Pixel, "060004fa ff014201 bf810000").unwrap();
    assert!(err.starts_with("unmodeled DPP control"), "{err}");
    // The same word with dpp_ctrl 0x138 (wave_shr:1). Wave-wide DPP is already refused here,
    // with row_bcast: `dpp16_kind` leaves it unset. A 64-lane wave is not a second path.
    let err = refusal(Stage::Pixel, "060004fa ff013801 bf810000").unwrap();
    assert!(err.starts_with("unmodeled DPP control"), "{err}");
    // v_cmp_lt_f32_sdwa's encoding with the SDWA marker replaced by the DPP16 marker.
    let err = refusal(Stage::Pixel, "7c0204fa ff00e401 bf810000").unwrap();
    assert!(err.starts_with("DPP form of"), "{err}");
}

/// `v_fma_mix_f32` and the mix source selection (RDNA 2 ISA, VOP3P opcode 32: "Size and location
/// of S0, S1 and S2 controlled by OPSEL: 0=src[31:0], 1=src[31:0], 2=src[15:0], 3=src[31:16]",
/// with {op_sel_hi, op_sel} as the two bits, and "the NEG_HI field acts instead as an
/// absolute-value modifier"). Encodings from llvm-mc (gfx1030).
#[test]
fn fma_mix_selects_each_source_as_the_isa_says() {
    let h = pixel_hlsl;
    // v_fma_mix_f32 v0, s1, 1.0, -1.0 op_sel:[1,0,0] op_sel_hi:[1,0,0]: S0 = s1[31:16] as f16.
    let out = h("cc200800 0bcde401 f800180f 00000000 bf810000");
    assert!(
        out.contains("v0 = asuint(mad(f16tof32((s1 >> 16) & 0xffffu), asfloat(asuint(1.0f)), asfloat(asuint(-1.0f))));"),
        "{out}"
    );
    // v_fma_mix_f32 v0, -v1, |v2|, v3 op_sel:[0,0,1] op_sel_hi:[0,1,1].
    let out = h("cc206200 340e0501 f800180f 00000000 bf810000");
    assert!(
        out.contains("v0 = asuint(mad((-asfloat(v1)), abs(f16tof32(v2 & 0xffffu)), f16tof32((v3 >> 16) & 0xffffu)));"),
        "{out}"
    );
    // v_fma_mix_f32 v0, v1, v2, v3 clamp: the f32 result saturates.
    let out = h("cc208000 040e0501 f800180f 00000000 bf810000");
    assert!(
        out.contains("v0 = asuint(saturate(mad(asfloat(v1), asfloat(v2), asfloat(v3))));"),
        "{out}"
    );
    // v_fma_mixlo_f16 v0, v1, v2, v3 op_sel:[1,0,0], op_sel_hi clear: selection 1 is src[31:0].
    let out = h("cc210800 040e0501 f800180f 00000000 bf810000");
    assert!(
        out.contains(
            "v0 = (v0 & 0xffff0000u) | f32tof16(mad(asfloat(v1), asfloat(v2), asfloat(v3)));"
        ),
        "{out}"
    );
    // v_fma_mix_f32 v0, v1, 1.0, v2 op_sel_hi:[0,1,0]: an inline constant read as f16 is refused.
    let err = refusal(Stage::Pixel, "cc200000 1409e501 bf810000").unwrap();
    assert!(err.starts_with("an f16 constant"), "{err}");
}

/// Integer, conversion and lane instructions (#716). Encodings from llvm-mc (gfx1030); each
/// expected line follows the instruction's ISA definition.
#[test]
fn integer_conversion_and_lane_instructions() {
    // (instruction words, register moved to v0 before the export, expected line)
    let cases: &[(&str, &str, &str)] = &[
        ("81000201", "7e000200", "s0 = (s1 + s2);"),
        (
            "8300c201",
            "7e000200",
            "s0 = (uint)min((int)s1, (int)4294967294u);",
        ),
        (
            "7e000f01",
            "",
            "v0 = (isnan(asfloat(v1)) ? 0u : (asfloat(v1) >= 4294967296.0f ? 0xffffffffu : (uint)max(asfloat(v1), 0.0f)));",
        ),
        ("7e002301", "", "v0 = asuint((float)(v1 & 0xffu));"),
        ("7e002701", "", "v0 = asuint((float)((v1 >> 16) & 0xffu));"),
        ("7e005701", "", "v0 = asuint((1.0f / asfloat(v1)));"),
        ("d7460000 04090501", "", "v0 = ((v1 << (2u & 31u)) + v2);"),
        (
            "d5480000 02111101",
            "",
            "v0 = (((4u & 31u) == 0u) ? 0u : ((8u & 31u) + (4u & 31u) >= 32u ? (v1 >> (8u & 31u)) : ((v1 >> (8u & 31u)) & ((1u << (4u & 31u)) - 1u))));",
        ),
        ("d54a0000 040e0501", "", "v0 = ((v1 & v2) | (~v1 & v3));"),
        ("d76d0000 000e0501", "", "v0 = (v1 + v2 + s3);"),
        ("7e080501", "7e000204", "s4 = WaveReadLaneFirst(v1);"),
    ];
    let vs = decode(&words("be842104 f80008cf 07060504 bf810000")).unwrap();
    for (inst, mov, line) in cases {
        // PS: <instruction>; [v_mov_b32_e32 v0, sN]; exp mrt0, v0, off, off, off done; s_endpgm
        let ps = decode(&words(&format!("{inst} {mov} f8000801 00000000 bf810000"))).unwrap();
        let t = translate_pair(&vs, &ps).unwrap_or_else(|e| panic!("{inst}: {e}"));
        assert!(
            t.ps_hlsl.contains(&format!("    {line}\n")),
            "{inst}:\n{}",
            t.ps_hlsl
        );
    }
}

/// Descriptor tables of further root parameters (#715): s9 is root parameter 1's table pointer,
/// read through `s_mov_b32 s10, s9; s_mov_b32 s11, 0`. Its entry 2 (byte 0x40, 32-byte entries)
/// is a constant buffer in register space 101; a constant-buffer load with a register offset is
/// an indexed read. Encodings from llvm-mc (gfx1030).
#[test]
fn root_parameter_tables_and_register_offsets() {
    let vs = decode(&words("be842104 f80008cf 07060504 bf810000")).unwrap();
    // s_mov_b32 s10, s9; s_mov_b32 s11, 0; s_load_dwordx4 s[0:3], s[10:11], 0x40;
    // s_buffer_load_dword s4, s[0:3], 0x8; s_buffer_load_dword s5, s[0:3], s6;
    // v_mov_b32_e32 v0, s4; v_mov_b32_e32 v1, s5; exp mrt0, v0, v1, off, off done; s_endpgm
    let ps = decode(&words(
        "be8a0309 be8b0380 f4080005 fa000040 f4200100 fa000008 f4200140 0c000000 7e000204 7e020205 f8000803 00000100 bf810000",
    ))
    .unwrap();
    let t = translate_pair(&vs, &ps).unwrap_or_else(|e| panic!("{e}"));
    assert!(
        t.ps_hlsl
            .contains("cbuffer CB1_2 : register(b2, space101) { uint4 cb1_2[4096]; };"),
        "{}",
        t.ps_hlsl
    );
    assert!(
        t.ps_hlsl.contains("    s4 = cb1_2_word(2);\n"),
        "{}",
        t.ps_hlsl
    );
    assert!(
        t.ps_hlsl.contains("    s5 = cb1_2_word((s6 >> 2) + 0u);\n"),
        "{}",
        t.ps_hlsl
    );
    assert_eq!(t.layout, "FETCH 1\nUSE CB 1 2\n");
}

/// image_load and image_gather4_lz (#718): integer-coordinate loads from 2D and 3D textures
/// (declared by the dimension they are read with) and a green-channel gather. Textures come from
/// root table 0 entries 1 and 2. Encodings from llvm-mc (gfx1030).
#[test]
fn image_loads_and_gathers() {
    let vs = decode(&words("be842104 f80008cf 07060504 bf810000")).unwrap();
    // s_load_dwordx8 s[20:27], s[8:9], 0x20; s_load_dwordx8 s[28:35], s[8:9], 0x40;
    // image_load v[0:3], v[4:5], s[20:27] dmask:0xf dim:2D; image_load v6, v[4:6], s[28:35] dmask:0x1 dim:3D;
    // image_gather4_lz v[8:11], v[4:5], s[20:27], s[36:39] dmask:0x2 dim:2D;
    // exp mrt0, v0, v6, v8, v11 done; s_endpgm
    let ps = decode(&words(
        "f40c0504 fa000020 f40c0704 fa000040 f0000f08 00050004 f0000110 00070604 f11c0208 01250804 f800080f 0b080600 bf810000",
    ))
    .unwrap();
    let t = translate_pair(&vs, &ps).unwrap_or_else(|e| panic!("{e}"));
    let h = &t.ps_hlsl;
    assert!(
        h.contains("Texture2D<float4> tex1 : register(t1, space100);"),
        "{h}"
    );
    assert!(
        h.contains("Texture3D<float4> tex2 : register(t2, space100);"),
        "{h}"
    );
    assert!(
        h.contains("{ float4 r = tex1.Load(int3(asint(v4), asint(v5), 0));"),
        "{h}"
    );
    assert!(
        h.contains("{ float4 r = tex2.Load(int4(asint(v4), asint(v5), asint(v6), 0));"),
        "{h}"
    );
    assert!(
        h.contains("{ float4 r = tex1.GatherGreen(smp0, float2(asfloat(v4), asfloat(v5)));"),
        "{h}"
    );
    assert!(h.contains("  v11 = asuint(r.w);"), "{h}");
    assert_eq!(t.layout, "FETCH 1\nUSE TEX 1\nUSE TEX 2\n");
}

/// image_sample_lz on a 3D texture (#718). MIMG `dim` 2 is SQ_RSRC_IMG_3D; a 3D sample reads
/// three address registers, the normalized coordinates s, t and r, and `_lz` samples mip level 0
/// (RDNA 2 ISA, MIMG). In HLSL that is `Texture3D.SampleLevel(sampler, float3, 0)`. A 2D sample of
/// another texture in the same shader keeps its form. Textures come from root table 0 entries 1
/// and 2. Encodings from llvm-mc (gfx1030).
#[test]
fn image_samples_on_3d_textures() {
    let vs = decode(&words("be842104 f80008cf 07060504 bf810000")).unwrap();
    // s_load_dwordx8 s[20:27], s[8:9], 0x20; s_load_dwordx8 s[28:35], s[8:9], 0x40;
    // image_sample_lz v[0:2], v[4:6], s[28:35], s[36:39] dmask:0x7 dim:SQ_RSRC_IMG_3D;
    // image_sample v3, v[4:5], s[20:27], s[36:39] dmask:0x1 dim:SQ_RSRC_IMG_2D;
    // exp mrt0, v0, v1, v2, v3 done; s_endpgm
    let ps = decode(&words(
        "f40c0504 fa000020 f40c0704 fa000040 f09c0710 01270004 f0800108 01250304 f800080f 03020100 bf810000",
    ))
    .unwrap();
    let t = translate_pair(&vs, &ps).unwrap_or_else(|e| panic!("{e}"));
    let h = &t.ps_hlsl;
    assert!(
        h.contains("Texture3D<float4> tex2 : register(t2, space100);"),
        "{h}"
    );
    assert!(
        h.contains("Texture2D<float4> tex1 : register(t1, space100);"),
        "{h}"
    );
    assert!(
        h.contains(
            "{ float4 r = tex2.SampleLevel(smp0, float3(asfloat(v4), asfloat(v5), asfloat(v6)), 0);"
        ),
        "{h}"
    );
    assert!(h.contains("  v0 = asuint(r.x);"), "{h}");
    assert!(h.contains("  v2 = asuint(r.z);"), "{h}");
    assert!(
        h.contains("{ float4 r = tex1.Sample(smp0, float2(asfloat(v4), asfloat(v5)));"),
        "{h}"
    );
    assert!(h.contains("  v3 = asuint(r.x);"), "{h}");
    assert_eq!(t.layout, "FETCH 1\nUSE TEX 1\nUSE TEX 2\n");
}

/// Image instructions in the NSA (non-sequential address) encoding. MIMG with NSA set lists the
/// address VGPRs after the first one byte each in extra words, so the addresses need not be
/// consecutive registers (RDNA 2 ISA, MIMG NSA). A 3D sample reads s, t, r from v4, v9, v6; a 2D
/// sample and a gather read s, t from v4, v7 and v5, v7, not from v[4:5] or v[5:6]. Encodings from
/// llvm-mc (gfx1030).
#[test]
fn image_instructions_read_nsa_addresses() {
    let vs = decode(&words("be842104 f80008cf 07060504 bf810000")).unwrap();
    // s_load_dwordx8 s[20:27], s[8:9], 0x20; s_load_dwordx8 s[28:35], s[8:9], 0x40;
    // image_sample_lz v[0:2], [v4, v9, v6], s[28:35], s[36:39] dmask:0x7 dim:SQ_RSRC_IMG_3D;
    // image_sample v3, [v4, v7], s[20:27], s[36:39] dmask:0x1 dim:SQ_RSRC_IMG_2D;
    // image_gather4_lz v[8:11], [v5, v7], s[20:27], s[36:39] dmask:0x1 dim:SQ_RSRC_IMG_2D;
    // exp mrt0, v0, v1, v2, v3 done; s_endpgm
    let ps = decode(&words(
        "f40c0504 fa000020 f40c0704 fa000040 f09c0712 01270004 00000609 f080010a 01250304 00000007 \
         f11c010a 01250805 00000007 f800080f 03020100 bf810000",
    ))
    .unwrap();
    assert_eq!(
        ps[3].to_string(),
        "image_sample v3, [v4, v7], s[20:27], s[36:39] dmask:0x1 dim:SQ_RSRC_IMG_2D"
    );
    let t = translate_pair(&vs, &ps).unwrap_or_else(|e| panic!("{e}"));
    let h = &t.ps_hlsl;
    assert!(
        h.contains(
            "{ float4 r = tex2.SampleLevel(smp0, float3(asfloat(v4), asfloat(v9), asfloat(v6)), 0);"
        ),
        "{h}"
    );
    assert!(
        h.contains("{ float4 r = tex1.Sample(smp0, float2(asfloat(v4), asfloat(v7)));"),
        "{h}"
    );
    assert!(
        h.contains("{ float4 r = tex1.GatherRed(smp0, float2(asfloat(v5), asfloat(v7)));"),
        "{h}"
    );
}

/// Sample forms still outside the model are refused, not translated as 2D: a cube map, and 16-bit
/// (a16) addresses. Encodings from llvm-mc (gfx1030).
#[test]
fn refuses_cube_and_a16_samples() {
    // s_load_dwordx8 s[20:27], s[8:9], 0x20;
    // image_sample_lz v[0:3], v[4:6], s[20:27], s[36:39] dmask:0xf dim:SQ_RSRC_IMG_CUBE; s_endpgm
    assert!(refusal(Stage::Pixel, "f40c0504 fa000020 f09c0f18 01250004 bf810000").is_some());
    // image_sample_lz v[0:2], v[4:5], s[20:27], s[36:39] dmask:0x7 dim:SQ_RSRC_IMG_3D a16
    assert!(refusal(Stage::Pixel, "f40c0504 fa000020 f09c0710 41250004 bf810000").is_some());
}

/// A pixel shader's HLSL from instruction words (no interpolated inputs).
fn pixel_hlsl(hex: &str) -> String {
    let insts = decode(&words(hex)).unwrap();
    let mut t = Translator::new(Stage::Pixel);
    t.run(&insts).unwrap();
    gfx10_translate::translate::build_ps(&t, &[]).unwrap()
}

// Encodings from llvm-mc (gfx1030). Expected lines follow the ISA's definitions, not the
// translator: a compare writes the condition for active lanes only; s_and_saveexec saves exec and
// ANDs it with the source; s_cbranch_execz jumps when no lane is active; the export's vm bit
// marks the lanes that survive.
#[test]
fn divergent_if_runs_under_exec() {
    // v_cmp_lt_f32_e32 vcc_lo, v0, v1        (word 0)
    // s_and_saveexec_b32 s0, vcc_lo          (1)
    // s_cbranch_execz 1                      (2: to word 4)
    // v_mov_b32_e32 v2, 1.0                  (3)
    // s_or_b32 exec_lo, exec_lo, s0          (4)
    // exp mrt0 v2, v2, v2, v2 done vm        (5-6)
    // s_endpgm                               (7)
    let ps = pixel_hlsl("7c020300 be803c6a bf880001 7e0402f2 887e007e f800180f 02020202 bf810000");
    let has = |line: &str| assert!(ps.contains(line), "missing `{line}` in\n{ps}");
    has("vcc = exec && (");
    has("bool old_exec = exec;");
    has("exec = exec && vcc;");
    has("m0 = old_exec;");
    has("blk = (!WaveActiveAnyTrue(exec)) ? 4u : 3u;");
    // The move runs only for active lanes; restoring exec reads the saved mask.
    has("if (exec) {");
    has("exec = exec || m0;");
    has("if (!exec) discard;");
    has("return float4(exp_mrt0.x, exp_mrt0.y, exp_mrt0.z, exp_mrt0.w);");
}

#[test]
fn cmpx_removes_lanes_before_the_final_export() {
    // v_cmpx_gt_f32_e32 0.5, v0 ; exp mrt0 v0, v0, v0, v0 done vm ; s_endpgm
    let ps = pixel_hlsl("7c2800f0 f800180f 00000000 bf810000");
    assert!(
        ps.contains("exec = exec && (asfloat(asuint(0.5f)) > asfloat(v0));"),
        "{ps}"
    );
    assert!(ps.contains("if (!exec) discard;"), "{ps}");
}

#[test]
fn early_exit_keeps_the_code_after_it() {
    // s_cmp_eq_u32 s0, 0                     (word 0)
    // s_cbranch_scc1 3                       (1: to word 5)
    // exp mrt0 v0, v0, v0, v0 done vm        (2-3)
    // s_endpgm                               (4)
    // v_mov_b32_e32 v0, 0                    (5)
    // exp mrt0 v0, v0, v0, v0 done vm        (6-7)
    // s_endpgm                               (8)
    let hex = "bf068000 bf850003 f800180f 00000000 bf810000 7e000280 f800180f 00000000 bf810000";
    assert_eq!(decode(&words(hex)).unwrap().len(), 7);
    let ps = pixel_hlsl(hex);
    assert!(ps.contains("scc = s0 == 0u;"), "{ps}");
    assert!(ps.contains("blk = (scc) ? 5u : 2u;"), "{ps}");
    // Both exits export to the same variable, so the one that ran is returned.
    assert_eq!(
        ps.matches("exp_mrt0 = float4(asfloat(v0)").count(),
        2,
        "{ps}"
    );
    // Each s_endpgm ends the loop, as does the fallback for an unknown block.
    assert_eq!(ps.matches("blk = 0xffffffffu;").count(), 3, "{ps}");
}

#[test]
fn samples_run_for_the_whole_quad() {
    // s_load_dwordx8 s[20:27], s[8:9], 0x20 ; v_cmpx_lt_f32_e32 0, v4 ;
    // image_sample v[0:3], v[4:5], s[20:27], s[36:39] dmask:0xf dim:2D ;
    // exp mrt0 v0, v1, v2, v3 done vm ; s_endpgm
    // A sample's derivatives come from its quad, whatever exec holds, so it is not placed under
    // control flow that depends on exec; only the register writes are.
    let ps = pixel_hlsl("f40c0504 fa000020 7c220880 f0800f08 01250004 f800180f 03020100 bf810000");
    assert!(ps.contains("v0 = exec ? (asuint(r.x)) : v0;"), "{ps}");
    assert!(ps.contains("v3 = exec ? (asuint(r.w)) : v3;"), "{ps}");
    let sample = ps.find(".Sample(").expect("a sample");
    assert!(!ps[..sample].contains("if (exec)"), "{ps}");
}

// ---- Root signature layouts (#715) ---------------------------------------------------------
// The layout rules are measured in docs/research/console-shader-abi.md ("Graphics stages"): root
// arguments are packed 32-bit values in parameter order (table pointer 1, root CBV/SRV/UAV 2,
// constants 1 each); value d is s(8 + d), or byte 4 * d of root data addressed through s0 and the
// low byte of s1. The programs below are our own assembly (llvm-mc, gfx1030), not compiler
// output; the expected lines follow from those rules and each program's comments.

use gfx10_translate::{RootKind, RootLayout, RootParameter, translate_pair_rooted};

/// A table, a root SRV at t3 space 2, two constants at b1 space 0, a root CBV at b2 space 1.
fn mixed_layout(memory_based: bool) -> RootLayout {
    let p = |kind, values, register, space| RootParameter {
        kind,
        values,
        register,
        space,
    };
    RootLayout {
        parameters: vec![
            p(RootKind::Table, 0, 0, 0),
            p(RootKind::Srv, 0, 3, 2),
            p(RootKind::Constants, 2, 1, 0),
            p(RootKind::Cbv, 0, 2, 1),
        ],
        memory_based,
        flags: 0,
    }
}

/// v_mov_b32 v0, 1.0 ; exp mrt0 v0, v0, v0, v0 done vm ; s_endpgm
const FLAT_PS: &str = "7e0002f2 f800180f 00000000 bf810000";

// Root values: 0 table pointer (s8); 1, 2 SRV address (s9, s10); 3, 4 constants (s11, s12);
// 5, 6 CBV address (s13, s14).
//   s0 = s9 ; s1 = s10 | (16 << 16) ; s2 = -1 ; s3 = 0x11014fac      the SRV's descriptor, stride 16
//   buffer_load_dwordx4 v[0:3], v0, s[0:3], 0 idxen                   element v0 (the vertex index)
//   s4 = s13 ; s5 = s14 | (16 << 16) ; s6 = -1 ; s7 = 0x11014fac     the CBV's descriptor
//   s_buffer_load_dwordx4 s[4:7], s[4:7], 0x10                        its bytes 16..31
//   s9 = 0 ; s_load_dwordx4 s[16:19], s[8:9], 0x20                    entry 1 of the table
//   s_buffer_load_dwordx4 s[16:19], s[16:19], 0
//   v0 *= s11 ; v1 *= s12 ; v2 += s4 ; v3 += s16 ; exp pos0 ; s_endpgm
const REGISTER_FORM_VS: &str = "be800309 8801ff0a 00100000 be8203c1 be8303ff 11014fac e0382000 80000000 be84030d 8805ff0e 00100000 \
     be8603c1 be8703ff 11014fac f4280102 fa000010 be890380 f4080404 fa000020 f4280408 fa000000 1000000b 1002020c 06040404 06060610 \
     f80008cf 03020100 bf810000";

#[test]
fn root_layout_register_form() {
    let vs = decode(&words(REGISTER_FORM_VS)).unwrap();
    let ps = decode(&words(FLAT_PS)).unwrap();
    let t = translate_pair_rooted(&vs, &ps, Some(&mixed_layout(false)))
        .unwrap_or_else(|e| panic!("{e}"));
    let h = &t.vs_hlsl;
    let has = |line: &str| assert!(h.contains(line), "missing `{line}` in\n{h}");
    // Each root parameter at the title's own register and space; the table in space 100 + 0.
    has("ByteAddressBuffer rootbuf1 : register(t3, space2);");
    has("cbuffer ROOTC2 : register(b1, space0) { uint rootc2_0; uint rootc2_1; };");
    has("cbuffer ROOTCB3 : register(b2, space1) { uint4 rootcb3[4096]; };");
    has("cbuffer CB1 : register(b1, space100) { uint4 cb1[4096]; };");
    // The SRV read: element v0 of 16 bytes, and v0 on entry is the vertex index.
    has("uint vertex_id : SV_VertexID");
    has("uint v0 = vertex_id;");
    has("rootbuf1.Load((v0 * 16u + 0u) + 0u)");
    has("rootbuf1.Load((v0 * 16u + 0u) + 12u)");
    // The CBV read at byte 16, the constants in their registers, the table entry.
    has("s4 = rootcb3_word(((16u) >> 2) + 0u);");
    has("uint s11 = rootc2_0;");
    has("uint s12 = rootc2_1;");
    has("s16 = cb1_word(0);");
    assert_eq!(t.layout, "USE CB 1\nUSE ROOT 1\nUSE ROOT 2\nUSE ROOT 3\n");
}

#[test]
fn root_layout_decides_what_a_register_holds() {
    let vs = decode(&words(REGISTER_FORM_VS)).unwrap();
    let ps = decode(&words(FLAT_PS)).unwrap();
    // Without a layout every parameter is taken for a table, and this shader is refused.
    assert!(translate_pair(&vs, &ps).is_err());
    // With a layout in which s9 is a table pointer, building a buffer from it is refused too.
    let p = |kind| RootParameter {
        kind,
        values: 0,
        register: 0,
        space: 0,
    };
    let tables = RootLayout {
        parameters: vec![p(RootKind::Table); 7],
        memory_based: false,
        flags: 0,
    };
    assert!(translate_pair_rooted(&vs, &ps, Some(&tables)).is_err());
    // A shader that reads past the root signature is refused: here s9 and s10 are beyond a
    // signature of one table.
    let short = RootLayout {
        parameters: vec![p(RootKind::Table)],
        memory_based: false,
        flags: 0,
    };
    assert!(translate_pair_rooted(&vs, &ps, Some(&short)).is_err());
}

// The same parameters with the root data in memory:
//   s3 = s1 & 0xff ; s2 = s0                           the address of the root data
//   s_load_dwordx2 s[10:11], s[2:3], 0x4               values 1, 2: the SRV address
//   s_load_dwordx2 s[8:9], s[2:3], 0xc                 values 3, 4: the constants
//   s_load_dword s6, s[2:3], 0 ; s7 = 0                value 0: the table pointer
//   s0 = s10 ; s1 = s11 | (4 << 16) ; s2 = -1 ; s3 = 0x11014fac    the SRV's descriptor, stride 4
//   buffer_load_dword v0, v0, s[0:3], 0 idxen
//   s_load_dwordx4 s[16:19], s[6:7], 0x40              entry 2 of the table
//   s_buffer_load_dword s16, s[16:19], 0
//   v1 = s8 * v0 ; v2 = s9 * v0 ; v3 = s16 ; exp pos0 ; s_endpgm
const MEMORY_FORM_VS: &str = "8703ff01 000000ff be820300 f4040281 fa000004 f4040201 fa00000c f4000181 fa000000 be870380 be80030a \
     8801ff0b 00040000 be8203c1 be8303ff 11014fac e0302000 80000000 f4080403 fa000040 f4200408 fa000000 10020008 10040009 7e060210 \
     f80008cf 03020100 bf810000";

#[test]
fn root_layout_memory_form() {
    let vs = decode(&words(MEMORY_FORM_VS)).unwrap();
    let ps = decode(&words(FLAT_PS)).unwrap();
    let t = translate_pair_rooted(&vs, &ps, Some(&mixed_layout(true)))
        .unwrap_or_else(|e| panic!("{e}"));
    let h = &t.vs_hlsl;
    let has = |line: &str| assert!(h.contains(line), "missing `{line}` in\n{h}");
    has("ByteAddressBuffer rootbuf1 : register(t3, space2);");
    has("cbuffer ROOTC2 : register(b1, space0) { uint rootc2_0; uint rootc2_1; };");
    has("cbuffer CB2 : register(b2, space100) { uint4 cb2[4096]; };");
    // The constants are assigned where they are loaded, not on entry: s8 and s9 are ordinary
    // registers in this form.
    has("s8 = rootc2_0;");
    has("s9 = rootc2_1;");
    assert!(!h.contains("uint s8 = rootc2_0;"), "{h}");
    has("rootbuf1.Load((v0 * 4u + 0u) + 0u)");
    has("s16 = cb2_word(0);");
    assert_eq!(t.layout, "USE CB 2\nUSE ROOT 1\nUSE ROOT 2\n");
    // Read as the register form, the same code loads from s0 as from the vertex-buffer table
    // and is refused.
    assert!(translate_pair_rooted(&vs, &ps, Some(&mixed_layout(false))).is_err());
}

#[test]
fn root_buffer_byte_offsets_and_the_vertex_index() {
    // One root SRV at t5 (s8, s9), a byte-addressed buffer (stride 1):
    //   s0 = s8 ; s1 = s9 | (1 << 16) ; s2 = -1 ; s3 = 0x11014fac
    //   v1 = v0 + v0                                     v0 on entry: the vertex index
    //   buffer_load_dwordx3 v[1:3], v1, s[0:3], 8 offen offset:4
    //                                                    three dwords at byte v1 + 8 + 4: the
    //                                                    scalar offset operand and the immediate
    //   v4 = 1.0 ; exp pos0, v1, v2, v3, v4 done ; s_endpgm
    let vs = decode(&words(
        "be800308 8801ff09 00010000 be8203c1 be8303ff 11014fac 4a020100 e03c1004 88000101 7e0802f2 f80008cf 04030201 bf810000",
    ))
    .unwrap();
    let ps = decode(&words(FLAT_PS)).unwrap();
    let layout = RootLayout {
        parameters: vec![RootParameter {
            kind: RootKind::Srv,
            values: 0,
            register: 5,
            space: 0,
        }],
        memory_based: false,
        flags: 0,
    };
    let t = translate_pair_rooted(&vs, &ps, Some(&layout)).unwrap_or_else(|e| panic!("{e}"));
    let h = &t.vs_hlsl;
    assert!(
        h.contains("ByteAddressBuffer rootbuf0 : register(t5, space0);"),
        "{h}"
    );
    assert!(
        h.contains("VSOut main(uint vertex_id : SV_VertexID)"),
        "{h}"
    );
    assert!(h.contains("uint v0 = vertex_id;"), "{h}");
    assert!(h.contains("v1 = v0 + v0;"), "{h}");
    assert!(h.contains("rootbuf0.Load((v1 + 8u + 4u) + 0u)"), "{h}");
    assert!(h.contains("rootbuf0.Load((v1 + 8u + 4u) + 8u)"), "{h}");
    assert_eq!(t.layout, "USE ROOT 0\n");
}

/// image_sample_l, image_sample_b, and image_sample_o on 1D and 1D_ARRAY textures (#718).
/// Encodings from llvm-mc (gfx1030).
#[test]
fn image_sample_forms_and_dimensions() {
    let vs = decode(&words("be842104 f80008cf 07060504 bf810000")).unwrap();
    let ps = decode(&words(
        "f40c0504 fa000020 f40c0704 fa000040 7e0602ff 00000201 f0900100 01250004 f0940120 01270104 f0c00100 01250203 f800080f 00020100 bf810000",
    ))
    .unwrap();
    let t = translate_pair(&vs, &ps).unwrap_or_else(|e| panic!("{e}"));
    let h = &t.ps_hlsl;
    assert!(
        h.contains("Texture1D<float4> tex1 : register(t1, space100);"),
        "{h}"
    );
    assert!(
        h.contains("Texture1DArray<float4> tex2 : register(t2, space100);"),
        "{h}"
    );
    assert!(
        h.contains("tex1.SampleLevel(smp0, asfloat(v4), asfloat(v5))"),
        "{h}"
    );
    assert!(
        h.contains("tex2.SampleBias(smp0, float2(asfloat(v5), asfloat(v6)), asfloat(v4))"),
        "{h}"
    );
    assert!(h.contains("tex1.Sample(smp0, asfloat(v4), 1)"), "{h}");
}

/// image_sample_d, image_load_mip, image_gather4_o, and refusal of comparison (_c) forms (#718).
/// Encodings from llvm-mc (gfx1030).
#[test]
fn image_sample_grad_load_mip_and_gather() {
    let vs = decode(&words("be842104 f80008cf 07060504 bf810000")).unwrap();
    let ps = decode(&words(
        "f40c0504 fa000020 f40c0704 fa000040 7e0402ff 00000102 f0880108 01250104 f0040108 00050a04 f1400128 01070c02 f800080f 0c0a0100 bf810000",
    ))
    .unwrap();
    let t = translate_pair(&vs, &ps).unwrap_or_else(|e| panic!("{e}"));
    let h = &t.ps_hlsl;
    assert!(
        h.contains("Texture2D<float4> tex1 : register(t1, space100);"),
        "{h}"
    );
    assert!(
        h.contains("Texture2DArray<float4> tex2 : register(t2, space100);"),
        "{h}"
    );
    assert!(!h.contains("smpc0"), "{h}");
    assert!(
        h.contains("tex1.SampleGrad(smp0, float2(asfloat(v8), asfloat(v9)), float2(asfloat(v4), asfloat(v5)), float2(asfloat(v6), asfloat(v7)))"),
        "{h}"
    );
    assert!(
        h.contains("tex1.Load(int3(asint(v4), asint(v5), asint(v6)))"),
        "{h}"
    );
    assert!(
        h.contains(
            "tex2.GatherRed(smp0, float3(asfloat(v3), asfloat(v4), asfloat(v5)), int2(2, 1))"
        ),
        "{h}"
    );

    // Comparison (_c) forms stay refused until a comparison sampler is added to the root-signature ABI.
    let ps_cmp_sample = decode(&words(
        "f40c0504 fa000020 f0bc0108 01250004 f800080f 00000000 bf810000",
    ))
    .unwrap();
    let err = translate_pair(&vs, &ps_cmp_sample).unwrap_err();
    assert!(
        err.to_string().contains("comparison sampler"),
        "expected comparison sampler refusal, got: {err}"
    );
    let ps_cmp_gather = decode(&words(
        "f40c0704 fa000040 7e0402ff 00000102 f1600128 01270c02 f800080f 0c0a0100 bf810000",
    ))
    .unwrap();
    let err = translate_pair(&vs, &ps_cmp_gather).unwrap_err();
    assert!(
        err.to_string().contains("comparison sampler"),
        "expected comparison sampler refusal, got: {err}"
    );
}

/// Overwriting a VGPR inside a block clears its tracked `vconst` value (#718).
/// Encodings from llvm-mc (gfx1030).
#[test]
fn vconst_overwrite_clears_constant_offset() {
    let vs = decode(&words("be842104 f80008cf 07060504 bf810000")).unwrap();
    let ps = decode(&words(
        "f40c0504 fa000020 7e0402ff 00000102 7e040304 f0c00f08 01050c02 f800080f 0c0a0100 bf810000",
    ))
    .unwrap();
    let err = translate_pair(&vs, &ps).unwrap_err();
    assert!(
        err.to_string().contains("non-constant"),
        "expected non-constant offset refusal after overwrite, got: {err}"
    );
}

/// Off-address buffer loads (#718). Encodings from llvm-mc (gfx1030).
#[test]
fn off_buffer_loads_translated() {
    let vs = decode(&words("be842104 f80008cf 07060504 bf810000")).unwrap();
    // buffer_load_dword v1, off, s[4:7], 0 offset:8
    let ps = decode(&words(
        "f4080404 fa000020 e0300008 80040100 f800080f 03020100 bf810000",
    ))
    .unwrap();
    let t = translate_pair(&vs, &ps).unwrap_or_else(|e| panic!("{e}"));
    let h = &t.ps_hlsl;
    assert!(h.contains("cb1_word(((8u) >> 2))"), "{h}");
}

/// Typed buffer loads (#822): the bytes of the table entry's buffer, unpacked by the format code
/// in root-constant slot k (b0, space300), slot k being the k-th `USE FMT` line. Encodings from
/// llvm-mc (gfx1030):
///   s_load_dwordx4 s[16:19], s[8:9], 0x20           f4080404 fa000020   (entry 1)
///   s_load_dwordx4 s[20:23], s[8:9], 0x40           f4080504 fa000040   (entry 2)
///   buffer_load_format_x v1, v0, s[16:19], 0 idxen  e0002000 80040100
///   buffer_load_format_xy v[2:3], v0, s[16:19], 0 offen offset:4         e0041004 80040200
///   buffer_load_format_xyzw v[4:7], v[0:1], s[16:19], s3 idxen offen    e00c3000 03040400
///   buffer_load_format_xyz v[8:10], off, s[20:23], 0 offset:12          e008000c 80050800
///   exp mrt0 v1, v2, v3, v4 done                    f800080f 04030201
#[test]
fn typed_buffer_loads_unpack_by_the_format_code() {
    let vs = decode(&words("be842104 f80008cf 07060504 bf810000")).unwrap();
    let ps = decode(&words(
        "f4080404 fa000020 f4080504 fa000040 e0002000 80040100 e0041004 80040200 \
         e00c3000 03040400 e008000c 80050800 f800080f 04030201 bf810000",
    ))
    .unwrap();
    let t = translate_pair(&vs, &ps).unwrap_or_else(|e| panic!("{e}"));
    let h = &t.ps_hlsl;
    // The data is the entries' constant buffers; the codes are root constants.
    assert!(t.layout.contains("USE CB 1\nUSE CB 2\n"), "{}", t.layout);
    assert!(
        t.layout.ends_with("USE FMT 0 1\nUSE FMT 0 2\n"),
        "{}",
        t.layout
    );
    assert!(
        h.contains("cbuffer BXFMT : register(b0, space300) { uint4 bx_fmt[2]; };"),
        "{h}"
    );
    // Entry 1 has slot 0, entry 2 slot 1.
    assert!(
        h.contains("uint4 bx_fmtload1(uint index, uint offset) { uint c = bx_fmt[0][0];"),
        "{h}"
    );
    assert!(
        h.contains("uint4 bx_fmtload2(uint index, uint offset) { uint c = bx_fmt[0][1];"),
        "{h}"
    );
    // Address = index * stride (code bits 15:8) + voffset + soffset + offset.
    assert!(
        h.contains("uint a = index * ((c >> 8) & 255u) + offset;"),
        "{h}"
    );
    // idxen: index v0; offen: byte offset v0 plus 4; idxen offen: v0 and v1 plus s3; off: 12.
    assert!(h.contains("bx_fmtload1(v0, 0u); t0_0 = bx_f.x; }"), "{h}");
    assert!(
        h.contains("bx_fmtload1(0u, v0 + 4u); t1_0 = bx_f.x; t1_1 = bx_f.y; }"),
        "{h}"
    );
    assert!(
        h.contains("bx_fmtload1(v0, v1 + s3 + 0u); t2_0 = bx_f.x; t2_1 = bx_f.y; t2_2 = bx_f.z; t2_3 = bx_f.w; }"),
        "{h}"
    );
    assert!(
        h.contains("bx_fmtload2(0u, 12u); t3_0 = bx_f.x; t3_1 = bx_f.y; t3_2 = bx_f.z; }"),
        "{h}"
    );
    assert!(
        h.contains("v1 = t0_0;") && h.contains("v4 = t2_0;") && h.contains("v10 = t3_2;"),
        "{h}"
    );
}

/// The kinds of the format code, unpacked as the format definitions give them (#822): UNORM is
/// c / (2^bits - 1), 16-bit floats widen with f16tof32, missing components read (0, 0, 1).
#[test]
fn typed_buffer_unpack_follows_the_format_definitions() {
    use gfx10_translate::translate::{
        FORMAT_KIND_8_UNORM, FORMAT_KIND_10_10_10_2_UNORM, FORMAT_KIND_16_FLOAT, FORMAT_KIND_32,
        FORMAT_KIND_RAW, FORMAT_SLOTS, FORMAT_SPACE,
    };
    // The contract d3d12_xs mirrors (console_descriptors.cpp).
    assert_eq!(
        (
            FORMAT_KIND_RAW,
            FORMAT_KIND_32,
            FORMAT_KIND_16_FLOAT,
            FORMAT_KIND_8_UNORM,
            FORMAT_KIND_10_10_10_2_UNORM
        ),
        (0, 1, 2, 3, 4)
    );
    assert_eq!((FORMAT_SPACE, FORMAT_SLOTS), (300, 8));
    let vs = decode(&words("be842104 f80008cf 07060504 bf810000")).unwrap();
    let ps = decode(&words(
        "f4080404 fa000020 e0002000 80040100 f800080f 04030201 bf810000",
    ))
    .unwrap();
    let h = translate_pair(&vs, &ps).unwrap().ps_hlsl;
    for piece in [
        "uint kind = c & 15u;",
        "if (kind == 0u) return w;",
        "if (kind == 2u) r = uint4(asuint(f16tof32(w.x)), asuint(f16tof32(w.x >> 16)), asuint(f16tof32(w.y)), asuint(f16tof32(w.y >> 16)));",
        "if (kind == 3u) r = uint4(asuint(float(w.x & 255u) / 255.0f), asuint(float((w.x >> 8) & 255u) / 255.0f), asuint(float((w.x >> 16) & 255u) / 255.0f), asuint(float(w.x >> 24) / 255.0f));",
        "if (kind == 4u) r = uint4(asuint(float(w.x & 1023u) / 1023.0f), asuint(float((w.x >> 10) & 1023u) / 1023.0f), asuint(float((w.x >> 20) & 1023u) / 1023.0f), asuint(float(w.x >> 30) / 3.0f));",
        "uint comps = (c >> 4) & 7u; if (comps < 2u) r.y = 0u; if (comps < 3u) r.z = 0u;",
        "if (comps < 4u) r.w = (c & 128u) != 0u ? 1u : 0x3f800000u; return r; }",
        // Any byte address: the dword is spliced from two when it is not aligned.
        "uint bx_cbw1(uint a) { uint lo = cb1_word(a >> 2); uint s = (a & 3u) * 8u; return s == 0u ? lo : ((lo >> s) | (cb1_word((a >> 2) + 1u) << (32u - s))); }",
    ] {
        assert!(h.contains(piece), "missing {piece} in {h}");
    }
}

/// A typed load through a descriptor the translator does not trace to a table entry is refused
/// (only table buffers get a format code), as is a ninth typed buffer in one shader. Encodings
/// from llvm-mc (gfx1030).
#[test]
fn typed_buffer_loads_without_a_format_code_are_refused() {
    // s_mov_b32 s0, s4; s_mov_b32 s1, s5; s_mov_b32 s2, -1; s_mov_b32 s3, 0x31014fac;
    // buffer_load_format_xyzw v[4:7], v0, s[0:3], 0 idxen
    let err = refusal(
        Stage::Pixel,
        "be800304 be810305 be8203c1 be8303ff 31014fac e00c2000 80000400 bf810000",
    )
    .unwrap();
    assert!(
        err.contains("typed buffer load") && err.contains("#822"),
        "{err}"
    );
    // Nine table entries (s_load_dwordx4 s[16:19], s[8:9], 32 * k), each read by
    // buffer_load_format_x v1, v0, s[16:19], 0 idxen.
    let mut hex = String::new();
    for k in 1..=9u32 {
        hex.push_str(&format!("f4080404 fa{:06x} e0002000 80040100 ", 32 * k));
    }
    hex.push_str("bf810000");
    let err = refusal(Stage::Pixel, &hex).unwrap();
    assert!(err.contains("more than 8 typed buffers"), "{err}");
}

/// The compute shader of tests/conformance/test_d3d12_console_typed_buffer_formats (#822):
/// table entry 0 (root parameter 0, s4) read by buffer_load_format_xyzw at index v0, written to
/// the root UAV (parameter 1, s[5:6]) at byte v0 * 16. Encodings from llvm-mc (gfx1030).
#[test]
fn typed_buffer_load_in_a_compute_shader() {
    let cs = decode(&words(
        "be880304 be890380 f4080304 fa000000 bf8cc07f e00c2000 80030200 bf8c3f70 340c0084 \
         be800305 be810306 be8203c1 be8303ff 31014fac e0781000 80000206 bf810000",
    ))
    .unwrap();
    let param = |kind| RootParameter {
        kind,
        values: 0,
        register: 0,
        space: 0,
    };
    let root = RootLayout {
        parameters: vec![param(RootKind::Table), param(RootKind::Uav)],
        memory_based: false,
        flags: 0,
    };
    let t = translate_compute_rooted(&cs, [2, 1, 1], Some(&root)).unwrap_or_else(|e| panic!("{e}"));
    assert_eq!(t.layout, "USE CB 0\nUSE FMT 0 0\nUSE ROOT 1\n");
    let h = &t.cs_hlsl;
    assert!(h.contains("uint c = bx_fmt[0][0];"), "{h}");
    assert!(h.contains("bx_fmtload0(v0, 0u)"), "{h}");
    assert!(h.contains("rootbuf1.Store("), "{h}");
}

/// 16-bit interpolation (v_interp_p2_f16) is refused until the result's register half and the
/// packed attribute layout are sourced (#718 review). Encodings from llvm-mc (gfx1030).
#[test]
fn f16_interpolation_refused() {
    let vs = decode(&words(
        "7e080280 f80000cf 04040404 f8000e0f 00000504 bf810000",
    ))
    .unwrap();
    let ps = decode(&words(
        "d7420002 02020000 d75a0002 040a0200 d7430003 040a0100 d75a8003 040e0300 f8000c03 00000002 bf810000",
    ))
    .unwrap();
    let err = translate_pair(&vs, &ps).unwrap_err();
    assert!(
        err.to_string().contains("16-bit interpolation"),
        "expected the 16-bit interpolation refusal, got: {err}"
    );
}

#[test]
fn sampler_table_offsets_use_sixteen_byte_descriptors() {
    let vs = decode(&words("be842104 f80008cf 07060504 bf810000")).unwrap();
    let root = RootLayout {
        parameters: vec![
            RootParameter {
                kind: RootKind::Table,
                values: 0,
                register: 0,
                space: 0,
            };
            2
        ],
        memory_based: false,
        flags: 0,
    };
    for (entry, byte_offset) in [(0, 0xfa00_0000u32), (1, 0xfa00_0010)] {
        // GFX10.3: copy the sampler table pointer, load the texture and then the sampler.
        let ps = decode(&words(&format!(
            "be8c0309 be890380 be8d0380 f40c0004 fa000000 f4080606 {byte_offset:08x} \
             7e0802ff 3fa00000 7e0a02f0 f09c0f08 00c00004 f800080f 03020100 bf810000"
        )))
        .unwrap();
        let translated = translate_pair_rooted(&vs, &ps, Some(&root)).unwrap();
        assert!(translated.ps_hlsl.contains(&format!(
            "SamplerState smp_table1_{entry} : register(s{entry}, space201);"
        )));
        assert!(
            translated
                .ps_hlsl
                .contains(&format!("tex0.SampleLevel(smp_table1_{entry},"))
        );
        assert_eq!(
            translated.layout,
            format!("FETCH 1\nUSE TEX 0\nUSE SMP 1 {entry}\n")
        );
    }
}

/// Compute stage: root UAV buffer_store_dword, s4 root base, group ID after root data, v0 thread ID.
/// Encodings from llvm-mc (gfx1030).
#[test]
fn compute_root_uav_store_and_system_ids() {
    let cs = decode(&words(
        "d7460000 04010c06 be880404 be8a03c1 be8b03ff 31016fac 34000082 e0701000 80020000 bf810000",
    ))
    .unwrap();
    let root = RootLayout {
        parameters: vec![RootParameter {
            kind: RootKind::Uav,
            values: 0,
            register: 0,
            space: 0,
        }],
        memory_based: false,
        flags: 0,
    };
    let t =
        translate_compute_rooted(&cs, [64, 1, 1], Some(&root)).unwrap_or_else(|e| panic!("{e}"));
    let h = &t.cs_hlsl;
    assert!(
        h.contains("RWByteAddressBuffer rootbuf0 : register(u0, space0);"),
        "{h}"
    );
    assert!(h.contains("[numthreads(64, 1, 1)]"), "{h}");
    assert!(h.contains("uint3 bx_gid : SV_GroupID"), "{h}");
    assert!(h.contains("uint3 bx_gtid : SV_GroupThreadID"), "{h}");
    assert!(h.contains("uint s6 = bx_gid.x;"), "{h}");
    assert!(h.contains("uint v0 = bx_gtid.x;"), "{h}");
    assert!(h.contains("rootbuf0.Store((v0 + 0u) + 0u, v0);"), "{h}");
    assert_eq!(t.layout, "USE ROOT 0\n");
    assert_eq!(t.numthreads, [64, 1, 1]);
}

/// Compute stage: table UAV buffer (`USE UAVBUF`) and 2D RWTexture (`USE UAVTEX`, `image_store`).
/// Encodings from llvm-mc (gfx1030).
#[test]
fn compute_table_image_store_and_uav_buffer_store() {
    let cs = decode(&words(
        "be850380 f40c0202 fa000020 f4080402 fa000000 f0201f08 00020200 e0701000 80040200 bf810000",
    ))
    .unwrap();
    let root = RootLayout {
        parameters: vec![RootParameter {
            kind: RootKind::Table,
            values: 0,
            register: 0,
            space: 0,
        }],
        memory_based: false,
        flags: 0,
    };
    let t = translate_compute_rooted(&cs, [8, 8, 1], Some(&root)).unwrap_or_else(|e| panic!("{e}"));
    let h = &t.cs_hlsl;
    assert!(
        h.contains("RWByteAddressBuffer uavbuf0 : register(u0, space100);"),
        "{h}"
    );
    assert!(
        h.contains("RWTexture2D<float4> uavtex1 : register(u1, space100);"),
        "{h}"
    );
    assert!(
        h.contains(
            "uavtex1[uint2(v0, v1)] = float4(asfloat(v2), asfloat(v3), asfloat(v4), asfloat(v5));"
        ),
        "{h}"
    );
    assert!(h.contains("uavbuf0.Store((v0 + 0u) + 0u, v2);"), "{h}");
    assert_eq!(t.layout, "USE UAVBUF 0\nUSE UAVTEX 1\n");
    assert_eq!(Stage::Compute, Stage::Compute);
}

/// Compute stage: LDS (`ds_write_b32`, `s_barrier`, `ds_read2_b32`), wave64 (`v_mbcnt`,
/// `v_cmp_class_f16`, `s_bcnt1` on `vcc_lo`/`vcc_hi`, `v_permlanex16`, `v_readlane`), and
/// buffer atomics (`buffer_atomic_add ... glc` and `buffer_atomic_umax`).
/// Encodings from llvm-mc (gfx1030).
#[test]
fn compute_lds_atomics_and_wave64_ops() {
    let cs = decode(&words(
        "d8340000 00000100 bf8a0000 d8dc2000 02000000 d7650004 020100c1 d7660004 020208c1 \
         7d1e02ff 00007c01 be880f6b be890f6a d7780005 02010101 d760000a 02017f05 \
         be8c0404 be8e03c1 be8f03ff 31016fac e0c84000 80030200 e0e00004 80030300 bf810000",
    ))
    .unwrap();
    let root = RootLayout {
        parameters: vec![RootParameter {
            kind: RootKind::Uav,
            values: 0,
            register: 0,
            space: 0,
        }],
        memory_based: false,
        flags: 0,
    };
    let t =
        translate_compute_rooted(&cs, [64, 1, 1], Some(&root)).unwrap_or_else(|e| panic!("{e}"));
    let h = &t.cs_hlsl;
    assert!(h.contains("groupshared uint bx_lds[7168];"), "{h}");
    assert!(h.contains("groupshared uint bx_w64_data[64];"), "{h}");
    assert!(h.contains("GroupMemoryBarrierWithGroupSync();"), "{h}");
    assert!(h.contains("bx_lds[((v0) >> 2) + 32u]"), "{h}");
    assert!(h.contains("bx_class_f16(0x7c01u, v1)"), "{h}");
    assert!(h.contains("bx_ballot64(vcc, bx_gi)"), "{h}");
    assert!(h.contains("bx_readlane64(v5, 63u, bx_gi)"), "{h}");
    assert!(
        h.contains("rootbuf0.InterlockedAdd(0u, v2, bx_orig); v2 = bx_orig;"),
        "{h}"
    );
    assert!(h.contains("rootbuf0.InterlockedMax(4u, v3);"), "{h}");
}

/// 16-bit packed unsigned integer image coordinates (`a16`) on `image_load` and `image_store`.
/// Encodings from llvm-mc (gfx1030).
#[test]
fn compute_a16_image_load_and_store() {
    let cs = decode(&words(
        "be880304 be890380 f40c0304 fa000000 f40c0504 fa000020 bf8cc07f \
         f0000308 40030200 bf8c3f70 f0200308 40050200 bf810000",
    ))
    .unwrap();
    let root = RootLayout {
        parameters: vec![RootParameter {
            kind: RootKind::Table,
            values: 0,
            register: 0,
            space: 0,
        }],
        memory_based: false,
        flags: 0,
    };
    let t = translate_compute_rooted(&cs, [8, 8, 1], Some(&root)).unwrap_or_else(|e| panic!("{e}"));
    let h = &t.cs_hlsl;
    assert!(
        h.contains("tex0.Load(int3(int(v0 & 0xffffu), int(v0 >> 16), 0))"),
        "{h}"
    );
    assert!(
        h.contains("uavtex1[uint2((v0 & 0xffffu), (v0 >> 16))] = float4(asfloat(v2), asfloat(v3), 0.0f, 0.0f);"),
        "{h}"
    );
    assert!(t.layout.contains("USE TEX 0\n"), "{}", t.layout);
    assert!(t.layout.contains("USE UAVTEX 1\n"), "{}", t.layout);
}

/// SOPK compares and add (`s_cmpk_*`, `s_addk_i32`: SIMM16 sign-extended for the i32 forms,
/// zero-extended for the u32 compares), `v_cvt_f32_f16`, and an indexed table-buffer load with a
/// byte offset. Encodings from llvm-mc (gfx1030); the expected HLSL follows the ISA's definitions.
#[test]
fn sopk_compares_half_conversion_and_indexed_offset_loads() {
    let vs = decode(&words("be842104 f80008cf 07060504 bf810000")).unwrap();
    // s_load_dwordx4 s[16:19], s[8:9], 0x20 (as typed_buffer_loads_refused_off_loads_translated)
    // buffer_load_dword v7, v5, s[16:19], 0 idxen offset:12
    // v_cvt_f32_f16_e32 v18, s0 ; v_cvt_f32_f16_e64 v18, v3
    // s_addk_i32 s1, 0x108 ; s_addk_i32 s1, 0xfff0 ; s_mov_b32 null, 0 (discarded)
    // s_cmpk_eq_i32 s2, 0x400 ; s_cselect_b32 s3, s1, s2
    // s_cmpk_lt_i32 s2, 0xffff ; s_cselect_b32 s3, s1, s2
    // s_cmpk_eq_u32 s2, 0xffff ; s_cselect_b32 s3, s1, s2
    // s_cmpk_gt_u32 s2, 0x8000 ; s_cselect_b32 s3, s1, s2
    let ps = decode(&words(
        "f4080404 fa000020 e030200c 80040705 7e241600 d58b0012 02010103 b7810108 b781fff0 befd0380 \
         b1820400 85030201 b382ffff 85030201 b482ffff 85030201 b5828000 85030201 \
         f800080f 03020100 bf810000",
    ))
    .unwrap();
    let t = translate_pair(&vs, &ps).unwrap_or_else(|e| panic!("{e}"));
    let h = &t.ps_hlsl;
    for expected in [
        "cb1_word((v5 << 2) + 3u)",
        "v18 = asuint(f16tof32(s0 & 0xffffu));",
        "v18 = asuint(f16tof32(v3 & 0xffffu));",
        "s1 = s1 + 264u;",
        "s1 = s1 + 4294967280u;",
        "scc = asint(s2) == 1024;",
        "scc = asint(s2) < -1;",
        "scc = s2 == 65535u;",
        "scc = s2 > 32768u;",
    ] {
        assert!(h.contains(expected), "missing `{expected}` in:\n{h}");
    }
}

/// Scalar operations write SCC, which a later `s_cselect`/`s_cbranch_scc` reads: result != 0 for
/// the logic ops and shifts, signed overflow for `s_add_i32`, borrow for `s_sub_u32`, "the first
/// source was chosen" for min/max. `s_bfe_u32`/`s_bfe_i32` extract `width` bits (S1[22:16]) from
/// bit `offset` (S1[4:0]); `s_ff1`/`v_ffbl` give the lowest set bit or -1. Encodings from llvm-mc
/// (gfx1030); the expected HLSL follows the ISA's definitions.
#[test]
fn scalar_condition_code_and_bit_fields() {
    // s_and_b32 s3, s1, s2 ; s_cselect_b32 s4, s1, s2 ; s_add_i32 s3, s3, s1 ; s_sub_u32 s3, s1, s2
    // s_max_u32 s3, s1, s2 ; s_lshl_b32 s3, s1, s2 ; s_bfe_u32 s5, s1, 0x4000c ; s_bfe_i32 s5, s1, s2
    // s_ff1_i32_b32 s6, s1 ; v_ffbl_b32_e32 v1, v0 ; v_not_b32_e32 v1, v0 ; v_bfrev_b32_e32 v1, v0
    // v_max_i32_e32 v1, v0, v1 ; exp mrt0 ; s_endpgm
    let h = pixel_hlsl(
        "87030201 85040201 81030103 80830201 84830201 8f030201 9385ff01 0004000c 94050201 \
         be861301 7e027500 7e026f00 7e027100 24020300 f800080f 03020100 bf810000",
    );
    for expected in [
        "s3 = (s1 & s2);\n            scc = s3 != 0u;",
        "s4 = scc ? s1 : s2;",
        "scc = ((((s3 ^ (s3 + s1)) & (s1 ^ (s3 + s1))) >> 31) != 0u);\n            s3 = (s3 + s1);",
        "scc = (s2 > s1);\n            s3 = (s1 - s2);",
        "scc = (s1 > s2);\n            s3 = max(s1, s2);",
        "s3 = s1 << (s2 & 31u);\n            scc = s3 != 0u;",
        "s5 = bx_bfe_u(s1, 0x4000cu);\n            scc = s5 != 0u;",
        "s5 = bx_bfe_i(s1, s2);",
        "s6 = firstbitlow(s1);",
        "v1 = firstbitlow(v0);",
        "v1 = ~v0;",
        "v1 = reversebits(v0);",
        "v1 = (uint)max((int)v0, (int)v1);",
    ] {
        assert!(h.contains(expected), "missing `{expected}` in:\n{h}");
    }
}

/// Multi-wave compute structured control flow (`[numthreads(128,1,1)]` with `s_barrier` guards
/// non-sync statements under `if (bx_run)` and bounds the block loop), plus `ds_swizzle_b32`,
/// `s_wqm_b64` in compute, ternary `v_min3_u32` / `v_max3_i32` / `v_med3_u32`, `v_fma_legacy_f32`,
/// and `v_cndmask_b32` with float source modifiers. Encodings from llvm-mc (gfx1030, +wavefrontsize64).
#[test]
fn multi_wave_compute_barrier_swizzle_wqm_and_ternary_ops() {
    let cs = decode(&words(
        "bf068004 bf85000d d8d4801f 02000000 be8a0a7e d5530003 040a0300 d5550004 040a0300 \
         d5590005 040a0300 d5400006 040a0300 d5010207 202a0300 bf8a0000 be800305 be810306 \
         be8203c1 be8303ff 31014fac e0701000 80000700 bf810000",
    ))
    .unwrap();
    let root = RootLayout {
        parameters: vec![
            RootParameter {
                kind: RootKind::Constants,
                values: 1,
                register: 0,
                space: 0,
            },
            RootParameter {
                kind: RootKind::Uav,
                values: 0,
                register: 0,
                space: 0,
            },
        ],
        memory_based: false,
        flags: 0,
    };
    let t =
        translate_compute_rooted(&cs, [128, 1, 1], Some(&root)).unwrap_or_else(|e| panic!("{e}"));
    let h = &t.cs_hlsl;
    for expected in [
        "while (++bx_iter < 65536u)",
        "uint bx_cur = bx_group_min(blk, bx_gi);",
        // ds_swizzle_b32 v2, v0 offset:0x801f: offset[15] set is the quad mode (RDNA 2 ISA), lane k
        // of each quad reading lane offset[2k+1:2k]: 3, 3, 1, 0. An inactive source reads 0.
        "uint bx_sl = (((bx_gi & 63u) & ~3u) | ((0x1fu >> (((bx_gi & 63u) & 3u) << 1)) & 3u));",
        "if (exec) { v2 = bx_sv ? bx_sw : 0u; }",
        "uint2 bx_qb = bx_ballot64(exec, bx_gi);",
        "if (bx_run) { m10 = ((bx_qw >> (bx_ql & 28u)) & 0xfu) != 0u; scc = (bx_qb.x | bx_qb.y) != 0u; }",
        "if (!bx_run) { exec = false; }",
        "if (exec) {\n                v3 = min(min(v0, v1), v2);",
        "if (exec) {\n                v4 = (uint)max(max((int)v0, (int)v1), (int)v2);",
        "if (exec) {\n                v5 = max(min(v0, v1), min(max(v0, v1), v2));",
        "((asfloat(v0)) == 0.0f || (asfloat(v1)) == 0.0f) ? (asfloat(v2)) : mad(asfloat(v0), asfloat(v1), asfloat(v2))",
        "asuint(m10 ? (asfloat((asuint(abs(asfloat(v1)))))) : (asfloat((asuint(-asfloat(v0))))))",
    ] {
        assert!(h.contains(expected), "missing `{expected}` in:\n{h}");
    }
}

/// Descriptor indexing: an 8-dword texture descriptor loaded from a root table at a byte offset the
/// shader computes (`s_load_dwordx8 s[12:19], s[8:9], s10`) is entry `s10 / 32` of that table (a
/// console CBV/SRV/UAV descriptor is 32 bytes), read from the texture slots (2 + 4e) of the
/// table's array slice, with the entry clamped to the slice's trailing null entry, and named in a
/// `USE TEXARR` layout line. Encodings from llvm-mc (gfx1030).
#[test]
fn a_texture_at_a_computed_table_entry_is_read_from_an_array() {
    let root = RootLayout {
        parameters: vec![
            RootParameter {
                kind: RootKind::Table,
                values: 0,
                register: 0,
                space: 0,
            },
            RootParameter {
                kind: RootKind::Constants,
                values: 1,
                register: 0,
                space: 0,
            },
            RootParameter {
                kind: RootKind::Uav,
                values: 0,
                register: 0,
                space: 0,
            },
        ],
        memory_based: false,
        flags: 0,
    };
    // s_mov_b32 s8, s4; s_mov_b32 s9, 0; s_lshl_b32 s10, s5, 5; s_load_dwordx8 s[12:19], s[8:9], s10;
    // v_mov_b32 v1, 0; v_mov_b32 v2, 0; image_load v[4:7], v[1:2], s[12:19] dmask:0xf dim:2D unorm;
    // s[20:23] = {s6, s7, -1, 0x31014fac}; v_mov_b32 v3, 0; buffer_store_dwordx4 v[4:7], v3, s[20:23], 0 offen
    let cs = decode(&words(
        "be880304 be890380 8f0a8505 f40c0304 14000000 7e020280 7e040280 bf8cc07f f0001f08 00030401 \
         be940306 be950307 be9603c1 be9703ff 31014fac 7e060280 bf8c3f70 e0781000 80050403 bf810000",
    ))
    .unwrap();
    let t = translate_compute_rooted(&cs, [1, 1, 1], Some(&root)).unwrap_or_else(|e| panic!("{e}"));
    let h = &t.cs_hlsl;
    for expected in [
        "Texture2D<float4> texarr0_2d[] : register(t0, space400);",
        "ByteAddressBuffer bxarrmeta0 : register(t0, space700);",
        "uint bx_arre0(uint i) { uint n = bxarrmeta0.Load(0u); return min(i, n); }",
        "s12 = s10 >> 5;",
        "texarr0_2d[bx_arre0(s12) * 4u].Load(",
    ] {
        assert!(h.contains(expected), "missing `{expected}` in:\n{h}");
    }
    assert!(t.layout.contains("USE TEXARR 0 1\n"), "{}", t.layout);
    assert!(!t.layout.contains("USE BUFARR"), "{}", t.layout);
    // The same load into 4 dwords, never read, is no error (a sampler or buffer descriptor).
    let err = refusal(Stage::Pixel, "f4080304 14000000 bf810000");
    assert_eq!(err, None);
}

/// Descriptor indexing of buffers (#822): a 4-dword buffer descriptor loaded from a root table at a
/// byte offset the shader computes (`s_load_dwordx4 s[20:23], s[24:25], s11`) is entry `s11 / 32`.
/// A typed load (`buffer_load_format_xyzw`, idxen) unpacks element v3 by the entry's format code; a
/// raw load (`buffer_load_dword`, offen) and a scalar load (`s_buffer_load_dword`) read its bytes;
/// all three through the buffer slots (3 + 2e) of the table's array slice, whose metadata holds each
/// entry's format code and stride. The same program reads a texture at another computed entry.
/// Encodings from llvm-mc (gfx1030); it is the program of test_d3d12_console_computed_descriptors.
#[test]
fn buffers_at_computed_table_entries_are_read_from_an_array() {
    let root = RootLayout {
        parameters: vec![
            RootParameter {
                kind: RootKind::Table,
                values: 0,
                register: 0,
                space: 0,
            },
            RootParameter {
                kind: RootKind::Constants,
                values: 3,
                register: 0,
                space: 0,
            },
            RootParameter {
                kind: RootKind::Uav,
                values: 0,
                register: 0,
                space: 0,
            },
        ],
        memory_based: false,
        flags: 0,
    };
    let cs = decode(&words(
        "be980304 be990380 8f0a8505 8f0b8506 f40c030c 14000000 f408050c 16000000 7e020280 7e040280 \
         7e060207 7e1a0280 bf8cc07f f0001f08 00030401 e00c2000 80050803 e0301000 80050c0d f420068a \
         fa000000 be9c0308 be9d0309 be9e03c1 be9f03ff 31014fac bf8c0070 7e1c021a e0781000 8007040d \
         e0781010 8007080d e0701020 80070c0d e0701024 80070e0d bf810000",
    ))
    .unwrap();
    let t = translate_compute_rooted(&cs, [1, 1, 1], Some(&root)).unwrap_or_else(|e| panic!("{e}"));
    let h = &t.cs_hlsl;
    for expected in [
        "ByteAddressBuffer bxbufarr0[] : register(t0, space600);",
        "ByteAddressBuffer bxarrmeta0 : register(t0, space700);",
        "s20 = s11 >> 5;",
        "s12 = s10 >> 5;",
        // Buffer slot 3 + 2e is element 2e + 1 of the array, which starts at slot 2.
        "bxbufarr0[bx_arre0(i) * 4u].Load(a & ~3u)",
        // Entry e's format code and stride: metadata words 1 + 2e and 2 + 2e.
        "bxarrmeta0.Load(4u + 8u * bx_arre0(i))",
        "bxarrmeta0.Load(8u + 8u * bx_arre0(i))",
        "bx_arrfmt0(s20, (v3), (0u))",
        "bx_arrb0(s20, (0u) * bx_arrstride0(s20) + (v13 + 0u) + 0u)",
        "s26 = bx_arrw0(s20, ((0u) & ~3u) + 0u);",
        "texarr0_2d[bx_arre0(s12) * 4u].Load(",
    ] {
        assert!(h.contains(expected), "missing `{expected}` in:\n{h}");
    }
    assert!(t.layout.contains("USE TEXARR 0 1\n"), "{}", t.layout);
    assert!(t.layout.contains("USE BUFARR 0\n"), "{}", t.layout);
    // A store through a buffer at a computed entry is not translated (no UAV arrays).
    // s_load_dwordx4 s[20:23], s[8:9], s11; v_mov_b32 v13, 0; buffer_store_dword v13, v13, s[20:23], 0 offen
    let err = refusal(
        Stage::Compute,
        "f4080504 16000000 7e1a0280 e0701000 80050d0d bf810000",
    );
    assert!(
        err.as_deref()
            .is_some_and(|e| e.contains("buffer_store_dword")),
        "{err:?}"
    );
}

/// Pixel shader outputs (RDNA 2 ISA, "EXP Fields": target 0-7 is MRT 0..7, 8 is Z, 9 the null
/// export with no data). Each color target exported becomes its SV_Target; a Z export with only
/// VSRC0 enabled becomes SV_Depth; a shader exporting only to the null target has no outputs.
/// Encodings from llvm-mc (gfx1030).
#[test]
fn pixel_outputs_follow_the_export_targets() {
    let ps = |hex: &str| {
        let insts = decode(&words(hex)).unwrap();
        let mut t = Translator::new(Stage::Pixel);
        t.run(&insts).unwrap_or_else(|e| panic!("{e}"));
        gfx10_translate::translate::build_ps(&t, &[])
    };
    // exp mrt0, v0, v0, v0, v0; exp mrt2, v1, v1, v1, v1 done vm
    let h = ps("f800000f 00000000 f800182f 01010101 bf810000").unwrap();
    assert!(
        h.contains("void main(float4 pos : SV_Position, out float4 bx_o0 : SV_Target0, out float4 bx_o2 : SV_Target2) {"),
        "{h}"
    );
    assert!(
        h.contains("bx_o0 = float4(exp0_mrt0.x, exp0_mrt0.y, exp0_mrt0.z, exp0_mrt0.w);"),
        "{h}"
    );
    assert!(
        h.contains("bx_o2 = float4(exp1_mrt2.x, exp1_mrt2.y, exp1_mrt2.z, exp1_mrt2.w);"),
        "{h}"
    );
    // exp mrtz, v0, off, off, off done vm
    let h = ps("f8001881 00000000 bf810000").unwrap();
    assert!(
        h.contains("void main(float4 pos : SV_Position, out float bx_depth : SV_Depth) {"),
        "{h}"
    );
    assert!(
        h.contains("float4 exp0_mrtz = float4(asfloat(v0), 0.0f, 0.0f, 0.0f);"),
        "{h}"
    );
    assert!(h.contains("bx_depth = exp0_mrtz.x;"), "{h}");
    // v_cmpx_lt_f32_e32 0, v0; exp null, off, off, off, off done vm: lanes outside exec are discarded.
    let h = ps("7c220080 f8001890 00000000 bf810000").unwrap();
    assert!(h.contains("void main(float4 pos : SV_Position) {"), "{h}");
    assert!(h.contains("if (!exec) discard;"), "{h}");
    // A single mrt0 export keeps the plain form.
    let h = ps("f800180f 00000000 bf810000").unwrap();
    assert!(
        h.contains("float4 main(float4 pos : SV_Position) : SV_Target0 {"),
        "{h}"
    );
    // exp mrtz, v0, v1, off, off done vm: stencil is not translated.
    assert!(
        refusal(Stage::Pixel, "f8001883 00000100 bf810000")
            .unwrap()
            .contains("only a depth export to mrtz")
    );
}

/// A register that held a saved exec mask and is then overwritten by a scalar memory load holds
/// data: `s_and_b32` on it is an integer AND, not a mask operation. Encodings from llvm-mc.
#[test]
fn a_scalar_load_ends_a_registers_mask() {
    // s_load_dwordx4 s[0:3], s[8:9], 0x0; v_cmp_lt_f32_e64 s4, 0, v0; s_and_saveexec_b32 s12, s4;
    // v_mov_b32 v1, 1.0; s_mov_b32 exec_lo, s12; s_buffer_load_dword s12, s[0:3], 0x10;
    // s_and_b32 s5, s12, 8; v_mov_b32 v2, s5; exp mrt0, v1, v2, v1, v1 done vm
    let h = pixel_hlsl(
        "f4080004 fa000000 d4010004 02020080 be8c3c04 7e0202f2 befe030c bf8cc07f f4200300 \
         fa000010 bf8cc07f 8705880c 7e040205 f800180f 01010201 bf810000",
    );
    assert!(h.contains("s12 = cb0_word(4);"), "{h}");
    assert!(h.contains("s5 = (s12 & 8u);"), "{h}");
}

/// `v_mad_u32_u24`, `v_mad_i32_i24` and `v_perm_b32` (RDNA 2 ISA VOP3 323, 322, 836): the
/// expressions each instruction becomes (`v_mad_u32_u24` and `v_perm_b32` came with #848). The values they give are checked on the GPU by
/// test_d3d12_console_alu_ops. Encodings from llvm-mc (gfx1030).
#[test]
fn twenty_four_bit_mads_and_byte_permute() {
    let root = RootLayout {
        parameters: vec![RootParameter {
            kind: RootKind::Uav,
            values: 0,
            register: 0,
            space: 0,
        }],
        memory_based: false,
        flags: 0,
    };
    let cs = decode(&words(
        "d744000a 04120702 d543000c 021e0702 d542000d 03fd0b02 00000064 bf810000",
    ))
    .unwrap();
    let t =
        translate_compute_rooted(&cs, [64, 1, 1], Some(&root)).unwrap_or_else(|e| panic!("{e}"));
    let h = &t.cs_hlsl;
    for expected in [
        // v_perm_b32 v10, v2, v3, v4: bytes of {S0, S1} chosen by S2.
        "v10 = bx_perm(v2, v3, v4);",
        "uint bx_perm(uint s0, uint s1, uint sel)",
        // v_mad_u32_u24 v12, v2, v3, 7: S0[23:0] * S1[23:0] + S2.
        "v12 = (((v2 & 0xffffffu) * (v3 & 0xffffffu)) + 7u);",
        // v_mad_i32_i24 v13, v2, 5, 0x64: the 24-bit sources sign-extended.
        "v13 = (uint)((((int)(v2 << 8u)) >> 8) * (((int)(5u << 8u)) >> 8) + (int)0x64u);",
    ] {
        assert!(h.contains(expected), "missing `{expected}` in:\n{h}");
    }
}

/// `v_permlane16_b32` / `v_permlanex16_b32` in a pixel shader: read in uniform control flow with
/// `WaveReadLaneAt`; without FI an inactive source keeps the destination, or with BOUND_CTRL
/// (op_sel[1]) reads 0 (RDNA 2 ISA VOP3 887, 888). The lane each lane reads is checked against
/// the guide's examples in the crate's unit tests. Encodings from llvm-mc (gfx1030).
#[test]
fn pixel_permlanes_read_other_lanes_outside_exec() {
    // v_cmpx_lt_f32_e32 0, v0; v_permlanex16_b32 v1, v0, 0, 0;
    // v_permlane16_b32 v2, v0, s0, s1 op_sel:[0,1]; exp mrt0, v1, v2, v1, v1 done vm
    let h = pixel_hlsl("7c220080 d7780001 02010100 d7771002 00040100 f800180f 01010201 bf810000");
    for expected in [
        "uint bx_pv = WaveReadLaneAt(v0, bx_psrc);",
        "if (exec && bx_pa) { v1 = bx_pv; }",
        "if (!bx_pa) { bx_pv = 0u; }",
        "if (exec) { v2 = bx_pv; }",
    ] {
        assert!(h.contains(expected), "missing `{expected}` in:\n{h}");
    }
    assert!(!h.contains("if (exec) {\n                {"), "{h}");
}

/// `ds_swizzle_b32` in a pixel shader (RDNA 2 ISA, "DS_SWIZZLE_B32 Details"). The destination is
/// the instruction's vdst and the source its address VGPR. Quad mode (offset[15] set) reads
/// within each group of 4 lanes, which in a pixel shader is the 2x2 quad: a broadcast of lane k is
/// `QuadReadLaneAt(v, k)`; a per-lane pattern picks among the four. The 32-lane mask mode reads
/// with `WaveReadLaneAt`. Under a changed `exec` the write follows `exec` and an inactive source
/// reads 0. Encodings from llvm-mc (gfx1030).
#[test]
fn pixel_ds_swizzle_reads_the_lane_the_offset_names() {
    let tail = "f800180f 01010101 bf810000";
    // ds_swizzle_b32 v1, v0 offset:swizzle(QUAD_PERM,1,1,1,1)
    let h = pixel_hlsl(&format!("d8d48055 01000000 {tail}"));
    assert!(h.contains("v1 = QuadReadLaneAt(v0, 1u);"), "{h}");
    // ds_swizzle_b32 v1, v0 offset:swizzle(QUAD_PERM,3,2,1,0)
    let h = pixel_hlsl(&format!("d8d4801b 01000000 {tail}"));
    assert!(
        h.contains("v1 = uint4(QuadReadLaneAt(v0, 0u), QuadReadLaneAt(v0, 1u), QuadReadLaneAt(v0, 2u), QuadReadLaneAt(v0, 3u))[(0x1bu >> ((WaveGetLaneIndex() & 3u) << 1)) & 3u];"),
        "{h}"
    );
    // ds_swizzle_b32 v1, v0 offset:swizzle(SWAP,16): xor 0x10, or 0, and 0x1f.
    let h = pixel_hlsl(&format!("d8d4401f 01000000 {tail}"));
    assert!(
        h.contains("v1 = WaveReadLaneAt(v0, ((WaveGetLaneIndex() & ~31u) | (((WaveGetLaneIndex() & 31u) | 0u) ^ 16u)));"),
        "{h}"
    );
    // v_cmpx_lt_f32_e32 0, v0; then the broadcast: computed for every lane, written where exec.
    let h = pixel_hlsl(&format!("7c220080 d8d48055 01000000 {tail}"));
    assert!(
        h.contains("{ uint bx_sw = QuadReadLaneAt(v0, 1u); bool bx_sv = QuadReadLaneAt((exec ? 1u : 0u), 1u) != 0u; if (exec) { v1 = bx_sv ? bx_sw : 0u; } }"),
        "{h}"
    );
    assert!(
        !h.contains("if (exec) {\n                { uint bx_sw"),
        "{h}"
    );
    // ds_swizzle_b32 v1, v0 offset:swizzle(FFT,0): not translated.
    assert!(
        refusal(Stage::Pixel, &format!("d8d4e000 01000000 {tail}"))
            .unwrap()
            .contains("FFT and rotate")
    );
}

/// A mesh shader of the project's own in the form the console compiler gives every mesh shader
/// of the target build (`Translator::with_mesh`): thread index from `v_mbcnt` and the wave index
/// in `s3`, group index from `v5`, thread 0 sends GS_ALLOC_REQ (`m0 = 1 << 12 | 3`: three
/// vertices, one triangle), thread 0 exports triangle (0, 1, 2) and threads 0..2 a vertex each.
/// Encodings from llvm-mc (gfx1030, +wavefrontsize64).
const MESH_TRIANGLE: &str = "d7650000 020100c1 d7660000 020200c1 9381ff03 00040018 d7460000 \
04010c01 7e000505 90008700 b0021003 be84047e 7da40080 bf880002 befc0302 bf900009 befe0404 \
7d880081 be86246a bf880004 7e0202ff 00200400 f8000941 00000001 befe0404 7da80083 bf880008 \
7e040d00 7e060c00 7e080280 7e0c02f2 f80008cf 06040302 f800020f 06040203 bf810000";

/// v_interp_p1/p2 of attr0.x, exported to mrt0 (llvm-mc, gfx1030).
const PS_ATTR0: &str = "c8080000 c8090001 f800180f 02020202 bf810000";

/// A depth-only mesh pass (no pixel shader): the mesh shader alone, no pixel-shader HLSL, and its
/// layout lines are the mesh shader's.
#[test]
fn mesh_shader_without_pixel_shader() {
    use gfx10_translate::translate_mesh_pair_rooted;
    let ms = decode(&words(MESH_TRIANGLE)).unwrap();
    let t = translate_mesh_pair_rooted(&ms, None, [128, 1, 1], 128, 128, None)
        .unwrap_or_else(|e| panic!("{e}"));
    assert!(
        t.ms_hlsl.contains("SetMeshOutputCounts(bx_nv, bx_np);"),
        "{}",
        t.ms_hlsl
    );
    assert!(t.ps_hlsl.is_empty());
    let with_ps = translate_mesh_pair_rooted(
        &ms,
        Some(&decode(&words(PS_ATTR0)).unwrap()),
        [128, 1, 1],
        128,
        128,
        None,
    )
    .unwrap_or_else(|e| panic!("{e}"));
    assert!(!t.ms_hlsl.contains("float4 param0 : PARAM0"));
    assert!(with_ps.ms_hlsl.contains("float4 param0 : PARAM0"));
    assert!(with_ps.ps_hlsl.contains("float4 attr0 : PARAM0"));
}

/// The mesh stage reads table entry 1 (s16); the pixel stage reads entry 0 (s8).
/// Both use an unformatted descriptor and take the format from the pipeline's root constants.
#[test]
fn mesh_pipeline_shares_typed_buffer_format_slots() {
    use gfx10_translate::translate_mesh_pair_rooted;
    let load = |table, offset| {
        format!("{table} be930380 f4080509 {offset} 7e280280 bf8cc07f e0002000 80051514 bf8c3f70")
    };
    let ms = decode(&words(&format!(
        "{} {MESH_TRIANGLE}",
        load("be920310", "fa000020")
    )))
    .unwrap();
    let ps = decode(&words(&format!(
        "{} f800180f 15151515 bf810000",
        load("be920308", "fa000000")
    )))
    .unwrap();
    let root = RootLayout {
        parameters: vec![RootParameter {
            kind: RootKind::Table,
            values: 0,
            register: 0,
            space: 0,
        }],
        memory_based: false,
        ..RootLayout::default()
    };
    let translate = |ps| translate_mesh_pair_rooted(&ms, ps, [128, 1, 1], 128, 128, Some(&root));
    let linked = translate(Some(&ps)).unwrap();
    assert_eq!(
        linked.layout,
        "USE CB 0\nUSE CB 1\nUSE FMT 0 0\nUSE FMT 0 1\n"
    );
    assert!(linked.ms_hlsl.contains("uint c = bx_fmt[0][1];"));
    assert!(linked.ps_hlsl.contains("uint c = bx_fmt[0][0];"));
    let depth = translate(None).unwrap();
    assert_eq!(depth.layout, "USE CB 1\nUSE FMT 0 1\n");
    assert!(depth.ms_hlsl.contains("uint c = bx_fmt[0][0];"));
}

#[test]
fn mesh_shader_entry_registers_allocation_and_exports() {
    use gfx10_translate::translate_mesh_pair_rooted;
    let ms = decode(&words(MESH_TRIANGLE)).unwrap();
    let ps = decode(&words(PS_ATTR0)).unwrap();
    let t = translate_mesh_pair_rooted(&ms, Some(&ps), [128, 1, 1], 128, 128, None)
        .unwrap_or_else(|e| panic!("{e}"));
    let h = &t.ms_hlsl;
    for expected in [
        "struct MSOut { float4 pos : SV_Position; float4 param0 : PARAM0; };",
        "[outputtopology(\"triangle\")]",
        "[numthreads(128, 1, 1)]",
        "void main(uint bx_gi : SV_GroupIndex, uint3 bx_gid : SV_GroupID, out vertices MSOut bx_verts[128], out indices uint3 bx_tris[128]) {",
        // Entry: wave index in s3 bits 27:24, group index above bit 7 of v5.
        "uint s3 = (bx_gi >> 6) << 24;",
        "uint v5 = (bx_gid.x << 7) | (bx_gi & 127u);",
        // GS_ALLOC_REQ takes m0.
        "bx_m0 = s2;",
        "bx_ms_alloc = bx_m0;",
        // Exports only from lanes in exec.
        "if (exec) { bx_ms_prim = v1; bx_ms_has_prim = true; }",
        "if (exec) { exp_pos0 = float4(asfloat(v2), asfloat(v3), asfloat(v4), asfloat(v6)); }",
        "if (exec) { exp_param0 = float4(asfloat(v3), asfloat(v2), asfloat(v4), asfloat(v6)); }",
        // s_and_saveexec_b64: a wave not at this block keeps its saved mask and SCC.
        "{ bool old_exec = exec; bool bx_ne = exec && vcc; bool bx_sc = bx_any64(bx_ne, bx_gi); if (bx_run) { exec = bx_ne; m6 = old_exec; scc = bx_sc; } }",
        // Counts: vertices in bits 11:0, primitives from bit 12.
        "uint bx_nv = min(bx_ms_alloc & 0xfffu, 128u);",
        "uint bx_np = min((bx_ms_alloc >> 12) & 0xfffu, 128u);",
        "SetMeshOutputCounts(bx_nv, bx_np);",
        "bx_verts[bx_gi].pos = float4(exp_pos0.x, exp_pos0.y, exp_pos0.z, exp_pos0.w);",
        "bx_verts[bx_gi].param0 = float4(exp_param0.x, exp_param0.y, exp_param0.z, exp_param0.w);",
        // Indices in bits 8:0, 18:10 and 28:20; bit 31 a null primitive.
        "uint3 bx_idx = uint3(bx_ms_prim & 0x1ffu, (bx_ms_prim >> 10) & 0x1ffu, (bx_ms_prim >> 20) & 0x1ffu);",
        "bool bx_null = !bx_ms_has_prim || (bx_ms_prim >> 31) != 0u || any(bx_idx >= bx_nv);",
    ] {
        assert!(h.contains(expected), "missing `{expected}` in:\n{h}");
    }
    // The allocation is set and outputs written after the group has run, in uniform control flow.
    let run_end = h.rfind("GroupMemoryBarrierWithGroupSync();").unwrap();
    assert!(h.find("SetMeshOutputCounts").unwrap() > run_end, "{h}");
    assert!(h.find("bx_verts[bx_gi]").unwrap() > run_end, "{h}");
    assert!(t.ps_hlsl.contains("float4 attr0 : PARAM0"), "{}", t.ps_hlsl);
    assert_eq!(t.layout, "");
}

#[test]
fn mesh_shader_refusals() {
    use gfx10_translate::translate::build_ms;
    use gfx10_translate::translate_mesh_pair_rooted;
    let ms = decode(&words(MESH_TRIANGLE)).unwrap();
    let ps = decode(&words(PS_ATTR0)).unwrap();
    // GS_ALLOC_REQ outside a mesh shader.
    assert_eq!(
        refusal(Stage::Vertex, "befc0302 bf900009 bf810000").as_deref(),
        Some("instruction 's_sendmsg 9'")
    );
    // A message other than GS_ALLOC_REQ (3: GS done).
    let other = decode(&words("befc0302 bf900003 bf810000")).unwrap();
    let mut t = Translator::with_mesh([128, 1, 1], 128, 128, None);
    assert_eq!(
        t.run(&other).unwrap_err().0,
        "instruction 's_sendmsg 3'".to_string()
    );
    // exp pos1 (the misc vector) is not modelled: v_mov_b32 v0, 0; exp pos1 v0, v0, v0, v0 done.
    let pos1 = decode(&words("7e000280 f80008df 00000000 bf810000")).unwrap();
    let mut t = Translator::with_mesh([128, 1, 1], 128, 128, None);
    assert!(
        t.run(&pos1)
            .unwrap_err()
            .0
            .starts_with("mesh export to pos1")
    );
    // No allocation sent: exp pos0 and prim only.
    let no_alloc = decode(&words(
        "7e000280 f80008cf 00000000 f8000941 00000000 bf810000",
    ))
    .unwrap();
    let mut t = Translator::with_mesh([128, 1, 1], 128, 128, None);
    t.run(&no_alloc).unwrap();
    assert!(build_ms(&t).unwrap_err().0.contains("no output allocation"));
    // More threads than D3D12 allows, and more outputs than threads.
    assert!(
        translate_mesh_pair_rooted(&ms, Some(&ps), [256, 1, 1], 128, 128, None)
            .unwrap_err()
            .0
            .contains("D3D12 allows 128")
    );
    assert!(
        translate_mesh_pair_rooted(&ms, Some(&ps), [64, 1, 1], 128, 128, None)
            .unwrap_err()
            .0
            .contains("from 64 threads")
    );
}

/// Instructions the target build's mesh shaders use, from the RDNA 2 ISA definitions (encodings
/// from llvm-mc, gfx1030): v_mad_u32_u24 (24-bit operands, low 32 bits of the sum), v_perm_b32
/// (byte select), and the data forms of s_bitset1_b32 and s_not_b32.
#[test]
fn mad_u24_perm_bitset1_and_not() {
    let h = pixel_hlsl(
        "d5430000 040e0501 d7440000 03fe0501 0c060500 be801d01 be800701 f800180f 00000000 bf810000",
    );
    for expected in [
        "v0 = (((v1 & 0xffffffu) * (v2 & 0xffffffu)) + v3);",
        "v0 = bx_perm(v1, v2, 0xc060500u);",
        "s0 = s0 | (1u << (s1 & 31u));",
        "s0 = ~s1;",
        // Selectors 0-3 read S1, 4-7 S0; 8-11 replicate bit 15 or 31 of S1 or S0; 12 is zero.
        "uint bx_perm_byte(uint s0, uint s1, uint b) { if (b < 4u) return (s1 >> (b * 8u)) & 0xffu;",
        "if (b < 8u) return (s0 >> ((b - 4u) * 8u)) & 0xffu;",
        "if (b < 12u) return (((b < 10u ? s1 : s0) >> (((b - 8u) & 1u) * 16u + 15u)) & 1u) * 0xffu;",
        "return (b == 12u) ? 0u : 0xffu; }",
    ] {
        assert!(h.contains(expected), "missing `{expected}` in:\n{h}");
    }
}

/// In a compute group of several waves (run in lockstep), `s_and_saveexec_b64` at a block one wave
/// has branched past must not write that wave's saved mask or SCC (RDNA 2 ISA S_AND_SAVEEXEC_B64:
/// D = EXEC, EXEC = S0 & EXEC, SCC = EXEC != 0, for the wave that executes it). The GPU behaviour
/// is checked by test_d3d12_console_wave_masks. Encodings from llvm-mc (gfx1030, +wavefrontsize64).
#[test]
fn compute_saveexec_writes_only_the_waves_at_its_block() {
    let root = RootLayout {
        parameters: vec![RootParameter {
            kind: RootKind::Uav,
            values: 0,
            register: 0,
            space: 0,
        }],
        memory_based: false,
        flags: 0,
    };
    // s_mov_b64 s[12:13], exec; v_cmp_gt_u32 vcc, 64, v0; s_and_saveexec_b64 s[10:11], vcc;
    // s_cbranch_execz 3; v_cmp_gt_u32 vcc, 32, v0; s_and_saveexec_b64 s[12:13], vcc;
    // s_or_b64 exec, exec, s[12:13]; s_or_b64 exec, exec, s[10:11]; s_mov_b64 exec, s[12:13]; ...
    let cs = decode(&words(
        "be8c047e 7d8800c0 be8a246a bf880003 7d8800a0 be8c246a 88fe0c7e 88fe0a7e befe040c be800304 \
         be810305 be8203c1 be8303ff 31014fac 34020082 4a040081 e0701000 80000201 bf810000",
    ))
    .unwrap();
    let t =
        translate_compute_rooted(&cs, [128, 1, 1], Some(&root)).unwrap_or_else(|e| panic!("{e}"));
    let h = &t.cs_hlsl;
    assert!(
        h.contains("{ bool old_exec = exec; bool bx_ne = exec && vcc; bool bx_sc = bx_any64(bx_ne, bx_gi); if (bx_run) { exec = bx_ne; m12 = old_exec; scc = bx_sc; } }"),
        "{h}"
    );
    assert!(!h.contains("  m12 = old_exec;"), "{h}");
}

/// Register provenance across branches: code that only a forward branch reaches (the code before
/// it ends in `s_branch`) runs with the registers the branch left, not with those of the code before
/// it. Here s[20:21] holds the table pointer where the branch is taken and 7 on the path that jumps
/// past the load, so the load reads a table descriptor. Encodings from llvm-mc (gfx1030):
///   s_mov_b32 s20, s4; s_mov_b32 s21, 0; s_cmp_eq_u32 s5, 0; s_cbranch_scc0 L;
///   s_mov_b32 s20, 7; s_branch E;
///   L: s_load_dwordx4 s[12:15], s[20:21], 0x0; s_waitcnt lgkmcnt(0);
///   buffer_load_format_x v1, v0, s[12:15], 0 idxen; E: s_endpgm
#[test]
fn code_reached_only_by_a_branch_keeps_the_branch_provenance() {
    let err = refusal(
        Stage::Compute,
        "be940304 be950380 bf068005 bf840002 be940387 bf820005 f408030a fa000000 bf8cc07f e0002000 \
         80030100 bf810000",
    );
    assert_eq!(err, None);
}

/// Sampler words built from constants (#750). Each sample reads the static sampler of the same
/// state from the inline-sampler bank (space 800) instead of the fixed linear-wrap `smp0`, and
/// the layout names each bank entry (`USE ISMP`). Word 2 comes from `s_brev_b32` of a constant.
/// Expected bank registers follow the bank order (filter index * 7 + address index): bilinear
/// with linear mips is filter 3; wrap is address 0, clamp address 2. Words from the GFX10
/// `SQ_IMG_SAMP_WORD0..3` layout (Mesa gfx10-rsrc.json): word 0 0x0 wraps X/Y/Z, 0x92 clamps them,
/// 0x182 mixes clamp, wrap and border (outside the bank); word 1 MAX_LOD 15; word 2 bilinear
/// min/mag with linear mips (0x09500000 = reverse of 0xa90). The fourth sample builds word 0 from
/// s0, unknown at translation. Encodings from llvm-mc (gfx1030):
///   s_load_dwordx8 s[20:27], s[8:9], 0x20; s_mov_b32 s36, 0; s_mov_b32 s37, 0xf00000;
///   s_brev_b32 s38, 0xa90; s_mov_b32 s39, 0; s_waitcnt lgkmcnt(0);
///   image_sample v0, v[4:5], s[20:27], s[36:39] dmask:0x1 dim:SQ_RSRC_IMG_2D;
///   s_movk_i32 s36, 0x92; image_sample v1, ...; s_movk_i32 s36, 0x182; image_sample v2, ...;
///   s_mov_b32 s36, s0; image_sample v3, ...; exp mrt0, v0, v1, v2, v3 done; s_endpgm
#[test]
fn constant_samplers_read_the_inline_bank() {
    let vs = decode(&words("be842104 f80008cf 07060504 bf810000")).unwrap();
    let ps = decode(&words(
        "f40c0504 fa000020 bea40380 bea503ff 00f00000 bea60bff 00000a90 bea70380 bf8cc07f \
         f0800108 01250004 b0240092 f0800108 01250104 b0240182 f0800108 01250204 \
         bea40300 f0800108 01250304 f800080f 03020100 bf810000",
    ))
    .unwrap();
    let t = translate_pair(&vs, &ps).unwrap_or_else(|e| panic!("{e}"));
    let h = &t.ps_hlsl;
    for line in [
        "SamplerState smp_inline21 : register(s21, space800);",
        "SamplerState smp_inline23 : register(s23, space800);",
        "{ float4 r = tex1.Sample(smp_inline21, float2(asfloat(v4), asfloat(v5)));",
        "{ float4 r = tex1.Sample(smp_inline23, float2(asfloat(v4), asfloat(v5)));",
        "{ float4 r = tex1.Sample(smp0, float2(asfloat(v4), asfloat(v5)));",
    ] {
        assert!(h.contains(line), "{line}\n{h}");
    }
    assert_eq!(h.matches("Sample(smp0,").count(), 2, "{h}");
    assert_eq!(
        t.layout,
        "FETCH 1\nUSE TEX 1\nUSE ISMP 21\nUSE ISMP 23\n\
         SMP0 constant sampler outside the bank: address modes [3, 1, 4] differ\n\
         SMP0 sampler words built from values not known at translation\n"
    );
}

/// A sampler whose words differ between the two paths into a join is not a constant (#750
/// review). Word 0 is wrap (0) before the branch and clamp (0x92) only on the fall-through path,
/// so the sample after the join keeps `smp0` and reports why. Encodings from llvm-mc (gfx1030):
///   s_load_dwordx8 s[20:27], s[8:9], 0x20; s_mov_b32 s36, 0; s_mov_b32 s37, 0xf00000;
///   s_brev_b32 s38, 0xa90; s_mov_b32 s39, 0; s_cmp_eq_u32 s5, 0; s_cbranch_scc1 1;
///   s_movk_i32 s36, 0x92; s_waitcnt lgkmcnt(0);
///   image_sample v0, v[4:5], s[20:27], s[36:39] dmask:0x1 dim:SQ_RSRC_IMG_2D;
///   exp mrt0, v0, v0, v0, v0 done; s_endpgm
#[test]
fn constant_sampler_differing_at_a_join_keeps_the_fallback() {
    let vs = decode(&words("be842104 f80008cf 07060504 bf810000")).unwrap();
    let ps = decode(&words(
        "f40c0504 fa000020 bea40380 bea503ff 00f00000 bea60bff 00000a90 bea70380 bf068005 \
         bf850001 b0240092 bf8cc07f f0800108 01250004 f800080f 00000000 bf810000",
    ))
    .unwrap();
    let t = translate_pair(&vs, &ps).unwrap_or_else(|e| panic!("{e}"));
    let h = &t.ps_hlsl;
    assert!(h.contains("Sample(smp0,"), "{h}");
    assert!(!h.contains("smp_inline"), "{h}");
    assert!(
        t.layout
            .contains("SMP0 sampler words built from values not known at translation\n"),
        "{}",
        t.layout
    );
    assert!(!t.layout.contains("USE ISMP"), "{}", t.layout);
}

/// SM 6.6 directly indexed heaps in a pixel shader (#715): the heap pointers follow the root values
/// (docs/research/console-shader-abi.md). Encodings from llvm-mc -show-encoding (gfx1030):
///   s_mov_b32 s16, s10; s_mov_b32 s18, s11; s_mov_b32 s17, 0; s_mov_b32 s19, 0;
///   s_lshl_b32 s0, s8, 5; s_load_dwordx8 s[20:27], s[16:17], s0 offset:0x20;
///   s_lshl_b32 s0, s9, 4; s_load_dwordx4 s[28:31], s[18:19], s0;
///   v_mov_b32_e32 v4, 0.5; v_mov_b32_e32 v5, 0.5;
///   image_sample_lz v[0:3], v[4:5], s[20:27], s[28:31] dmask:0xf dim:SQ_RSRC_IMG_2D;
///   exp mrt0, v0, v1, v2, v3 done; s_endpgm
/// The masked form zeroes v[0:3], then `v_cmp_gt_f32_e32 vcc_lo, 0.5, v2;
/// s_and_saveexec_b32 s32, vcc_lo` before the sample and `s_or_b32 exec_lo, exec_lo, s32` after.
/// The memory-based form: `s_and_b32 s3, s1, 0xff; s_mov_b32 s2, s0; s_mov_b32 s11, 0;
/// s_load_dwordx4 s[4:7], s[2:3], null; s_mov_b32 s3, 0; s_mov_b32 s10, s7; s_mov_b32 s2, s6;
/// s_lshl_b32 s0, s4, 5; s_lshl_b32 s9, s5, 4; s_load_dwordx8 s[0:7], s[2:3], s0;
/// s_load_dwordx4 s[12:15], s[10:11], s9`, then the same sample and export.
#[test]
fn directly_indexed_pixel_heaps_use_the_captured_descriptor_indices() {
    let vs = decode(&words("be842104 f80008cf 07060504 bf810000")).unwrap();
    // Two root constants, followed by resource and sampler heap pointers in s10 and s11.
    // The pointers are copied into temporary pairs with zero high halves. LLVM gfx1030
    // encodings use s0 for both byte offsets, so the resource index must be captured first.
    // The resource instruction adds 32 bytes to its register offset.
    let ps = decode(&words(
        "be90030a be92030b be910380 be930380 8f008508 f40c0508 00000020 \
         8f008409 f4080709 00000000 7e0802f0 7e0a02f0 f09c0f08 00e50004 \
         f800080f 03020100 bf810000",
    ))
    .unwrap();
    let mut root = RootLayout {
        parameters: vec![RootParameter {
            kind: RootKind::Constants,
            values: 2,
            register: 0,
            space: 0,
        }],
        flags: 0xc00,
        ..RootLayout::default()
    };
    let result = translate_pair_rooted(&vs, &ps, Some(&root)).unwrap();
    for line in [
        "uint s8 = rootc0_0;",
        "uint s9 = rootc0_1;",
        "bx_heap_index0 = (s0 + 32u) >> 5u;",
        "bx_heap_index1 = s0 >> 4u;",
        "cbuffer BXHEAP : register(b0, space301) { uint2 bx_heap_count; };",
        // Each read checks its index against the bound heap's count before any descriptor is
        // touched, and reads zero otherwise.
        "{ float4 r = 0.0f; if (bx_heap_index0 < bx_heap_count.x && bx_heap_index1 < bx_heap_count.y) { \
         Texture2D<float4> bx_texture = ResourceDescriptorHeap[NonUniformResourceIndex(bx_heap_index0)]; \
         SamplerState bx_sampler = SamplerDescriptorHeap[NonUniformResourceIndex(bx_heap_index1)]; \
         r = bx_texture.SampleLevel(bx_sampler,",
    ] {
        assert!(
            result.ps_hlsl.contains(line),
            "missing {line}: {}",
            result.ps_hlsl
        );
    }
    assert_eq!(result.layout, "FETCH 1\nUSE ROOT 0\nUSE HEAPS\n");

    // Under an exec mask the read also needs an active lane in the quad: a console wave with no
    // active lane reads no descriptor, whatever its index holds.
    let masked = decode(&words(
        "be90030a be92030b be910380 be930380 8f008508 f40c0508 00000020 8f008409 f4080709 \
         00000000 7e0802f0 7e0a02f0 7e000280 7e020280 7e040280 7e060280 7c0804f0 bea03c6a \
         f09c0f08 00e50004 887e207e f800080f 03020100 bf810000",
    ))
    .unwrap();
    let h = translate_pair_rooted(&vs, &masked, Some(&root))
        .unwrap_or_else(|e| panic!("{e}"))
        .ps_hlsl;
    assert!(
        h.contains(
            "{ float4 r = 0.0f; if (bx_quad_any(exec) && bx_heap_index0 < bx_heap_count.x && \
             bx_heap_index1 < bx_heap_count.y) {"
        ),
        "{h}"
    );
    assert!(h.contains("bool bx_quad_any(bool e)"), "{h}");
    // The read is not wrapped in a per-lane `if (exec)`: its register writes are selected.
    assert!(h.contains("v0 = exec ? (asuint(r.x)) : v0;"), "{h}");

    root.flags = 0;
    assert!(translate_pair_rooted(&vs, &ps, Some(&root)).is_err());
    root.flags = 0xc00;
    root.memory_based = true;
    assert!(translate_pair_rooted(&vs, &ps, Some(&root)).is_err());

    // The memory-based form loads both constants and both heap pointers in one x4.
    let ps = decode(&words(
        "8703ff01 000000ff be820300 be8b0380 f4080101 fa000000 be830380 \
         be8a0307 be820306 8f008504 8f098405 f40c0001 00000000 f4080305 \
         12000000 7e0802f0 7e0a02f0 f09c0f08 00600004 f800080f 03020100 bf810000",
    ))
    .unwrap();
    let result = translate_pair_rooted(&vs, &ps, Some(&root)).unwrap();
    assert!(result.ps_hlsl.contains("s4 = rootc0_0;"));
    assert!(result.ps_hlsl.contains("s5 = rootc0_1;"));
    assert!(
        result
            .ps_hlsl
            .contains("bx_texture.SampleLevel(bx_sampler,")
    );
    root.flags = 0x400;
    assert!(translate_pair_rooted(&vs, &ps, Some(&root)).is_err());
}

/// Typed UAV buffer stores (`buffer_store_format_x/xy/xyz/xyzw`) emit `bx_fmtstore` using the
/// binding's `BXFMT` slot and declare the target as `RWByteAddressBuffer` without a `CB` helper.
/// Non-table descriptors are refused.
#[test]
fn typed_buffer_stores_pack_by_the_format_code() {
    let root = RootLayout {
        parameters: vec![RootParameter {
            kind: RootKind::Table,
            values: 0,
            register: 0,
            space: 0,
        }],
        memory_based: false,
        ..RootLayout::default()
    };
    // s_mov_b32 s20, s4; s_mov_b32 s21, 0; s_load_dwordx4 s[12:15], s[20:21], 0x0;
    // s_waitcnt lgkmcnt(0); v_mov_b32 v4, 0x3f800000; v_mov_b32 v5, 0x3f000000;
    // v_mov_b32 v6, 0x3e800000; v_mov_b32 v7, 0x3f800000;
    // buffer_store_format_xyzw v[4:7], v0, s[12:15], 0 idxen; s_endpgm
    let cs = decode(&words(
        "be940304 be950380 f408030a fa000000 bf8cc07f 7e0802f2 7e0a02f0 7e0c02ff 3e800000 \
         7e0e02f2 e01c2000 80030400 bf810000",
    ))
    .unwrap();
    let t = translate_compute_rooted(&cs, [1, 1, 1], Some(&root)).unwrap_or_else(|e| panic!("{e}"));
    let h = &t.cs_hlsl;
    assert!(h.contains("cbuffer BXFMT"), "{h}");
    assert!(h.contains("RWByteAddressBuffer uavbuf0"), "{h}");
    assert!(h.contains("void bx_fmtstore0("), "{h}");
    assert!(!h.contains("bx_fmtload0"), "{h}");
    assert!(
        h.contains("bx_fmtstore0(v0, 0u, uint4(v4, v5, v6, v7), 4u);"),
        "{h}"
    );
    assert!(t.layout.contains("USE UAVBUF 0"), "{}", t.layout);
    assert!(t.layout.contains("USE FMT 0 0"), "{}", t.layout);

    // Non-table descriptor (s[12:15] never loaded from a descriptor table) must be refused.
    let bad = decode(&words("e01c0000 80030400 bf810000")).unwrap();
    let err = translate_compute_rooted(&bad, [1, 1, 1], Some(&root)).unwrap_err();
    assert!(
        err.0
            .contains("only descriptor-table UAV buffers have a format code"),
        "{err}"
    );
}
