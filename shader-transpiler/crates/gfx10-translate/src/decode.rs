//! GFX10.3 (gfx1030, RDNA 2) instruction decoder.
//!
//! Encoding layouts follow AMD's public "RDNA 2" instruction set reference; opcode names come
//! from the generated [`crate::opcodes`] tables (public LLVM disassembler). An instruction keeps
//! its operands in the order LLVM prints them, and `Display` prints LLVM-style text, so a decoded
//! stream can be compared with `llvm-mc --disassemble` line by line (see tests/llvm_vectors.rs).
//!
//! Register widths that depend on the instruction are derived from its name (dwordxN, _b64,
//! dmask, ...). Where that is not yet modelled, the width is 1; the translator relies only on the
//! widths of the instructions it supports, which the tests cover.

use crate::opcodes::{self, Table};
use std::fmt;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Format {
    Sop2,
    Sopk,
    Sop1,
    Sopc,
    Sopp,
    Smem,
    Vop2,
    Vop1,
    Vopc,
    Vop3,
    Vop3p,
    Vintrp,
    Ds,
    Mubuf,
    Mtbuf,
    Mimg,
    Exp,
    Flat,
    Global,
    Scratch,
}

#[derive(Debug, Clone, PartialEq)]
pub enum Operand {
    Sgpr {
        n: u16,
        count: u8,
    },
    Vgpr {
        n: u16,
        count: u8,
    },
    Ttmp {
        n: u16,
        count: u8,
    },
    /// vcc, vcc_lo, exec, exec_lo, m0, null, scc, vccz, execz, ...
    Special(&'static str),
    /// Inline integer constant.
    Int(i32),
    /// Inline float constant, with LLVM's text for it.
    Float(&'static str, f32),
    /// 32-bit literal that follows the instruction.
    Literal(u32),
    /// SOPP/SOPK/SMEM/... immediate fields.
    Imm(i64),
    /// Interpolation attribute `attrN.c`.
    Attr {
        n: u8,
        chan: u8,
    },
    /// `v_interp_mov_f32` source: p10, p20, p0.
    InterpParam(&'static str),
    /// Export target (mrt0, pos0, param3, ...).
    ExpTarget(u8),
    /// Disabled export or address slot.
    Off,
}

impl Operand {
    /// The first register number and count of an SGPR or VGPR operand.
    pub fn sgpr(&self) -> Option<(u16, u8)> {
        match *self {
            Operand::Sgpr { n, count } => Some((n, count)),
            _ => None,
        }
    }
    pub fn vgpr(&self) -> Option<(u16, u8)> {
        match *self {
            Operand::Vgpr { n, count } => Some((n, count)),
            _ => None,
        }
    }
}

/// Instruction modifiers. Only the fields of the instruction's format are meaningful.
#[derive(Debug, Clone, Default, PartialEq)]
pub struct Mods {
    pub offset: u32,
    pub idxen: bool,
    pub offen: bool,
    pub glc: bool,
    pub slc: bool,
    pub dlc: bool,
    pub dmask: u8,
    pub dim: u8,
    pub r128: bool,
    pub a16: bool,
    pub d16: bool,
    pub tfe: bool,
    pub buf_format: u8,
    pub compr: bool,
    pub done: bool,
    pub vm: bool,
    pub clamp: bool,
    pub omod: u8,
    /// Per source: bit i = source i.
    pub neg: u8,
    pub abs: u8,
    pub neg_hi: u8,
    pub op_sel: u8,
    pub op_sel_hi: u8,
    pub high: bool,
    pub gds: bool,
}

/// Extension word of a VOP1/VOP2/VOPC instruction, named by its first source field.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Extension {
    /// Sub-dword addressing (src0 = 249): selects bytes or words of the operands.
    Sdwa(u32),
    /// Data-parallel primitives across lanes (src0 = 250: DPP16; 233/234: DPP8).
    Dpp(u32),
}

/// Selectors in an SDWA word (RDNA 2 VOP_SDWA). A selector is `BYTE_0`..`BYTE_3` (0..3),
/// `WORD_0`..`WORD_1` (4..5) or `DWORD` (6); 7 is reserved. `dst_unused` is pad (0),
/// sign-extend (1) or preserve (2); 3 is reserved.
///
/// On a VOPC SDWA word, bits 15:8 are the mask destination (`vcc` when bit 7 is clear, otherwise
/// a scalar operand in the low 7 bits), not `dst_sel` / `clamp` / `omod`. The source fields are
/// in the same place.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Sdwa {
    pub src0_scalar: bool,
    pub dst_sel: u8,
    pub dst_unused: u8,
    pub clamp: bool,
    pub omod: u8,
    pub src0_sel: u8,
    pub src0_sext: bool,
    pub src0_neg: bool,
    pub src0_abs: bool,
    pub src1_sel: u8,
    pub src1_sext: bool,
    pub src1_neg: bool,
    pub src1_abs: bool,
    pub src1_scalar: bool,
}

impl Sdwa {
    pub fn parse(word: u32) -> Self {
        Self {
            src0_scalar: bits(word, 23, 1) != 0,
            dst_sel: bits(word, 8, 3) as u8,
            dst_unused: bits(word, 11, 2) as u8,
            clamp: bits(word, 13, 1) != 0,
            omod: bits(word, 14, 2) as u8,
            src0_sel: bits(word, 16, 3) as u8,
            src0_sext: bits(word, 19, 1) != 0,
            src0_neg: bits(word, 20, 1) != 0,
            src0_abs: bits(word, 21, 1) != 0,
            src1_sel: bits(word, 24, 3) as u8,
            src1_sext: bits(word, 27, 1) != 0,
            src1_neg: bits(word, 28, 1) != 0,
            src1_abs: bits(word, 29, 1) != 0,
            src1_scalar: bits(word, 31, 1) != 0,
        }
    }

    /// VOPC SDWA destination in bits 15:8. `None` is `vcc`; `Some` is the scalar operand code.
    pub fn vopc_dst(word: u32) -> Option<u32> {
        let d = bits(word, 8, 8);
        if d & 0x80 == 0 { None } else { Some(d & 0x7f) }
    }
}

/// DPP16 word (src0 field 250). `ctrl` is the 9-bit lane control. `bound_zero` is the bit LLVM
/// prints as `bound_ctrl:1` (the assembler also accepts `bound_ctrl:0` for it): an invalid source
/// lane reads 0. When the bit is clear, that lane does not write the destination.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Dpp16 {
    pub src0: u8,
    pub ctrl: u16,
    pub fi: bool,
    pub bound_zero: bool,
    pub src0_neg: bool,
    pub src0_abs: bool,
    pub src1_neg: bool,
    pub src1_abs: bool,
    pub bank_mask: u8,
    pub row_mask: u8,
}

impl Dpp16 {
    pub fn parse(word: u32) -> Self {
        Self {
            src0: bits(word, 0, 8) as u8,
            ctrl: bits(word, 8, 9) as u16,
            fi: bits(word, 18, 1) != 0,
            bound_zero: bits(word, 19, 1) != 0,
            src0_neg: bits(word, 20, 1) != 0,
            src0_abs: bits(word, 21, 1) != 0,
            src1_neg: bits(word, 22, 1) != 0,
            src1_abs: bits(word, 23, 1) != 0,
            bank_mask: bits(word, 24, 4) as u8,
            row_mask: bits(word, 28, 4) as u8,
        }
    }
}

/// DPP8 word (src0 field 233, or 234 when `fi` is set). `sel` packs eight 3-bit lane numbers,
/// lane 0 in the low bits: within each group of 8 lanes, lane `k` reads selector `k`.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Dpp8 {
    pub src0: u8,
    pub sel: u32,
    pub fi: bool,
}

impl Dpp8 {
    pub fn parse(word: u32, fi: bool) -> Self {
        Self {
            src0: bits(word, 0, 8) as u8,
            sel: word >> 8,
            fi,
        }
    }
}

#[derive(Debug, Clone, PartialEq)]
pub struct Inst {
    pub name: &'static str,
    pub format: Format,
    pub opcode: u16,
    /// Index of the first word in the stream.
    pub at: usize,
    pub words: Vec<u32>,
    /// Destination(s) first, then sources, in LLVM's printing order.
    pub ops: Vec<Operand>,
    /// Index in `ops` of the first source (VOP3 and VOP3P; the neg/abs/op_sel bits count from it).
    pub first_src: usize,
    pub mods: Mods,
    /// SDWA or DPP extension word. Its real first source is in that word, not in `ops`.
    pub ext: Option<Extension>,
    /// MIMG in the NSA (non-sequential address) encoding: the address VGPRs after the first, one
    /// per byte of the extra words. Empty when the addresses are one contiguous range (`ops[1]`).
    pub nsa: Vec<u16>,
}

impl Inst {
    /// The VGPR holding address `k` of an image instruction: `ops[1]` and the ones after it, or,
    /// in the NSA encoding, the first address in `ops[1]` and the rest from the NSA words.
    pub fn address(&self, k: usize) -> Option<u16> {
        let (first, count) = self.ops.get(1)?.vgpr()?;
        if k == 0 {
            return Some(first);
        }
        if self.nsa.is_empty() {
            return (k < usize::from(count)).then(|| first + k as u16);
        }
        self.nsa.get(k - 1).copied()
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum DecodeError {
    UnknownEncoding {
        at: usize,
        word: u32,
    },
    UnknownOpcode {
        at: usize,
        format: Format,
        opcode: u16,
    },
    Truncated {
        at: usize,
    },
    NoEndProgram,
}

impl fmt::Display for DecodeError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::UnknownEncoding { at, word } => {
                write!(f, "unknown encoding 0x{word:08x} at word {at}")
            }
            Self::UnknownOpcode { at, format, opcode } => {
                write!(f, "unknown {format:?} opcode {opcode} at word {at}")
            }
            Self::Truncated { at } => write!(f, "instruction at word {at} runs past the end"),
            Self::NoEndProgram => write!(f, "no s_endpgm"),
        }
    }
}

impl std::error::Error for DecodeError {}

fn lookup(table: Table, op: u16) -> Option<&'static str> {
    table
        .binary_search_by_key(&op, |&(o, _)| o)
        .ok()
        .map(|i| table[i].1)
}

fn bits(w: u32, lo: u32, n: u32) -> u32 {
    (w >> lo) & ((1u32 << n) - 1)
}

const LITERAL: u32 = 255;

/// A scalar or vector source operand (8- or 9-bit encoding).
fn source(v: u32, count: u8, literal: Option<u32>) -> Operand {
    match v {
        0..=105 => Operand::Sgpr { n: v as u16, count },
        106 => Operand::Special(if count == 2 { "vcc" } else { "vcc_lo" }),
        107 => Operand::Special("vcc_hi"),
        108..=123 => Operand::Ttmp {
            n: (v - 108) as u16,
            count,
        },
        124 => Operand::Special("m0"),
        125 => Operand::Special("null"),
        126 => Operand::Special(if count == 2 { "exec" } else { "exec_lo" }),
        127 => Operand::Special("exec_hi"),
        128..=192 => Operand::Int(v as i32 - 128),
        193..=208 => Operand::Int(192 - v as i32),
        235 => Operand::Special("src_shared_base"),
        236 => Operand::Special("src_shared_limit"),
        237 => Operand::Special("src_private_base"),
        238 => Operand::Special("src_private_limit"),
        239 => Operand::Special("src_pops_exiting_wave_id"),
        240 => Operand::Float("0.5", 0.5),
        241 => Operand::Float("-0.5", -0.5),
        242 => Operand::Float("1.0", 1.0),
        243 => Operand::Float("-1.0", -1.0),
        244 => Operand::Float("2.0", 2.0),
        245 => Operand::Float("-2.0", -2.0),
        246 => Operand::Float("4.0", 4.0),
        247 => Operand::Float("-4.0", -4.0),
        248 => Operand::Float("0.15915494", 0.159_154_94),
        251 => Operand::Special("vccz"),
        252 => Operand::Special("execz"),
        253 => Operand::Special("scc"),
        254 => Operand::Special("lds_direct"),
        LITERAL => Operand::Literal(literal.unwrap_or(0)),
        256..=511 => Operand::Vgpr {
            n: (v - 256) as u16,
            count,
        },
        _ => Operand::Special("reserved"),
    }
}

fn vgpr(n: u32, count: u8) -> Operand {
    Operand::Vgpr { n: n as u16, count }
}

fn sgpr(n: u32, count: u8) -> Operand {
    source(n, count, None)
}

fn is_64(name: &str) -> bool {
    ["_b64", "_u64", "_i64", "_f64"]
        .iter()
        .any(|s| name.contains(s))
}

/// Count of 32-bit registers a memory instruction transfers, from its name.
fn data_count(name: &str) -> u8 {
    for (suffix, n) in [
        ("dwordx16", 16),
        ("dwordx8", 8),
        ("dwordx4", 4),
        ("dwordx3", 3),
        ("dwordx2", 2),
        ("xyzw", 4),
        ("xyz", 3),
        ("_xy", 2),
        ("read2_b64", 4),
        ("read2st64_b64", 4),
        ("read2_b32", 2),
        ("read2st64_b32", 2),
        ("_b128", 4),
        ("_b96", 3),
        ("_b64", 2),
        ("_u64", 2),
        ("_i64", 2),
        ("_x2", 2),
    ] {
        if name.contains(suffix) {
            return n;
        }
    }
    1
}

/// Native VOP3 / VOP3P instructions with three sources (the others have two).
fn three_sources(name: &str) -> bool {
    const PREFIXES: &[&str] = &[
        "v_fma",
        "v_mad",
        "v_med3",
        "v_min3",
        "v_max3",
        "v_bfe",
        "v_bfi",
        "v_alignbit",
        "v_alignbyte",
        "v_perm",
        "v_lerp",
        "v_sad",
        "v_msad",
        "v_qsad",
        "v_mqsad",
        "v_cube",
        "v_div_fixup",
        "v_div_fmas",
        "v_add3",
        "v_lshl_add",
        "v_add_lshl",
        "v_and_or",
        "v_or3",
        "v_xad",
        "v_xor3",
        "v_lshl_or",
        "v_cndmask",
        "v_mullit",
        "v_dot",
        "v_pk_fma",
        "v_pk_mad",
        "v_div_scale",
        "v_permlane",
    ];
    PREFIXES.iter().any(|p| name.starts_with(p))
}

fn count_of(name: &str) -> u8 {
    if is_64(name) { 2 } else { 1 }
}

/// Decodes a shader until (and including) its last `s_endpgm`: an `s_endpgm` ends the program
/// unless a branch decoded so far goes past it (an early exit with more code after it).
pub fn decode(words: &[u32]) -> Result<Vec<Inst>, DecodeError> {
    let mut out = Vec::new();
    let mut at = 0;
    let mut furthest = 0usize;
    while at < words.len() {
        let inst = decode_one(words, at)?;
        at += inst.words.len();
        if inst.format == Format::Sopp
            && (inst.name == "s_branch" || inst.name.starts_with("s_cbranch_"))
        {
            if let Some(Operand::Int(simm)) = inst.ops.first() {
                let target = at as i64 + i64::from(*simm);
                furthest = furthest.max(usize::try_from(target).unwrap_or(0));
            }
        }
        let end = inst.name == "s_endpgm" && furthest < at;
        out.push(inst);
        if end {
            return Ok(out);
        }
    }
    Err(DecodeError::NoEndProgram)
}

/// Decodes the instruction at word `at`.
pub fn decode_one(words: &[u32], at: usize) -> Result<Inst, DecodeError> {
    let w = words[at];
    let word = |i: usize| {
        words
            .get(at + i)
            .copied()
            .ok_or(DecodeError::Truncated { at })
    };
    let mut mods = Mods::default();
    let mut ops = Vec::new();
    let mut nsa_addresses: Vec<u16> = Vec::new();
    let mut first_src = 0;
    let named = |table: Table, format: Format, op: u32| {
        lookup(table, op as u16).ok_or(DecodeError::UnknownOpcode {
            at,
            format,
            opcode: op as u16,
        })
    };
    // Number of words before any literal, and the source fields that may name the literal.
    let (format, opcode, name, mut len, literal_fields): (
        Format,
        u32,
        &'static str,
        usize,
        Vec<u32>,
    );

    if w >> 23 == 0x17F {
        let op = bits(w, 16, 7);
        (format, opcode, name, len, literal_fields) = (
            Format::Sopp,
            op,
            named(opcodes::SOPP, Format::Sopp, op)?,
            1,
            vec![],
        );
        let no_operand = matches!(
            name,
            "s_endpgm"
                | "s_endpgm_saved"
                | "s_endpgm_ordered_ps_done"
                | "s_barrier"
                | "s_icache_inv"
                | "s_wakeup"
                | "s_ttracedata"
                | "s_code_end"
        );
        if !no_operand {
            ops.push(Operand::Int(i32::from(bits(w, 0, 16) as u16 as i16)));
        }
    } else if w >> 23 == 0x17E {
        let op = bits(w, 16, 7);
        name = named(opcodes::SOPC, Format::Sopc, op)?;
        let c = count_of(name);
        (format, opcode, len, literal_fields) =
            (Format::Sopc, op, 1, vec![bits(w, 0, 8), bits(w, 8, 8)]);
        ops.push(source(bits(w, 0, 8), c, None));
        ops.push(source(bits(w, 8, 8), c, None));
    } else if w >> 23 == 0x17D {
        let op = bits(w, 8, 8);
        name = named(opcodes::SOP1, Format::Sop1, op)?;
        let c = count_of(name);
        let (cd, cs) = if matches!(
            name,
            "s_flbit_i32_b64"
                | "s_bcnt1_i32_b64"
                | "s_bcnt0_i32_b64"
                | "s_ff0_i32_b64"
                | "s_ff1_i32_b64"
        ) {
            (1, 2)
        } else if name == "s_bitreplicate_b64_b32" {
            (2, 1)
        } else {
            (c, c)
        };
        (format, opcode, len, literal_fields) = (Format::Sop1, op, 1, vec![bits(w, 0, 8)]);
        let no_dst = matches!(
            name,
            "s_setpc_b64" | "s_rfe_b64" | "s_cbranch_join" | "s_set_gpr_idx_idx"
        );
        let no_src = matches!(name, "s_getpc_b64");
        if !no_dst {
            ops.push(sgpr(bits(w, 16, 7), cd));
        }
        if !no_src {
            ops.push(source(bits(w, 0, 8), cs, None));
        }
    } else if w >> 28 == 0xB {
        let op = bits(w, 23, 5);
        name = named(opcodes::SOPK, Format::Sopk, op)?;
        (format, opcode, literal_fields) = (Format::Sopk, op, vec![]);
        len = if name == "s_setreg_imm32_b32" { 2 } else { 1 };
        let simm = bits(w, 0, 16);
        if name == "s_setreg_imm32_b32" {
            ops.push(Operand::Imm(i64::from(simm)));
            ops.push(Operand::Literal(word(1)?));
        } else if name.starts_with("s_setreg") {
            ops.push(Operand::Imm(i64::from(simm)));
            ops.push(sgpr(bits(w, 16, 7), 1));
        } else {
            ops.push(sgpr(bits(w, 16, 7), 1));
            ops.push(Operand::Imm(i64::from(simm)));
        }
    } else if w >> 30 == 0b10 {
        let op = bits(w, 23, 7);
        name = named(opcodes::SOP2, Format::Sop2, op)?;
        let c = count_of(name);
        let c1 = if name.starts_with("s_lshl")
            || name.starts_with("s_lshr")
            || name.starts_with("s_ashr")
            || name.starts_with("s_bfe")
        {
            1
        } else {
            c
        };
        let cd = if name.starts_with("s_bfm_b64") { 2 } else { c };
        (format, opcode, len, literal_fields) =
            (Format::Sop2, op, 1, vec![bits(w, 0, 8), bits(w, 8, 8)]);
        ops.push(sgpr(bits(w, 16, 7), cd));
        ops.push(source(
            bits(w, 0, 8),
            if name.starts_with("s_bfm") { 1 } else { c },
            None,
        ));
        ops.push(source(
            bits(w, 8, 8),
            if name.starts_with("s_bfm") { 1 } else { c1 },
            None,
        ));
    } else if w >> 25 == 0x3F {
        let op = bits(w, 9, 8);
        name = named(opcodes::VOP1, Format::Vop1, op)?;
        (format, opcode, len, literal_fields) = (Format::Vop1, op, 1, vec![bits(w, 0, 9)]);
        if name != "v_nop_e32" && name != "v_nop" {
            let dst = bits(w, 17, 8);
            if name.starts_with("v_readfirstlane") {
                ops.push(sgpr(dst, 1));
            } else {
                ops.push(vgpr(
                    dst,
                    if name.starts_with("v_cvt_f64") || name.starts_with("v_rcp_f64") {
                        2
                    } else {
                        1
                    },
                ));
            }
            ops.push(source(bits(w, 0, 9), 1, None));
        }
    } else if w >> 25 == 0x3E {
        let op = bits(w, 17, 8);
        name = named(opcodes::VOPC, Format::Vopc, op)?;
        (format, opcode, len, literal_fields) = (Format::Vopc, op, 1, vec![bits(w, 0, 9)]);
        if !name.starts_with("v_cmpx") {
            ops.push(Operand::Special("vcc_lo"));
        }
        ops.push(source(bits(w, 0, 9), count_of(name), None));
        ops.push(vgpr(bits(w, 9, 8), count_of(name)));
    } else if w >> 31 == 0 {
        let op = bits(w, 25, 6);
        name = named(opcodes::VOP2, Format::Vop2, op)?;
        (format, opcode, len, literal_fields) = (Format::Vop2, op, 1, vec![bits(w, 0, 9)]);
        ops.push(vgpr(bits(w, 17, 8), 1));
        if name.starts_with("v_madmk") || name.starts_with("v_fmamk") {
            ops.push(source(bits(w, 0, 9), 1, None));
            ops.push(Operand::Literal(word(1)?));
            ops.push(vgpr(bits(w, 9, 8), 1));
            len = 2;
        } else {
            ops.push(source(bits(w, 0, 9), 1, None));
            ops.push(vgpr(bits(w, 9, 8), 1));
            if name.starts_with("v_madak") || name.starts_with("v_fmaak") {
                ops.push(Operand::Literal(word(1)?));
                len = 2;
            } else if name.starts_with("v_cndmask")
                || name.starts_with("v_add_co_ci")
                || name.starts_with("v_sub_co_ci")
                || name.starts_with("v_subrev_co_ci")
            {
                ops.push(Operand::Special("vcc_lo"));
            }
        }
    } else {
        match w >> 26 {
            0x35 => {
                let op = bits(w, 16, 10);
                name = named(opcodes::VOP3, Format::Vop3, op)?;
                let w1 = word(1)?;
                (format, opcode, len) = (Format::Vop3, op, 2);
                mods.abs = bits(w, 8, 3) as u8;
                mods.op_sel = bits(w, 11, 4) as u8;
                mods.clamp = bits(w, 15, 1) != 0;
                mods.omod = bits(w1, 27, 2) as u8;
                mods.neg = bits(w1, 29, 3) as u8;
                let nsrc = if op < 256 {
                    2
                } else if op < 320 {
                    if name.starts_with("v_cndmask") { 3 } else { 2 }
                } else if (384..512).contains(&op) {
                    1
                } else if three_sources(name) {
                    3
                } else {
                    2
                };
                let c = count_of(name);
                let srcs = [bits(w1, 0, 9), bits(w1, 9, 9), bits(w1, 18, 9)];
                if name.starts_with("v_interp_") {
                    let has_src2 = name != "v_interp_p1ll_f16";
                    literal_fields = if has_src2 {
                        vec![srcs[1], srcs[2]]
                    } else {
                        vec![srcs[1]]
                    };
                    ops.push(vgpr(bits(w, 0, 8), 1));
                    first_src = ops.len();
                    ops.push(source(srcs[1], 1, None));
                    ops.push(Operand::Attr {
                        n: (srcs[0] & 0x3f) as u8,
                        chan: ((srcs[0] >> 6) & 3) as u8,
                    });
                    mods.high = (srcs[0] & 0x100) != 0;
                    if has_src2 {
                        ops.push(source(srcs[2], 1, None));
                    }
                } else {
                    literal_fields = srcs[..nsrc].to_vec();
                    let vop3b = name.starts_with("v_add_co_u32")
                        || name.starts_with("v_sub_co_u32")
                        || name.starts_with("v_subrev_co_u32")
                        || name.starts_with("v_div_scale")
                        || name.starts_with("v_mad_u64")
                        || name.starts_with("v_mad_i64")
                        || name.starts_with("v_add_co_ci")
                        || name.starts_with("v_sub_co_ci")
                        || name.starts_with("v_subrev_co_ci");
                    if op < 256 {
                        if !name.starts_with("v_cmpx") {
                            ops.push(sgpr(bits(w, 0, 8), 1));
                        }
                    } else if name.starts_with("v_readlane") {
                        ops.push(sgpr(bits(w, 0, 8), 1));
                    } else {
                        ops.push(vgpr(
                            bits(w, 0, 8),
                            if name.starts_with("v_mad_u64") || name.starts_with("v_mad_i64") {
                                2
                            } else {
                                c
                            },
                        ));
                        if vop3b {
                            ops.push(sgpr(bits(w, 8, 7), 1));
                        }
                    }
                    first_src = ops.len();
                    for (i, &s) in srcs[..nsrc].iter().enumerate() {
                        let cs = if (name.starts_with("v_cndmask") && i == 2)
                            || (i == 0
                                && matches!(
                                    name,
                                    "v_lshlrev_b64" | "v_lshrrev_b64" | "v_ashrrev_i64"
                                )) {
                            1
                        } else {
                            c
                        };
                        ops.push(source(s, cs, None));
                    }
                    if vop3b {
                        mods.abs = 0; // the sdst field overlaps abs/op_sel
                        mods.op_sel = 0;
                    }
                }
            }
            0x33 => {
                let op = bits(w, 16, 7);
                name = named(opcodes::VOP3P, Format::Vop3p, op)?;
                let w1 = word(1)?;
                (format, opcode, len) = (Format::Vop3p, op, 2);
                mods.neg_hi = bits(w, 8, 3) as u8;
                mods.op_sel = bits(w, 11, 3) as u8;
                mods.op_sel_hi = (bits(w1, 27, 2) | (bits(w, 14, 1) << 2)) as u8;
                mods.clamp = bits(w, 15, 1) != 0;
                mods.neg = bits(w1, 29, 3) as u8;
                let nsrc = if three_sources(name) { 3 } else { 2 };
                let srcs = [bits(w1, 0, 9), bits(w1, 9, 9), bits(w1, 18, 9)];
                literal_fields = srcs[..nsrc].to_vec();
                ops.push(vgpr(bits(w, 0, 8), 1));
                first_src = ops.len();
                for &s in &srcs[..nsrc] {
                    ops.push(source(s, 1, None));
                }
            }
            0x32 => {
                let op = bits(w, 16, 2);
                name = named(opcodes::VINTRP, Format::Vintrp, op)?;
                (format, opcode, len, literal_fields) = (Format::Vintrp, op, 1, vec![]);
                ops.push(vgpr(bits(w, 18, 8), 1));
                if name.starts_with("v_interp_mov") {
                    ops.push(Operand::InterpParam(match bits(w, 0, 8) {
                        0 => "p10",
                        1 => "p20",
                        _ => "p0",
                    }));
                } else {
                    ops.push(vgpr(bits(w, 0, 8), 1));
                }
                ops.push(Operand::Attr {
                    n: bits(w, 10, 6) as u8,
                    chan: bits(w, 8, 2) as u8,
                });
            }
            0x3D => {
                let op = bits(w, 18, 8);
                name = named(opcodes::SMEM, Format::Smem, op)?;
                let w1 = word(1)?;
                (format, opcode, len, literal_fields) = (Format::Smem, op, 2, vec![]);
                mods.dlc = bits(w, 14, 1) != 0;
                mods.glc = bits(w, 16, 1) != 0;
                let buffer = name.starts_with("s_buffer");
                if !matches!(
                    name,
                    "s_dcache_inv" | "s_dcache_wb" | "s_gl1_inv" | "s_memtime" | "s_memrealtime"
                ) {
                    ops.push(sgpr(bits(w, 6, 7), data_count(name)));
                    ops.push(Operand::Sgpr {
                        n: (bits(w, 0, 6) * 2) as u16,
                        count: if buffer { 4 } else { 2 },
                    });
                    let soffset = bits(w1, 25, 7);
                    let imm = (((bits(w1, 0, 21) << 11) as i32) >> 11) as i64;
                    if soffset == 125 && imm == 0 {
                        ops.push(Operand::Special("null"));
                    } else if soffset == 125 {
                        ops.push(Operand::Imm(imm));
                    } else {
                        ops.push(sgpr(soffset, 1));
                        mods.offset = imm as u32;
                    }
                } else if matches!(name, "s_memtime" | "s_memrealtime") {
                    ops.push(sgpr(bits(w, 6, 7), 2));
                }
            }
            0x38 | 0x3A => {
                let mtbuf = w >> 26 == 0x3A;
                let w1 = word(1)?;
                let op = if mtbuf {
                    bits(w, 16, 3) | (bits(w1, 21, 1) << 3)
                } else {
                    bits(w, 18, 7)
                };
                format = if mtbuf { Format::Mtbuf } else { Format::Mubuf };
                name = named(
                    if mtbuf {
                        opcodes::MTBUF
                    } else {
                        opcodes::MUBUF
                    },
                    format,
                    op,
                )?;
                (opcode, len, literal_fields) = (op, 2, vec![]);
                mods.offset = bits(w, 0, 12);
                mods.offen = bits(w, 12, 1) != 0;
                mods.idxen = bits(w, 13, 1) != 0;
                mods.glc = bits(w, 14, 1) != 0;
                mods.dlc = bits(w, 15, 1) != 0;
                mods.slc = bits(w1, 22, 1) != 0;
                mods.tfe = bits(w1, 23, 1) != 0;
                if mtbuf {
                    mods.buf_format = bits(w, 19, 7) as u8;
                }
                ops.push(vgpr(bits(w1, 8, 8), data_count(name)));
                let addresses = u8::from(mods.offen) + u8::from(mods.idxen);
                ops.push(if addresses == 0 {
                    Operand::Off
                } else {
                    vgpr(bits(w1, 0, 8), addresses)
                });
                ops.push(Operand::Sgpr {
                    n: (bits(w1, 16, 5) * 4) as u16,
                    count: 4,
                });
                ops.push(source(bits(w1, 24, 8), 1, None));
            }
            0x3C => {
                let w1 = word(1)?;
                let op = bits(w, 18, 7) | (bits(w, 0, 1) << 7);
                name = named(opcodes::MIMG, Format::Mimg, op)?;
                let nsa = bits(w, 1, 2) as usize;
                (format, opcode, len, literal_fields) = (Format::Mimg, op, 2 + nsa, vec![]);
                mods.dim = bits(w, 3, 3) as u8;
                mods.dlc = bits(w, 7, 1) != 0;
                mods.dmask = bits(w, 8, 4) as u8;
                mods.glc = bits(w, 13, 1) != 0;
                mods.r128 = bits(w, 15, 1) != 0;
                mods.tfe = bits(w, 16, 1) != 0;
                mods.slc = bits(w, 25, 1) != 0;
                mods.a16 = bits(w1, 30, 1) != 0;
                mods.d16 = bits(w1, 31, 1) != 0;
                let data = if name.contains("gather4") {
                    4
                } else {
                    mods.dmask.count_ones().max(1) as u8
                };
                ops.push(vgpr(bits(w1, 8, 8), data + u8::from(mods.tfe)));
                let addresses = address_count(name, mods.dim);
                ops.push(vgpr(bits(w1, 0, 8), addresses));
                if nsa > 0 {
                    // The addresses after the first are listed one per byte in the NSA words.
                    for k in 0..usize::from(addresses).saturating_sub(1) {
                        if k / 4 >= nsa {
                            return Err(DecodeError::Truncated { at });
                        }
                        nsa_addresses.push(bits(word(2 + k / 4)?, 8 * (k % 4) as u32, 8) as u16);
                    }
                }
                ops.push(Operand::Sgpr {
                    n: (bits(w1, 16, 5) * 4) as u16,
                    count: if mods.r128 { 4 } else { 8 },
                });
                if name.starts_with("image_sample")
                    || name.starts_with("image_gather4")
                    || name.starts_with("image_get_lod")
                {
                    ops.push(Operand::Sgpr {
                        n: (bits(w1, 21, 5) * 4) as u16,
                        count: 4,
                    });
                }
            }
            0x3E => {
                let w1 = word(1)?;
                (format, opcode, name, len, literal_fields) = (Format::Exp, 0, "exp", 2, vec![]);
                let en = bits(w, 0, 4);
                mods.compr = bits(w, 10, 1) != 0;
                mods.done = bits(w, 11, 1) != 0;
                mods.vm = bits(w, 12, 1) != 0;
                ops.push(Operand::ExpTarget(bits(w, 4, 6) as u8));
                let v = [
                    bits(w1, 0, 8),
                    bits(w1, 8, 8),
                    bits(w1, 16, 8),
                    bits(w1, 24, 8),
                ];
                // Compressed exports print each of the two sources twice (LLVM).
                let printed = if mods.compr {
                    [v[0], v[0], v[1], v[1]]
                } else {
                    v
                };
                for (i, &r) in printed.iter().enumerate() {
                    ops.push(if en & (1 << i) != 0 {
                        vgpr(r, 1)
                    } else {
                        Operand::Off
                    });
                }
            }
            0x36 => {
                let op = bits(w, 18, 8);
                name = named(opcodes::DS, Format::Ds, op)?;
                let w1 = word(1)?;
                (format, opcode, len, literal_fields) = (Format::Ds, op, 2, vec![]);
                mods.offset = bits(w, 0, 16);
                mods.gds = bits(w, 17, 1) != 0;
                // ds_swizzle_b32 and ds_(b)permute_b32 return data too (vdst, addr[, data0]).
                if name.contains("read")
                    || name.contains("rtn")
                    || name.contains("load")
                    || name.contains("swizzle")
                    || name.contains("permute")
                {
                    ops.push(vgpr(bits(w1, 24, 8), data_count(name)));
                }
                ops.push(vgpr(bits(w1, 0, 8), 1));
                if name.contains("swizzle") {
                    // The source is the address VGPR; data0 is not read.
                } else if name.contains("write2") {
                    let elem = if name.contains("_b64") { 2 } else { 1 };
                    ops.push(vgpr(bits(w1, 8, 8), elem));
                    ops.push(vgpr(bits(w1, 16, 8), elem));
                } else if name.contains("write")
                    || name.contains("store")
                    || (name.starts_with("ds_") && !name.contains("read") && !name.contains("load"))
                {
                    ops.push(vgpr(bits(w1, 8, 8), data_count(name)));
                }
            }
            0x37 => {
                let seg = bits(w, 14, 2);
                let op = bits(w, 18, 7);
                format = match seg {
                    0 => Format::Flat,
                    1 => Format::Scratch,
                    _ => Format::Global,
                };
                name = named(
                    if seg == 2 {
                        opcodes::GLOBAL
                    } else {
                        opcodes::FLAT
                    },
                    format,
                    op,
                )?;
                let w1 = word(1)?;
                (opcode, len, literal_fields) = (op, 2, vec![]);
                mods.offset = bits(w, 0, 12);
                mods.dlc = bits(w, 12, 1) != 0;
                mods.glc = bits(w, 16, 1) != 0;
                mods.slc = bits(w, 17, 1) != 0;
                if name.contains("load") || name.contains("atomic") && mods.glc {
                    ops.push(vgpr(bits(w1, 24, 8), data_count(name)));
                }
                ops.push(vgpr(
                    bits(w1, 0, 8),
                    if format == Format::Flat { 2 } else { 1 },
                ));
                if name.contains("store") || name.contains("atomic") {
                    ops.push(vgpr(bits(w1, 8, 8), data_count(name)));
                }
                if format != Format::Flat {
                    let saddr = bits(w1, 16, 7);
                    ops.push(if saddr == 125 || saddr == 127 {
                        Operand::Off
                    } else {
                        Operand::Sgpr {
                            n: saddr as u16,
                            count: 2,
                        }
                    });
                }
            }
            _ => return Err(DecodeError::UnknownEncoding { at, word: w }),
        }
    }

    // VOP1/VOP2/VOPC: a first source field of 249, 250, 233 or 234 announces an SDWA or DPP
    // extension word in place of a literal.
    let mut ext = None;
    if matches!(format, Format::Vop1 | Format::Vop2 | Format::Vopc) {
        let extra = word(len);
        ext = match bits(w, 0, 9) {
            249 => Some(Extension::Sdwa(extra?)),
            250 | 233 | 234 => Some(Extension::Dpp(extra?)),
            _ => None,
        };
        if ext.is_some() {
            len += 1;
        }
    }
    // The marker (249/250/233/234) was decoded as a reserved operand. The real src0, and an
    // SDWA scalar src1 or a VOPC mask destination, live in the extension word.
    if let Some(ext) = ext {
        bind_extension(name, format, ext, &mut ops);
    }
    // A source field holding 255 names the 32-bit literal after the instruction.
    if literal_fields.contains(&LITERAL) {
        let literal = word(len)?;
        len += 1;
        for o in &mut ops {
            if let Operand::Literal(v) = o {
                *v = literal;
            }
        }
    }
    let words_used = words
        .get(at..at + len)
        .ok_or(DecodeError::Truncated { at })?
        .to_vec();
    Ok(Inst {
        name,
        format,
        opcode: opcode as u16,
        at,
        words: words_used,
        ops,
        first_src,
        mods,
        ext,
        nsa: nsa_addresses,
    })
}

/// Replaces the SDWA/DPP marker operand with the source the extension word names.
fn bind_extension(name: &str, format: Format, ext: Extension, ops: &mut [Operand]) {
    let Some(i) = ops
        .iter()
        .position(|o| matches!(o, Operand::Special("reserved")))
    else {
        return;
    };
    match ext {
        Extension::Sdwa(w) => {
            if format == Format::Vopc && !name.starts_with("v_cmpx") {
                ops[0] = match Sdwa::vopc_dst(w) {
                    None => Operand::Special("vcc_lo"),
                    Some(code) => source(code, 1, None),
                };
            }
            let src1 = if bits(w, 31, 1) != 0 {
                match ops.get(i + 1) {
                    Some(&Operand::Vgpr { n, count: 1 }) => Some(n),
                    _ => None,
                }
            } else {
                None
            };
            if let Some(n) = src1 {
                ops[i + 1] = source(u32::from(n), 1, None);
            }
            let n = w & 0xff;
            ops[i] = if bits(w, 23, 1) != 0 {
                source(n, 1, None)
            } else {
                Operand::Vgpr {
                    n: n as u16,
                    count: 1,
                }
            };
        }
        Extension::Dpp(w) => {
            ops[i] = Operand::Vgpr {
                n: (w & 0xff) as u16,
                count: 1,
            };
        }
    }
}

/// Address registers an image instruction reads (non-NSA, 32-bit addresses).
pub fn address_count(name: &str, dim: u8) -> u8 {
    let coords: u8 = match dim {
        0 => 1,
        1 | 4 => 2,
        2 | 3 | 5 | 6 => 3,
        _ => 4,
    };
    let mut n = coords;
    let suffix = name
        .trim_start_matches("image_sample")
        .trim_start_matches("image_gather4");
    if name.starts_with("image_sample") || name.starts_with("image_gather4") {
        let parts: Vec<&str> = suffix.split('_').filter(|s| !s.is_empty()).collect();
        if parts.contains(&"c") {
            n += 1;
        }
        if parts.contains(&"o") {
            n += 1;
        }
        if parts.contains(&"b") || parts.contains(&"l") {
            n += 1;
        }
        if parts.contains(&"cl") {
            n += 1;
        }
        if parts.contains(&"d") || parts.contains(&"cd") {
            let grad = match dim {
                0 | 4 => 1,
                2 => 3,
                _ => 2,
            };
            let mult = if parts.contains(&"g16") { 1 } else { 2 };
            n += mult * grad;
        }
    } else if name.contains("_mip") {
        n += 1;
    }
    n
}

const DIMS: [&str; 8] = [
    "1D",
    "2D",
    "3D",
    "CUBE",
    "1D_ARRAY",
    "2D_ARRAY",
    "2D_MSAA",
    "2D_MSAA_ARRAY",
];

fn exp_target(t: u8) -> String {
    match t {
        0..=7 => format!("mrt{t}"),
        8 => "mrtz".into(),
        9 => "null".into(),
        12..=16 => format!("pos{}", t - 12),
        20 => "prim".into(),
        32..=63 => format!("param{}", t - 32),
        _ => format!("invalid_target_{t}"),
    }
}

impl fmt::Display for Operand {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let range = |f: &mut fmt::Formatter<'_>, prefix: &str, n: u16, count: u8| {
            if count <= 1 {
                write!(f, "{prefix}{n}")
            } else {
                write!(f, "{prefix}[{n}:{}]", n + u16::from(count) - 1)
            }
        };
        match self {
            Operand::Sgpr { n, count } => range(f, "s", *n, *count),
            Operand::Vgpr { n, count } => range(f, "v", *n, *count),
            Operand::Ttmp { n, count } => range(f, "ttmp", *n, *count),
            Operand::Special(s) => write!(f, "{s}"),
            Operand::Int(v) => write!(f, "{v}"),
            Operand::Float(text, _) => write!(f, "{text}"),
            Operand::Literal(v) => write!(f, "0x{v:x}"),
            Operand::Imm(v) => {
                if *v < 0 {
                    write!(f, "{v}")
                } else {
                    write!(f, "0x{v:x}")
                }
            }
            Operand::Attr { n, chan } => write!(
                f,
                "attr{n}.{}",
                ['x', 'y', 'z', 'w'][usize::from(*chan & 3)]
            ),
            Operand::InterpParam(p) => write!(f, "{p}"),
            Operand::ExpTarget(t) => write!(f, "{}", exp_target(*t)),
            Operand::Off => write!(f, "off"),
        }
    }
}

impl fmt::Display for Inst {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self.ext {
            Some(Extension::Sdwa(_)) => write!(f, "{}_sdwa", self.name.trim_end_matches("_e32"))?,
            Some(Extension::Dpp(_)) => write!(f, "{}_dpp", self.name.trim_end_matches("_e32"))?,
            None => write!(f, "{}", self.name)?,
        }
        let m = &self.mods;
        for (i, op) in self.ops.iter().enumerate() {
            f.write_str(if i == 0 { " " } else { ", " })?;
            let s = if i >= self.first_src {
                i - self.first_src
            } else {
                usize::MAX
            };
            let neg = matches!(self.format, Format::Vop3) && s < 3 && m.neg & (1 << s) != 0;
            let abs = matches!(self.format, Format::Vop3) && s < 3 && m.abs & (1 << s) != 0;
            if i == 1 && self.format == Format::Mimg && !self.nsa.is_empty() {
                // NSA addresses, as LLVM prints them: [v4, v7]
                write!(f, "[v{}", op.vgpr().map_or(0, |(n, _)| n))?;
                for v in &self.nsa {
                    write!(f, ", v{v}")?;
                }
                f.write_str("]")?;
                continue;
            }
            match (neg, abs) {
                (true, true) => write!(f, "-|{op}|")?,
                (true, false) => write!(f, "-{op}")?,
                (false, true) => write!(f, "|{op}|")?,
                (false, false) => write!(f, "{op}")?,
            }
        }
        match self.format {
            Format::Mubuf | Format::Mtbuf => {
                if self.format == Format::Mtbuf {
                    match crate::opcodes::BUF_FORMATS
                        .iter()
                        .find(|(v, _)| *v == u16::from(m.buf_format))
                    {
                        Some((_, n)) => write!(f, " format:[{n}]")?,
                        None => write!(f, " format:{}", m.buf_format)?,
                    }
                }
                if m.offen {
                    f.write_str(" offen")?;
                }
                if m.idxen {
                    f.write_str(" idxen")?;
                }
                if m.offset != 0 {
                    write!(f, " offset:{}", m.offset)?;
                }
            }
            Format::Mimg => write!(
                f,
                " dmask:0x{:x} dim:SQ_RSRC_IMG_{}",
                m.dmask,
                DIMS[usize::from(m.dim & 7)]
            )?,
            Format::Exp => {
                if m.done {
                    f.write_str(" done")?;
                }
                if m.compr {
                    f.write_str(" compr")?;
                }
                if m.vm {
                    f.write_str(" vm")?;
                }
            }
            Format::Vop3p => {
                let shown = (self.ops.len() - self.first_src).min(3);
                let list = |v: u8| {
                    (0..shown)
                        .map(|i| ((v >> i) & 1).to_string())
                        .collect::<Vec<_>>()
                        .join(",")
                };
                if m.op_sel != 0 {
                    write!(f, " op_sel:[{}]", list(m.op_sel))?;
                }
                if m.op_sel_hi != 0 {
                    write!(f, " op_sel_hi:[{}]", list(m.op_sel_hi))?;
                }
            }
            Format::Vop3 => {
                if m.high {
                    f.write_str(" high")?;
                }
                if m.clamp {
                    f.write_str(" clamp")?;
                }
                match m.omod {
                    1 => f.write_str(" mul:2")?,
                    2 => f.write_str(" mul:4")?,
                    3 => f.write_str(" div:2")?,
                    _ => {}
                }
            }
            _ => {}
        }
        if m.glc {
            f.write_str(" glc")?;
        }
        if m.slc {
            f.write_str(" slc")?;
        }
        if m.dlc {
            f.write_str(" dlc")?;
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::{address_count, decode};

    #[test]
    fn address_count_matches_isa() {
        // Dimensions: 0=1D, 1=2D, 2=3D, 3=CUBE, 4=1D_ARRAY, 5=2D_ARRAY.
        assert_eq!(address_count("image_sample", 0), 1);
        assert_eq!(address_count("image_sample", 1), 2);
        assert_eq!(address_count("image_sample", 2), 3);
        assert_eq!(address_count("image_sample", 4), 2);
        assert_eq!(address_count("image_sample", 5), 3);

        // _cl must not double-count _c; _cd is coarse derivatives, not _c.
        assert_eq!(address_count("image_sample_cl", 1), 3);
        assert_eq!(address_count("image_sample_c", 1), 3);
        assert_eq!(address_count("image_sample_c_cl", 1), 4);
        assert_eq!(address_count("image_sample_l", 1), 3);
        assert_eq!(address_count("image_sample_lz", 1), 2);
        assert_eq!(address_count("image_sample_b", 1), 3);
        assert_eq!(address_count("image_sample_o", 1), 3);
        assert_eq!(address_count("image_sample_d", 1), 6);
        assert_eq!(address_count("image_sample_cd", 1), 6);
        assert_eq!(address_count("image_sample_d", 2), 9);
        assert_eq!(address_count("image_sample_d", 5), 7);
        assert_eq!(address_count("image_sample_c_l_o", 1), 5);

        assert_eq!(address_count("image_gather4", 1), 2);
        assert_eq!(address_count("image_gather4_c", 1), 3);
        assert_eq!(address_count("image_gather4_c_lz_o", 1), 4);

        assert_eq!(address_count("image_load", 1), 2);
        assert_eq!(address_count("image_load_mip", 1), 3);
        assert_eq!(address_count("image_get_lod", 1), 2);
    }

    #[test]
    fn decodes_f16_interpolation() {
        // Encodings from llvm-mc -arch=amdgcn -mcpu=gfx1030 -show-encoding.
        let insts = decode(&[
            0xd7420000, 0x02020400, // v_interp_p1ll_f16 v0, v2, attr0.x
            0xd7420000, 0x02020541, // v_interp_p1ll_f16 v0, v2, attr1.y high
            0xd7430000, 0x040e0400, // v_interp_p1lv_f16 v0, v2, attr0.x, v3
            0xd75a0000, 0x04160400, // v_interp_p2_f16 v0, v2, attr0.x, v5
            0xbf810000, // s_endpgm
        ])
        .unwrap();
        assert_eq!(insts[0].to_string(), "v_interp_p1ll_f16 v0, v2, attr0.x");
        assert_eq!(
            insts[1].to_string(),
            "v_interp_p1ll_f16 v0, v2, attr1.y high"
        );
        assert_eq!(
            insts[2].to_string(),
            "v_interp_p1lv_f16 v0, v2, attr0.x, v3"
        );
        assert_eq!(insts[3].to_string(), "v_interp_p2_f16 v0, v2, attr0.x, v5");
    }

    #[test]
    fn sdwa_and_dpp_words_name_their_sources() {
        use super::{Dpp8, Dpp16, Extension, Operand, Sdwa};

        // v_add_f32_sdwa v0, v1, v2 clamp mul:2 (llvm-mc, gfx1030).
        let s = Sdwa::parse(0x0606_7601);
        assert_eq!(s.dst_sel, 6);
        assert_eq!(s.dst_unused, 2);
        assert!(s.clamp);
        assert_eq!(s.omod, 1);
        assert!(!s.src0_abs && !s.src0_neg && !s.src0_sext);

        // v_add_f32_sdwa v0, |v1|, -v2.
        let s = Sdwa::parse(0x1626_1601);
        assert!(s.src0_abs && !s.src0_neg);
        assert!(s.src1_neg && !s.src1_abs);

        // v_add_f32_dpp v0, v1, v2 row_shr:1 bound_ctrl:1 (the bit that returns 0).
        let d = Dpp16::parse(0xff09_1101);
        assert_eq!(d.ctrl, 0x111);
        assert!(d.bound_zero);
        assert!(!d.fi);
        assert_eq!(d.row_mask, 0xf);
        assert_eq!(d.bank_mask, 0xf);
        assert_eq!(d.src0, 1);

        // v_mov_b32_dpp v0, v1 dpp8:[0,1,2,3,4,5,6,7], fi clear (marker 233).
        let d8 = Dpp8::parse(0xfac6_8801, false);
        assert_eq!(d8.src0, 1);
        assert_eq!(d8.sel, 0xfac688);
        let lanes: Vec<u32> = (0..8).map(|i| (d8.sel >> (3 * i)) & 7).collect();
        assert_eq!(lanes, vec![0, 1, 2, 3, 4, 5, 6, 7]);

        // The marker operand is replaced by the register the extension word names.
        let insts = decode(&[0x3600_04f9, 0x0000_1001, 0xbf81_0000]).unwrap();
        assert!(matches!(insts[0].ext, Some(Extension::Sdwa(_))));
        assert_eq!(
            insts[0].ops,
            vec![
                Operand::Vgpr { n: 0, count: 1 },
                Operand::Vgpr { n: 1, count: 1 },
                Operand::Vgpr { n: 2, count: 1 },
            ]
        );
        assert_eq!(insts[0].to_string(), "v_and_b32_sdwa v0, v1, v2");

        // v_add_f32_sdwa v0, s1, v2: src0 is scalar.
        let insts = decode(&[0x0600_04f9, 0x0686_1601, 0xbf81_0000]).unwrap();
        assert_eq!(insts[0].ops[1], Operand::Sgpr { n: 1, count: 1 });

        // v_cmp_gt_u32_sdwa s4, sext(v1), v2: the mask destination is s4, not vcc.
        let insts = decode(&[0x7d88_04f9, 0x060a_8401, 0xbf81_0000]).unwrap();
        assert_eq!(insts[0].ops[0], Operand::Sgpr { n: 4, count: 1 });
        assert_eq!(Sdwa::vopc_dst(0x060a_8401), Some(4));
    }
}
