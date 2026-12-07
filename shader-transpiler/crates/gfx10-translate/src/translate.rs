//! GFX10.3 vertex and pixel shaders to HLSL, one rule per instruction.
//!
//! A port of the prototype `scripts/console-shader/translate.py`, which stays as the reference:
//! for the same input this module emits the same HLSL. Model (inferences from the console
//! compiler's listings for BetterXen's own HLSL and from the target build; AGENTS.md section 6):
//!
//! * VS user data: s[0:1] = vertex-buffer descriptor table (16-byte V#s), s2 = base vertex.
//!   Both stages: s8 = 32-bit pointer to root parameter 0's descriptor table (32-byte entries).
//! * A buffer V# loaded from the root table is a constant buffer; an 8-dword T# is a texture.
//! * A VS that starts with `s_swappc_b64 s[4:5], s[4:5]` calls the vertex-fetch subroutine the
//!   console runtime builds from the input layout: input element k arrives in v[4+4k : 7+4k].
//! * PS v0:v1 are barycentrics; `v_interp_p2 ... attrN.c` is attribute N, component c.
//! * VS `exp paramN` pairs with PS `attrN`; `exp pos0` is the position.
//!
//! HLSL resources use register space 100; the shim widens each title root signature with
//! overlapping ranges in that space so table entry k is register k. Only straight-line code with
//! the instructions below is accepted; anything else is refused with the reason.
//!
//! Adding an instruction: an entry in one of the family tables ([`VOP2_UINT`], [`VOP2_FLOAT`],
//! [`VOP1_FLOAT`], [`SOP2_UINT`]) when it fits one, otherwise an arm in [`Translator::step`].
//! Each needs a test in tests/translate.rs.

use crate::decode::{Dpp8, Dpp16, Extension, Format, Inst, Operand, Sdwa};
use crate::opcodes::BUF_FORMATS;
use crate::sampler::{INLINE_SAMPLER_SPACE, bank_register, decode_sampler};
use std::collections::{BTreeMap, BTreeSet, HashMap};
use std::fmt;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Unsupported(pub String);

impl fmt::Display for Unsupported {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(&self.0)
    }
}

impl std::error::Error for Unsupported {}

fn refuse<T>(why: impl Into<String>) -> Result<T, Unsupported> {
    Err(Unsupported(why.into()))
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Stage {
    Vertex,
    Pixel,
    Compute,
    /// A mesh shader (DXIL program kind 13), run on the console as an NGG subgroup of 64-lane
    /// waves. See [`Translator::with_mesh`] for its entry registers and outputs.
    Mesh,
}

/// Where a scalar register's value came from.
#[derive(Debug, Clone, PartialEq, Eq)]
enum Prov {
    Sgpr(u16),
    Imm(u32),
    Unknown,
    /// Loaded through a descriptor whose own origin is not modelled (sampler tables).
    Smp(String),
    VertexBuffer(u32),
    /// A four-dword descriptor at byte offset `.1` of root table `.0`.
    TableDescriptor(u32, u32),
    /// A texture descriptor: entry `.1` of root parameter `.0`'s table.
    Texture(u32, u32),
    /// A texture descriptor at an index computed by the shader in root parameter `.0`'s table;
    /// SGPR `.1` holds the entry index (descriptor indexing).
    TextureAt(u32, u16),
    /// A four-dword buffer descriptor at an index computed by the shader in root parameter `.0`'s
    /// table; SGPR `.1` holds the entry index. Read through [`BUFFER_ARRAY_SPACE`].
    BufferAt(u32, u16),
    /// A descriptor whose heap index was captured at scalar load slot `.1`.
    HeapDescriptor(HeapKind, usize),
    CbWord(u32, u32, u32),
    /// Root value `.0` (a 32-bit value of the packed root arguments), read from memory.
    Root(u32),
    /// The high half of root parameter `.0`'s address with a buffer stride of `.1` bytes ORed
    /// in: word 1 of the buffer descriptor a shader builds for a root CBV, SRV or UAV.
    RootHigh(usize, u32),
}

/// What a root parameter is (D3D12_ROOT_PARAMETER_TYPE).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum RootKind {
    Table,
    Constants,
    Cbv,
    Srv,
    Uav,
}

/// One root parameter of the pipeline's root signature.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct RootParameter {
    pub kind: RootKind,
    /// Constants: how many 32-bit values. Otherwise unused.
    pub values: u32,
    /// Constants and root descriptors: the title's register and space.
    pub register: u32,
    pub space: u32,
}

/// The layout of a root signature (docs/research/console-shader-abi.md, "Graphics stages").
///
/// A shader receives its root arguments as packed 32-bit values in parameter order: one for a
/// table pointer, two for a root CBV, SRV or UAV (a 64-bit address, low half first), one per
/// constant. Value d is in s(8 + d), or with `memory_based` at byte 4 * d of root data whose
/// address is in s0 and the low byte of s1.
#[derive(Debug, Clone, PartialEq, Eq, Default)]
pub struct RootLayout {
    pub parameters: Vec<RootParameter>,
    /// D3D12XBOX_ROOT_SIGNATURE_FLAG_FORCE_MEMORY_BASED_ABI.
    pub memory_based: bool,
    /// The D3D12 root signature flags passed by the caller.
    pub flags: u32,
}

impl RootLayout {
    fn size(p: &RootParameter) -> u32 {
        match p.kind {
            RootKind::Table => 1,
            RootKind::Constants => p.values,
            RootKind::Cbv | RootKind::Srv | RootKind::Uav => 2,
        }
    }

    /// Total packed 32-bit root values across all parameters.
    pub fn total_dwords(&self) -> u32 {
        self.parameters.iter().map(Self::size).sum()
    }

    /// The directly indexed heap whose pointer follows the declared root values.
    fn direct_heap(&self, d: u32) -> Option<HeapKind> {
        let first: u32 = self.parameters.iter().map(Self::size).sum();
        let resource = self.flags & RESOURCE_HEAP_DIRECTLY_INDEXED != 0;
        let sampler = self.flags & SAMPLER_HEAP_DIRECTLY_INDEXED != 0;
        match d.checked_sub(first)? {
            0 if resource => Some(HeapKind::Resource),
            i if sampler && i == u32::from(resource) => Some(HeapKind::Sampler),
            _ => None,
        }
    }

    /// The parameter root value `d` belongs to, and which of its values it is.
    fn locate(&self, d: u32) -> Option<(usize, u32)> {
        let mut first = 0;
        for (i, p) in self.parameters.iter().enumerate() {
            let size = Self::size(p);
            if d < first + size {
                return Some((i, d - first));
            }
            first += size;
        }
        None
    }
}

/// Directly indexed descriptor heaps, in ACO user-data order.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum HeapKind {
    Resource,
    Sampler,
}

const RESOURCE_HEAP_DIRECTLY_INDEXED: u32 = 0x400;
const SAMPLER_HEAP_DIRECTLY_INDEXED: u32 = 0x800;

impl HeapKind {
    fn offset_shift(self) -> u32 {
        match self {
            Self::Resource => 5,
            Self::Sampler => 4,
        }
    }
}

/// The table a descriptor is loaded from.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum TableRef {
    VertexBuffers,
    Root(u32),
    Heap(HeapKind),
}

/// A vertex input element the host input layout provides.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct InputElement {
    pub semantic: usize,
    pub format: &'static str,
    pub slot: u32,
    pub offset: u32,
    pub components: usize,
    pub float: bool,
}

/// DXGI format numbers of the input-element formats.
pub fn dxgi(format: &str) -> u32 {
    match format {
        "R32_UINT" => 42,
        "R32G32_UINT" => 17,
        "R32G32B32_UINT" => 7,
        "R32G32B32A32_UINT" => 3,
        "R8G8B8A8_UNORM" => 28,
        "R16G16_FLOAT" => 34,
        "R16G16B16A16_FLOAT" => 10,
        "R32_FLOAT" => 41,
        "R32G32_FLOAT" => 16,
        "R32G32B32_FLOAT" => 6,
        "R32G32B32A32_FLOAT" => 2,
        _ => 0,
    }
}

/// Typed buffer loads (`buffer_load_format_*`, #822). Their data format is in the buffer
/// descriptor, which is only known when the work is submitted, so the translated shader reads the
/// bytes raw and unpacks them by a format code that `d3d12_xs` puts in a root constant: one 32-bit
/// code per typed binding, slot k of the constants at `b0, space` [`FORMAT_SPACE`], in the order of
/// the `USE FMT <root parameter> <entry>` layout lines. The code:
///
/// * bits 3:0, the kind: [`FORMAT_KIND_RAW`] (not a format translated here: d3d12_xs logs it, and
///   the shader returns the raw dwords), [`FORMAT_KIND_32`] (32-bit components),
///   [`FORMAT_KIND_16_FLOAT`] (16-bit floats), [`FORMAT_KIND_8_UNORM`] (8-bit UNORM),
///   [`FORMAT_KIND_10_10_10_2_UNORM`];
/// * bits 6:4, the components the format has (1 to 4). Components it lacks read 0, and w reads
///   1 (D3D12's default component mapping);
/// * bit 7, an integer format: a missing w reads integer 1, not 1.0;
/// * bits 15:8, the element size in bytes: the index stride of an `idxen` load.
pub const FORMAT_KIND_RAW: u32 = 0;
pub const FORMAT_KIND_32: u32 = 1;
pub const FORMAT_KIND_16_FLOAT: u32 = 2;
pub const FORMAT_KIND_8_UNORM: u32 = 3;
pub const FORMAT_KIND_10_10_10_2_UNORM: u32 = 4;
/// Register space of the format codes' root constants (`d3d12_xs` widen()).
pub const FORMAT_SPACE: u32 = 300;
/// Typed bindings one pipeline may read: the root constants `d3d12_xs` appends.
pub const FORMAT_SLOTS: usize = 8;
/// Register space of the descriptor counts of the bound heaps (`uint2 bx_heap_count`: resource,
/// sampler), root constants `d3d12_xs` widen() appends to a root signature that indexes a heap
/// directly. A pipeline that reads them has a `USE HEAPS` layout line. A heap read whose index is
/// not below its heap's count reads zero and touches no descriptor.
pub const HEAP_COUNT_SPACE: u32 = 301;

/// Descriptor indexing: a descriptor the shader loads from a table entry it computes. `d3d12_xs`
/// gives each such table of a draw or dispatch its own run of host descriptors (an "array slice"),
/// bound through a root table it appends for root parameter i, and fills it at submission:
///
/// * slot 1: the slice's metadata, `ByteAddressBuffer bxarrmeta{i} : register(t0, space
///   ARRAY_META_SPACE + i)`. Word 0 is the number of entries of the table the slice holds (n);
///   words 1 + 2e and 2 + 2e are entry e's format code (as [`FORMAT_KIND_32`] and its neighbours, 0
///   when it is not a typed buffer view) and its element stride in bytes (slot 0 is unused);
/// * slot 2 + 4e: entry e as a 2D texture.
/// * slot 3 + 4e: entry e as a raw buffer.
/// * slot 4 + 4e: entry e as a 1D texture.
/// * slot 5 + 4e: entry e as a 2D array texture.
///
/// Every range starts at its own first slot and advances four slots per entry. The slice holds
/// n + 1 entries, the last always null, and a computed index is clamped to n. Each range contains
/// only views of its own kind or matching null views. The layout uses `USE TEXARR <root parameter>
/// <dim>` (the MIMG field: 0 1D, 1 2D, 5 2D array) and `USE BUFARR <root parameter>`.
pub const TEXTURE_ARRAY_SPACE_2D: u32 = 400;
pub const TEXTURE_ARRAY_SPACE_2D_ARRAY: u32 = 500;
pub const BUFFER_ARRAY_SPACE: u32 = 600;
pub const ARRAY_META_SPACE: u32 = 700;
pub const TEXTURE_ARRAY_SPACE_1D: u32 = 800;
const ARRAY_DESCRIPTOR_STRIDE: u32 = 4;

/// tbuffer formats with a host input format: (buffer format, DXGI name, components, float).
const TBUF_FORMATS: &[(&str, &str, usize, bool)] = &[
    ("BUF_FMT_8_8_8_8_UNORM", "R8G8B8A8_UNORM", 4, true),
    ("BUF_FMT_16_16_FLOAT", "R16G16_FLOAT", 2, true),
    ("BUF_FMT_16_16_16_16_FLOAT", "R16G16B16A16_FLOAT", 4, true),
    ("BUF_FMT_32_32_FLOAT", "R32G32_FLOAT", 2, true),
];

/// Two-source integer operations: `{a}`, `{b}` are uint expressions. The names cover the VOP2
/// (`_e32`), VOP3 (`_e64`) and VOP3-only (no suffix) forms.
pub const VOP2_UINT: &[(&str, &str)] = &[
    ("v_lshlrev_b32", "({b} << ({a} & 31u))"),
    ("v_lshrrev_b32", "({b} >> ({a} & 31u))"),
    ("v_ashrrev_i32", "(uint)((int){b} >> ({a} & 31u))"),
    ("v_and_b32", "({a} & {b})"),
    ("v_or_b32", "({a} | {b})"),
    ("v_xor_b32", "({a} ^ {b})"),
    ("v_bcnt_u32_b32", "(countbits({a}) + {b})"),
    ("v_sub_nc_u32", "({a} - {b})"),
    ("v_subrev_nc_u32", "({b} - {a})"),
    ("v_mul_u32_u24", "(({a} & 0xffffffu) * ({b} & 0xffffffu))"),
    ("v_min_u32", "min({a}, {b})"),
    ("v_max_u32", "max({a}, {b})"),
    ("v_min_i32", "(uint)min((int){a}, (int){b})"),
    ("v_max_i32", "(uint)max((int){a}, (int){b})"),
    ("v_mul_lo_u32", "({a} * {b})"),
    (
        "v_mul_hi_u32",
        "(uint)(((uint64_t){a} * (uint64_t){b}) >> 32)",
    ),
];

/// Two-source float operations: `{a}`, `{b}` are float expressions. `(name, e32 form, e64 form)`:
/// the prototype printed some VOP3 forms with extra parentheses, kept for identical output.
pub const VOP2_FLOAT: &[(&str, &str, &str)] = &[
    ("v_mul_f32", "{a} * {b}", "{a} * {b}"),
    ("v_add_f32", "{a} + {b}", "{a} + {b}"),
    ("v_sub_f32", "{a} - {b}", "({a} - {b})"),
    ("v_subrev_f32", "({b} - {a})", "({b} - {a})"),
    ("v_max_f32", "max({a}, {b})", "max({a}, {b})"),
    ("v_min_f32", "min({a}, {b})", "min({a}, {b})"),
];

/// One-source float operations: `{a}` is a float expression. v_sin/v_cos take turns (x 2pi).
pub const VOP1_FLOAT: &[(&str, &str)] = &[
    ("v_rcp_f32", "(1.0f / {a})"),
    ("v_rsq_f32", "rsqrt({a})"),
    ("v_sqrt_f32", "sqrt({a})"),
    ("v_floor_f32", "floor({a})"),
    ("v_fract_f32", "frac({a})"),
    ("v_exp_f32", "exp2({a})"),
    ("v_log_f32", "log2({a})"),
    ("v_trunc_f32", "trunc({a})"),
    ("v_rndne_f32", "round({a})"),
    ("v_ceil_f32", "ceil({a})"),
    ("v_cvt_f32_u32", "(float)asuint({a})"),
    ("v_cvt_f32_i32", "(float)asint({a})"),
    ("v_sin_f32", "sin({a} * 6.2831853f)"),
    ("v_rcp_iflag_f32", "(1.0f / {a})"),
    ("v_cos_f32", "cos({a} * 6.2831853f)"),
];

/// Two-source scalar operations on uint expressions; the destination's provenance is unknown.
pub const SOP2_UINT: &[(&str, &str)] = &[
    ("s_or_b32", "({a} | {b})"),
    ("s_and_b32", "({a} & {b})"),
    ("s_xor_b32", "({a} ^ {b})"),
    ("s_mul_i32", "({a} * {b})"),
    ("s_add_u32", "({a} + {b})"),
    ("s_sub_u32", "({a} - {b})"),
    ("s_lshr_b32", "({a} >> ({b} & 31u))"),
    ("s_ashr_i32", "(uint)((int){a} >> ({b} & 31u))"),
    ("s_min_u32", "min({a}, {b})"),
    ("s_max_u32", "max({a}, {b})"),
    // Signed forms: the same bits for add and subtract; signed compare for min and max.
    ("s_add_i32", "({a} + {b})"),
    ("s_sub_i32", "({a} - {b})"),
    ("s_min_i32", "(uint)min((int){a}, (int){b})"),
    ("s_max_i32", "(uint)max((int){a}, (int){b})"),
    (
        "s_mul_hi_u32",
        "(uint)(((uint64_t){a} * (uint64_t){b}) >> 32)",
    ),
];

/// One-source conversions from a uint expression `{a}` to a float result.
pub const VOP1_FROM_UINT: &[(&str, &str)] = &[
    ("v_cvt_f32_ubyte0", "(float)({a} & 0xffu)"),
    ("v_cvt_f32_ubyte1", "(float)(({a} >> 8) & 0xffu)"),
    ("v_cvt_f32_ubyte2", "(float)(({a} >> 16) & 0xffu)"),
    ("v_cvt_f32_ubyte3", "(float)({a} >> 24)"),
];

/// One-source conversions from a float expression `{a}` to a uint result. v_cvt_u32_f32 rounds
/// toward zero and clamps as the ISA defines: NaN and negative values give 0, values of 2^32 and
/// above give 0xffffffff.
pub const VOP1_TO_UINT: &[(&str, &str)] = &[(
    "v_cvt_u32_f32",
    "(isnan({a}) ? 0u : ({a} >= 4294967296.0f ? 0xffffffffu : (uint)max({a}, 0.0f)))",
)];

/// Three-source integer operations (VOP3 only): `{a}`, `{b}`, `{c}` are uint expressions.
/// v_bfe_u32 extracts {c}[4:0] bits from bit {b}[4:0]; a width of 0 gives 0.
pub const VOP3_UINT3: &[(&str, &str)] = &[
    ("v_lshl_add_u32", "(({a} << ({b} & 31u)) + {c})"),
    ("v_add_lshl_u32", "(({a} + {b}) << ({c} & 31u))"),
    ("v_lshl_or_b32", "(({a} << ({b} & 31u)) | {c})"),
    ("v_and_or_b32", "(({a} & {b}) | {c})"),
    ("v_or3_b32", "({a} | {b} | {c})"),
    ("v_xor3_b32", "({a} ^ {b} ^ {c})"),
    ("v_xad_u32", "(({a} ^ {b}) + {c})"),
    ("v_add3_u32", "({a} + {b} + {c})"),
    ("v_min3_u32", "min(min({a}, {b}), {c})"),
    ("v_max3_u32", "max(max({a}, {b}), {c})"),
    ("v_med3_u32", "max(min({a}, {b}), min(max({a}, {b}), {c}))"),
    ("v_min3_i32", "(uint)min(min((int){a}, (int){b}), (int){c})"),
    ("v_max3_i32", "(uint)max(max((int){a}, (int){b}), (int){c})"),
    (
        "v_med3_i32",
        "(uint)max(min((int){a}, (int){b}), min(max((int){a}, (int){b}), (int){c}))",
    ),
    ("v_bfi_b32", "(({a} & {b}) | (~{a} & {c}))"),
    // RDNA 2 ISA: D = S0[23:0] * S1[23:0] + S2, low 32 bits.
    (
        "v_mad_u32_u24",
        "((({a} & 0xffffffu) * ({b} & 0xffffffu)) + {c})",
    ),
    // RDNA 2 ISA: D = S0[23:0] * S1[23:0] + S2 with signed 24-bit sources (VOP3 322).
    (
        "v_mad_i32_i24",
        "(uint)((((int)({a} << 8u)) >> 8) * (((int)({b} << 8u)) >> 8) + (int){c})",
    ),
    (
        "v_bfe_u32",
        "((({c} & 31u) == 0u) ? 0u : (({b} & 31u) + ({c} & 31u) >= 32u ? ({a} >> ({b} & 31u)) : (({a} >> ({b} & 31u)) & ((1u << ({c} & 31u)) - 1u))))",
    ),
    (
        "v_alignbit_b32",
        "((({c} & 31u) == 0u) ? ({b}) : (({a} << (32u - ({c} & 31u))) | ({b} >> ({c} & 31u))))",
    ),
];

/// Instructions with no HLSL counterpart (scheduling, waits, helper-lane bookkeeping).
const IGNORED: &[&str] = &[
    "s_waitcnt",
    "s_waitcnt_vscnt",
    "s_waitcnt_vmcnt",
    "s_waitcnt_lgkmcnt",
    "s_waitcnt_expcnt",
    "s_waitcnt_depctr",
    "s_clause",
    "s_inst_prefetch",
    "s_setprio",
    "s_nop",
    "s_wqm_b64",
    "s_wqm_b32",
    "s_endpgm",
    "v_nop",
];

/// The execution mask register of a 64-lane (`exec`) or 32-lane (`exec_lo`) wave.
fn is_exec(op: &Operand) -> bool {
    matches!(op, Operand::Special("exec" | "exec_lo"))
}

fn base_name(name: &str) -> (&str, &str) {
    if let Some(b) = name.strip_suffix("_e32") {
        (b, "_e32")
    } else if let Some(b) = name.strip_suffix("_e64") {
        (b, "_e64")
    } else {
        (name, "")
    }
}

/// The user-data SGPRs that hold root-parameter descriptor-table pointers: s8 is root parameter
/// 0's table, s9 root parameter 1's, and so on (inference from the console compiler's listings and
/// the target build: tables are read through `s_mov_b32 sN, s(8+k); s_mov_b32 sN+1, 0`).
const FIRST_TABLE_SGPR: u16 = 8;
/// The first root-data SGPR of a mesh shader (see [`Translator::with_mesh`]).
const FIRST_MESH_ROOT_SGPR: u16 = 16;
const TABLE_COUNT: u16 = 8;

/// The HLSL name suffix of entry `entry` of root parameter `table`'s table: `{entry}` for table 0
/// (the names the prototype used), `{table}_{entry}` for the others. Registers are entry `entry`
/// in space `100 + table`.
fn res_suffix(table: u32, entry: u32) -> String {
    if table == 0 {
        format!("{entry}")
    } else {
        format!("{table}_{entry}")
    }
}

/// HLSL for typed loads from table buffer `cb{n}` whose format code is in slot `k`: the dword at
/// any byte address (`bx_cbw{n}`), and the unpacked element (`bx_fmtload{n}(index, byte offset)`).
/// UNORM values are c / (2^bits - 1); 16-bit floats are widened exactly by f16tof32.
fn typed_load_helpers(n: &str, k: usize) -> Vec<String> {
    let code = format!("bx_fmt[{}][{}]", k / 4, k % 4);
    vec![
        format!(
            "uint bx_cbw{n}(uint a) {{ uint lo = cb{n}_word(a >> 2); uint s = (a & 3u) * 8u; \
return s == 0u ? lo : ((lo >> s) | (cb{n}_word((a >> 2) + 1u) << (32u - s))); }}"
        ),
        format!(
            "uint4 bx_fmtload{n}(uint index, uint offset) {{ uint c = {code}; {} }}",
            unpack_body(&format!("bx_cbw{n}("))
        ),
    ]
}

/// The body of a typed load's unpack, after `uint c` (the format code) is set: reads the element
/// at `index` (stride from the code) plus `offset` through `read` (a call prefix taking a byte
/// address and a closing parenthesis) and returns it as the console instruction does.
fn unpack_body(read: &str) -> String {
    format!(
        "uint kind = c & 15u; \
uint a = index * ((c >> 8) & 255u) + offset; \
uint4 w = uint4({read}a), {read}a + 4u), {read}a + 8u), {read}a + 12u)); \
if (kind == {raw}u) return w; uint4 r = w; \
if (kind == {f16}u) r = uint4(asuint(f16tof32(w.x)), asuint(f16tof32(w.x >> 16)), asuint(f16tof32(w.y)), asuint(f16tof32(w.y >> 16))); \
if (kind == {u8}u) r = uint4(asuint(float(w.x & 255u) / 255.0f), asuint(float((w.x >> 8) & 255u) / 255.0f), \
asuint(float((w.x >> 16) & 255u) / 255.0f), asuint(float(w.x >> 24) / 255.0f)); \
if (kind == {u1010102}u) r = uint4(asuint(float(w.x & 1023u) / 1023.0f), asuint(float((w.x >> 10) & 1023u) / 1023.0f), \
asuint(float((w.x >> 20) & 1023u) / 1023.0f), asuint(float(w.x >> 30) / 3.0f)); \
uint comps = (c >> 4) & 7u; if (comps < 2u) r.y = 0u; if (comps < 3u) r.z = 0u; \
if (comps < 4u) r.w = (c & 128u) != 0u ? 1u : 0x3f800000u; return r;",
        raw = FORMAT_KIND_RAW,
        f16 = FORMAT_KIND_16_FLOAT,
        u8 = FORMAT_KIND_8_UNORM,
        u1010102 = FORMAT_KIND_10_10_10_2_UNORM,
    )
}

/// HLSL for typed stores to table UAV buffer `uavbuf{n}` whose format code is in slot `k`:
/// `bx_fmtstore{n}(index, byte offset, values, count)`. Packs into raw/32-bit, f16, 8-bit UNORM,
/// or 10-10-10-2 UNORM matching `unpack_body` / `kBufferFormats`.
fn typed_store_helpers(n: &str, k: usize) -> Vec<String> {
    let code = format!("bx_fmt[{}][{}]", k / 4, k % 4);
    vec![format!(
        "void bx_fmtstore{n}(uint index, uint offset, uint4 v, uint count) {{ \
uint c = {code}; uint kind = c & 15u; uint comps = (c >> 4) & 7u; \
uint a = index * ((c >> 8) & 255u) + offset; \
if (kind == {raw}u || kind == {f32}u) {{ \
uint n = (kind == {f32}u && comps > 0u) ? min(count, comps) : count; \
if (n >= 1u) uavbuf{n}.Store(a, v.x); \
if (n >= 2u) uavbuf{n}.Store(a + 4u, v.y); \
if (n >= 3u) uavbuf{n}.Store(a + 8u, v.z); \
if (n >= 4u) uavbuf{n}.Store(a + 12u, v.w); return; }} \
if (kind == {f16}u) {{ \
uint h0 = f32tof16(asfloat(v.x)); \
uint h1 = count >= 2u ? f32tof16(asfloat(v.y)) : 0u; \
uint h2 = count >= 3u ? f32tof16(asfloat(v.z)) : 0u; \
uint h3 = count >= 4u ? f32tof16(asfloat(v.w)) : 0u; \
if (comps == 4u) {{ uavbuf{n}.Store(a, h0 | (h1 << 16u)); uavbuf{n}.Store(a + 4u, h2 | (h3 << 16u)); }} \
else if (comps == 2u) {{ uavbuf{n}.Store(a, h0 | (h1 << 16u)); }} \
else {{ uint s = (a & 2u) * 8u; uavbuf{n}.InterlockedAnd(a & ~3u, ~(0xffffu << s)); uavbuf{n}.InterlockedOr(a & ~3u, (h0 & 0xffffu) << s); }} \
return; }} \
if (kind == {u8}u) {{ \
uint b0 = uint(round(saturate(asfloat(v.x)) * 255.0f)); \
uint b1 = count >= 2u ? uint(round(saturate(asfloat(v.y)) * 255.0f)) : 0u; \
uint b2 = count >= 3u ? uint(round(saturate(asfloat(v.z)) * 255.0f)) : 0u; \
uint b3 = count >= 4u ? uint(round(saturate(asfloat(v.w)) * 255.0f)) : 0u; \
if (comps == 4u) {{ uavbuf{n}.Store(a, b0 | (b1 << 8u) | (b2 << 16u) | (b3 << 24u)); }} \
else if (comps == 2u) {{ uint s = (a & 2u) * 8u; uavbuf{n}.InterlockedAnd(a & ~3u, ~(0xffffu << s)); uavbuf{n}.InterlockedOr(a & ~3u, (b0 | (b1 << 8u)) << s); }} \
else {{ uint s = (a & 3u) * 8u; uavbuf{n}.InterlockedAnd(a & ~3u, ~(0xffu << s)); uavbuf{n}.InterlockedOr(a & ~3u, (b0 & 0xffu) << s); }} \
return; }} \
if (kind == {u1010102}u) {{ \
uint r0 = uint(round(saturate(asfloat(v.x)) * 1023.0f)); \
uint r1 = count >= 2u ? uint(round(saturate(asfloat(v.y)) * 1023.0f)) : 0u; \
uint r2 = count >= 3u ? uint(round(saturate(asfloat(v.z)) * 1023.0f)) : 0u; \
uint r3 = count >= 4u ? uint(round(saturate(asfloat(v.w)) * 3.0f)) : 0u; \
uavbuf{n}.Store(a, r0 | (r1 << 10u) | (r2 << 20u) | (r3 << 30u)); return; }} \
}}",
        raw = FORMAT_KIND_RAW,
        f32 = FORMAT_KIND_32,
        f16 = FORMAT_KIND_16_FLOAT,
        u8 = FORMAT_KIND_8_UNORM,
        u1010102 = FORMAT_KIND_10_10_10_2_UNORM,
    )]
}

fn texture_array_kind(dim: u8) -> Option<(&'static str, &'static str, u32)> {
    match dim {
        0 => Some(("Texture1D", "1d", TEXTURE_ARRAY_SPACE_1D)),
        1 => Some(("Texture2D", "2d", TEXTURE_ARRAY_SPACE_2D)),
        5 => Some(("Texture2DArray", "2darray", TEXTURE_ARRAY_SPACE_2D_ARRAY)),
        _ => None,
    }
}

/// HLSL for the array slice of root parameter `t`'s table (see [`ARRAY_META_SPACE`]): the clamped
/// entry (`bx_arre{t}`) and, with `buffers`, the buffer array and its reads: an aligned dword
/// (`bx_arrw{t}`), a dword at any byte address (`bx_arrb{t}`), the entry's stride
/// (`bx_arrstride{t}`) and a typed element (`bx_arrfmt{t}(entry, index, byte offset)`).
fn array_helpers(t: u32, buffers: bool) -> Vec<String> {
    let mut out = vec![
        format!(
            "ByteAddressBuffer bxarrmeta{t} : register(t0, space{});",
            ARRAY_META_SPACE + t
        ),
        format!("uint bx_arre{t}(uint i) {{ uint n = bxarrmeta{t}.Load(0u); return min(i, n); }}"),
    ];
    if buffers {
        out.extend([
            format!(
                "ByteAddressBuffer bxbufarr{t}[] : register(t0, space{});",
                BUFFER_ARRAY_SPACE + t
            ),
            format!(
                "uint bx_arrw{t}(uint i, uint a) {{ return bxbufarr{t}[bx_arre{t}(i) * {ARRAY_DESCRIPTOR_STRIDE}u].Load(a & ~3u); }}"
            ),
            format!(
                "uint bx_arrb{t}(uint i, uint a) {{ uint lo = bx_arrw{t}(i, a); uint s = (a & 3u) * 8u; \
return s == 0u ? lo : ((lo >> s) | (bx_arrw{t}(i, a + 4u) << (32u - s))); }}"
            ),
            format!(
                "uint bx_arrstride{t}(uint i) {{ return bxarrmeta{t}.Load(8u + 8u * bx_arre{t}(i)); }}"
            ),
            format!(
                "uint4 bx_arrfmt{t}(uint i, uint index, uint offset) {{ uint c = bxarrmeta{t}.Load(4u + 8u * bx_arre{t}(i)); {} }}",
                unpack_body(&format!("bx_arrb{t}(i, "))
            ),
        ]);
    }
    out
}

/// `vN = <value>;` as `vN = exec ? (<value>) : vN;`, keeping the line's indentation.
fn select_register_write(line: &str) -> Option<String> {
    let indent = &line[..line.len() - line.trim_start().len()];
    let t = line.trim();
    let (lhs, rhs) = t.strip_suffix(';')?.split_once(" = ")?;
    let reg = lhs
        .strip_prefix('v')
        .is_some_and(|n| !n.is_empty() && n.chars().all(|c| c.is_ascii_digit()));
    reg.then(|| format!("{indent}{lhs} = exec ? ({rhs}) : {lhs};"))
}

/// Instructions that need structured mode (#717).
fn needs_structure(name: &str) -> bool {
    name.starts_with("v_cmp")
        || name.starts_with("s_cmp_")
        || name.starts_with("s_cmpk_")
        || name.starts_with("s_cbranch")
        || name == "s_branch"
        || name.starts_with("v_cndmask")
        || name.starts_with("v_add_co_")
        || name.starts_with("v_sub_co_")
        || name.starts_with("v_subrev_co_")
        || matches!(name, "s_xor_b64" | "s_addc_u32")
        || name.starts_with("s_cselect")
        || name.contains("saveexec")
        || name.contains("wrexec")
        || name == "s_bfm_b64"
        || name == "s_bitreplicate_b64_b32"
        || name == "s_flbit_i32_b64"
        || name == "s_ff1_i32_b64"
        || name.starts_with("s_andn2")
        || name.starts_with("s_orn2")
        || name.starts_with("s_not_b")
}

/// The word a SOPP branch goes to: the next instruction plus SIMM16 words.
fn branch_target(inst: &Inst) -> Option<usize> {
    if inst.format != Format::Sopp
        || !(inst.name == "s_branch" || inst.name.starts_with("s_cbranch_"))
    {
        return None;
    }
    let Some(Operand::Int(simm)) = inst.ops.first() else {
        return None;
    };
    Some((inst.at as i64 + 1 + i64::from(*simm)) as usize)
}

/// Instructions that act per lane and so run only where `exec` is set. Compares and the
/// structured instructions handle exec themselves; exports and scalar instructions are not lane
/// instructions.
fn is_lane_instruction(inst: &Inst, stage: Stage) -> bool {
    let lane_format = matches!(
        inst.format,
        Format::Vop1
            | Format::Vop2
            | Format::Vop3
            | Format::Vop3p
            | Format::Vintrp
            | Format::Mubuf
            | Format::Mtbuf
            | Format::Mimg
            | Format::Ds
            | Format::Global
    );
    if !lane_format
        || inst.name.starts_with("v_cmp")
        || inst.name.starts_with("v_add_co_")
        || inst.name.starts_with("v_sub_co_")
        || inst.name.starts_with("v_subrev_co_")
        || inst.name.starts_with("v_readfirstlane")
        || inst.name.starts_with("v_readlane")
        || inst.name == "v_writelane_b32"
        // Read other lanes in uniform control flow and select their own write by `exec`.
        || inst.name.starts_with("v_permlane")
        // Reads other lanes in uniform control flow and selects its own write by `exec`.
        || inst.name == "ds_swizzle_b32"
    {
        return false;
    }
    if matches!(stage, Stage::Compute | Stage::Mesh) {
        // Compute wave64 cross-lane and LDS-write instructions emit a threadgroup barrier in
        // uniform control flow and predicate their own register/memory writes with `exec`.
        if inst.name.starts_with("v_permlane")
            || matches!(inst.ext, Some(Extension::Dpp(_)))
            || (inst.format == Format::Ds
                && (inst.name.contains("write") || inst.name.contains("store")))
        {
            return false;
        }
    }
    true
}

/// The lane `lane` reads with `v_permlane16_b32` (`x16` false) or `v_permlanex16_b32`, given the
/// lane selects S1 (`lo`, lanes 0-7 of a row) and S2 (`hi`, lanes 8-15) (RDNA 2 ISA VOP3 887, 888).
fn permlane_source(lane: &str, lo: &str, hi: &str, x16: bool) -> String {
    let row = if x16 {
        format!("(({lane} & ~31u) | (({lane} & 16u) ^ 16u))")
    } else {
        format!("({lane} & ~15u)")
    };
    format!("({row} | ((((({lane} & 8u) != 0u) ? ({hi}) : ({lo})) >> (({lane} & 7u) * 4u)) & 15u))")
}

/// The lane a `ds_swizzle_b32` lane reads, from its 16-bit offset (RDNA 2 ISA, "DS_SWIZZLE_B32
/// Details"): `offset[15]` set swizzles each group of 4 lanes (lane `4g + k` reads lane
/// `4g + offset[2k+1:2k]`); clear, each group of 32 by masks (`((lane & and) | or) ^ xor` with
/// and = `offset[4:0]`, or = `offset[9:5]`, xor = `offset[14:10]`). `lane` is this lane's index
/// in a group of at least 32 lanes. The FFT (`offset >= 0xe000`) and rotate (`>= 0xc000`) modes
/// are not translated.
fn swizzle_lane(offset: u32, lane: &str) -> Option<String> {
    if offset >= 0xc000 {
        return None;
    }
    Some(if offset & 0x8000 != 0 {
        format!(
            "(({lane} & ~3u) | ((0x{:x}u >> (({lane} & 3u) << 1)) & 3u))",
            offset & 0xff
        )
    } else {
        let and_m = offset & 0x1f;
        let or_m = (offset >> 5) & 0x1f;
        let xor_m = (offset >> 10) & 0x1f;
        format!("(({lane} & ~31u) | ((({lane} & {and_m}u) | {or_m}u) ^ {xor_m}u))")
    })
}

/// The quad lane every lane of a 4-lane group reads with quad-mode swizzle `offset`, when all four
/// read the same lane (a broadcast).
fn swizzle_quad_broadcast(offset: u32) -> Option<u32> {
    if offset >= 0xc000 || offset & 0x8000 == 0 {
        return None;
    }
    let k = offset & 3;
    (0..4).all(|i| (offset >> (2 * i)) & 3 == k).then_some(k)
}

/// A compare condition (GFX10 VOPC names) on expressions `a`, `b`.
fn compare(op: &str, a: &str, b: &str, float: bool) -> Option<String> {
    Some(match op {
        "f" => "false".into(),
        "t" | "tru" => "true".into(),
        "lt" => format!("{a} < {b}"),
        "eq" => format!("{a} == {b}"),
        "le" => format!("{a} <= {b}"),
        "gt" => format!("{a} > {b}"),
        "ge" => format!("{a} >= {b}"),
        "ne" => format!("{a} != {b}"),
        "lg" if float => format!("({a} < {b} || {a} > {b})"),
        "o" if float => format!("(!isnan({a}) && !isnan({b}))"),
        "u" if float => format!("(isnan({a}) || isnan({b}))"),
        "nge" if float => format!("!({a} >= {b})"),
        "nlg" if float => format!("!({a} < {b} || {a} > {b})"),
        "ngt" if float => format!("!({a} > {b})"),
        "nle" if float => format!("!({a} <= {b})"),
        "neq" if float => format!("!({a} == {b})"),
        "nlt" if float => format!("!({a} < {b})"),
        _ => return None,
    })
}

fn fill(template: &str, a: &str, b: &str) -> String {
    template.replace("{a}", a).replace("{b}", b)
}

fn fill3(template: &str, a: &str, b: &str, c: &str) -> String {
    template
        .replace("{a}", a)
        .replace("{b}", b)
        .replace("{c}", c)
}

/// `WaveGetLaneIndex()`, one HLSL lane. DPP rows are 16 lanes; this translator's waves are 32
/// lanes, the same model as the execution-mask rules.
const LANE: &str = "WaveGetLaneIndex()";
const DPP16_MARK: u32 = 250;
const DPP8_FI0: u32 = 233;
const DPP8_FI1: u32 = 234;

fn dpp_marker(inst: &Inst) -> u32 {
    inst.words.first().copied().unwrap_or(0) & 0x1ff
}

/// `omod` (×2, ×4, ÷2) then `clamp` (`saturate`), the order the ISA applies them.
fn scale_clamp(expr: &str, omod: u8, clamp: bool) -> String {
    let mut e = expr.to_string();
    match omod {
        1 => e = format!("({e}) * 2.0f"),
        2 => e = format!("({e}) * 4.0f"),
        3 => e = format!("({e}) * 0.5f"),
        _ => {}
    }
    if clamp {
        e = format!("saturate({e})");
    }
    e
}

fn assignment(line: &str) -> Option<(&str, &str)> {
    let t = line.trim().strip_suffix(';')?;
    let (lhs, rhs) = t.split_once(" = ")?;
    Some((lhs, rhs))
}

/// (shift, width) of an SDWA selector. `DWORD` is `None` (the whole register).
fn sdwa_field(sel: u8) -> Option<(u32, u32)> {
    match sel {
        0 => Some((0, 8)),
        1 => Some((8, 8)),
        2 => Some((16, 8)),
        3 => Some((24, 8)),
        4 => Some((0, 16)),
        5 => Some((16, 16)),
        6 => None,
        _ => None,
    }
}

/// Low bits of `expr` after taking the selected byte or word. `sext` sign-extends; otherwise
/// the field is zero-extended. `DWORD` is `expr` unchanged (`sext` has no effect on it).
fn sdwa_extract(expr: &str, sel: u8, sext: bool, inst: &Inst) -> Result<String, Unsupported> {
    if sel == 6 {
        return Ok(expr.to_string());
    }
    let Some((shift, width)) = sdwa_field(sel) else {
        return refuse(format!("unmodeled SDWA selector in '{inst}'"));
    };
    let mask = (1u32 << width) - 1;
    let field = if shift == 0 {
        format!("({expr} & {mask:#x}u)")
    } else {
        format!("(({expr} >> {shift}) & {mask:#x}u)")
    };
    if !sext {
        return Ok(field);
    }
    let up = 32 - width;
    Ok(format!("(uint)(((int)({field} << {up})) >> {up})"))
}

/// Writes the low `width` bits of `result` into the selected slice of `dest`.
///
/// `dst_unused`: 0 pads every other bit with zero, 1 sign-extends upward from the slice and
/// zeros the bits below it, 2 preserves the bits outside the slice.
fn sdwa_store(
    dest: &str,
    result: &str,
    sel: u8,
    unused: u8,
    inst: &Inst,
) -> Result<String, Unsupported> {
    if sel == 6 {
        return Ok(result.to_string());
    }
    let Some((shift, width)) = sdwa_field(sel) else {
        return refuse(format!("unmodeled SDWA selector in '{inst}'"));
    };
    let low = (1u32 << width) - 1;
    let up = 32 - width;
    match unused {
        0 => {
            if shift == 0 {
                Ok(format!("({result} & {low:#x}u)"))
            } else {
                Ok(format!("(({result} & {low:#x}u) << {shift})"))
            }
        }
        1 => {
            let sext = format!("(uint)(((int)(({result} & {low:#x}u) << {up})) >> {up})");
            if shift == 0 {
                Ok(sext)
            } else {
                Ok(format!("({sext} << {shift})"))
            }
        }
        2 => {
            let bits = low << shift;
            let keep = !bits;
            let placed = if shift == 0 {
                format!("({result} & {low:#x}u)")
            } else {
                format!("(({result} & {low:#x}u) << {shift})")
            };
            Ok(format!("(({dest} & {keep:#x}u) | {placed})"))
        }
        _ => refuse(format!("unmodeled SDWA selector in '{inst}'")),
    }
}

enum DppKind {
    Quad(u8),
    RowShl(u8),
    RowShr(u8),
    RowRor(u8),
    RowMirror,
    RowHalfMirror,
    RowShare(u8),
    RowXmask(u8),
}

/// GFX10 `dpp16_ctrl` values for one row of a 32-lane wave. `wave_*` and `row_bcast` are not
/// in that set and stay `None`; `check_extension` refuses those forms. Wave64 lane arithmetic
/// (row-mask rows 2 and 3) is not implemented.
fn dpp16_kind(ctrl: u16) -> Option<DppKind> {
    match ctrl {
        0x000..=0x0ff => Some(DppKind::Quad(ctrl as u8)),
        0x101..=0x10f => Some(DppKind::RowShl((ctrl - 0x100) as u8)),
        0x111..=0x11f => Some(DppKind::RowShr((ctrl - 0x110) as u8)),
        0x121..=0x12f => Some(DppKind::RowRor((ctrl - 0x120) as u8)),
        0x140 => Some(DppKind::RowMirror),
        0x141 => Some(DppKind::RowHalfMirror),
        0x150..=0x15f => Some(DppKind::RowShare((ctrl - 0x150) as u8)),
        0x160..=0x16f => Some(DppKind::RowXmask((ctrl - 0x160) as u8)),
        _ => None,
    }
}

/// Lane index expression, and a condition that is false when a row shift would read outside
/// the lane's row of 16. The index stays inside the wave even when the condition is false, so
/// both sides of a later select are defined.
fn dpp16_index_for(kind: &DppKind, lane: &str) -> (String, Option<String>) {
    match *kind {
        DppKind::Quad(perm) => (
            format!("({lane} & ~3u) + ((0x{perm:x}u >> (({lane} & 3u) << 1)) & 3u)"),
            None,
        ),
        DppKind::RowShl(n) => {
            let in_range = format!("((({lane} & 15u) + {n}u) < 16u)");
            let index = format!("({lane} & ~15u) + (({lane} & 15u) + ({in_range} ? {n}u : 0u))");
            (index, Some(in_range))
        }
        DppKind::RowShr(n) => {
            let in_range = format!("(({lane} & 15u) >= {n}u)");
            let index = format!("({lane} & ~15u) + (({lane} & 15u) - ({in_range} ? {n}u : 0u))");
            (index, Some(in_range))
        }
        DppKind::RowRor(n) => {
            let k = 16 - u32::from(n);
            (format!("({lane} & ~15u) + (({lane} + {k}u) & 15u)"), None)
        }
        DppKind::RowMirror => (format!("{lane} ^ 15u"), None),
        DppKind::RowHalfMirror => (format!("{lane} ^ 7u"), None),
        DppKind::RowShare(n) => (format!("({lane} & ~15u) + {n}u"), None),
        DppKind::RowXmask(n) => (format!("{lane} ^ {n}u"), None),
    }
}

fn dpp16_index(kind: &DppKind) -> (String, Option<String>) {
    dpp16_index_for(kind, LANE)
}

/// Conditions that fail when a DPP source is not a real read: a row shift left its row of 16,
/// or (structured mode, `fi` clear) the source lane is inactive.
fn invalid_source_conds(
    index: &str,
    in_range: Option<&str>,
    structured: bool,
    fi: bool,
) -> Vec<String> {
    let mut conds = Vec::new();
    if let Some(r) = in_range {
        conds.push(r.to_string());
    }
    if structured && !fi {
        conds.push(format!("(WaveReadLaneAt(exec ? 1u : 0u, {index}) != 0u)"));
    }
    conds
}

/// `WaveReadLaneAt` of `reg`. `zero_if_invalid` is DPP16 `bound_ctrl` (set: an invalid lane
/// reads 0) and is always set for DPP8, whose inactive lanes contribute 0. When the bit is
/// clear, the read is returned as-is and `apply_dpp_mask` disables the write, so the
/// destination keeps its old value.
fn dpp_read(
    reg: &str,
    index: &str,
    in_range: Option<&str>,
    structured: bool,
    fi: bool,
    zero_if_invalid: bool,
) -> String {
    let read = format!("WaveReadLaneAt({reg}, {index})");
    if !zero_if_invalid {
        return read;
    }
    let conds = invalid_source_conds(index, in_range, structured, fi);
    if conds.is_empty() {
        return read;
    }
    format!("({} ? {read} : 0u)", conds.join(" && "))
}

pub struct Translator {
    pub stage: Stage,
    lines: Vec<String>,
    sprov: HashMap<u16, Prov>,
    /// (root parameter, table entry) of every constant buffer and texture read.
    pub cbs: BTreeSet<(u32, u32)>,
    pub textures: BTreeSet<(u32, u32)>,
    samplers: BTreeSet<(u32, u32)>,
    /// Bank registers of constant samplers (crate::sampler, #750).
    inline_samplers: BTreeSet<u32>,
    /// Why samples used the fallback sampler `smp0` (`SMP0` layout lines).
    smp0_reasons: BTreeSet<String>,
    /// The image dimension each texture is read with (MIMG `dim`: 1 = 2D, 2 = 3D, 5 = 2D array).
    texture_dims: BTreeMap<(u32, u32), u8>,
    /// (root parameter, MIMG dim) of every texture array read by a computed index.
    pub texture_arrays: BTreeSet<(u32, u8)>,
    /// Root parameters whose tables the shader reads buffers from at computed entries.
    pub buffer_arrays: BTreeSet<u32>,
    pub inputs: Vec<InputElement>,
    pub attrs: BTreeSet<u32>,
    exports: BTreeMap<String, Vec<String>>,
    used_v: BTreeSet<u16>,
    used_s: BTreeSet<u16>,
    written_v: BTreeSet<u16>,
    pub fetch_call: bool,
    pub fetch_attrs: BTreeSet<u16>,
    nexp: usize,
    ntmp: usize,
    tmps: Vec<(usize, usize)>,
    /// Structured mode (compares, masks or branches present): see `run_structured`.
    structured: bool,
    /// Whether the bit-field helpers (`bx_bfe_u`, `bx_bfe_i`) are needed.
    uses_bfe: bool,
    /// SGPRs (first register of a pair) holding a per-lane mask, declared `bool m{n}`.
    masks: BTreeSet<u16>,
    /// Every SGPR that held a mask at some point (each gets a `bool m{n}` declaration).
    mask_decls: BTreeSet<u16>,
    /// Exports assigned inside blocks, declared before the block loop.
    hoisted: Vec<String>,
    uses_class: bool,
    /// Constant values last moved into VGPRs (`v_mov_b32 vN, imm`) in the current block.
    vconst: HashMap<u16, u32>,
    /// The root signature's layout, when the caller gave one.
    root: Option<RootLayout>,
    /// Root CBV, SRV and UAV parameters the shader reads as buffers.
    root_buffers: BTreeSet<usize>,
    /// Constants parameters the shader reads.
    root_constants: BTreeSet<usize>,
    /// The vertex shader indexes a root buffer with v0 as it is on entry: the vertex index.
    reads_vertex_id: bool,
    /// Compute `[numthreads(x, y, z)]`.
    numthreads: [u32; 3],
    /// SGPRs written so far (used to detect reads of entry `SV_GroupID` before overwrite).
    written_s: BTreeSet<u16>,
    /// Which `SV_GroupID` components (`x, y, z`) a compute shader read on entry.
    reads_gid: [bool; 3],
    /// Which `SV_GroupThreadID` components (`x, y, z`) a compute shader read on entry.
    reads_gtid: [bool; 3],
    /// Compute shader needs `SV_GroupIndex` (`bx_gi`).
    uses_gi: bool,
    /// Shader uses `v_cmp_class_f16`.
    uses_class_f16: bool,
    /// Compute shader uses 64-lane wave emulation (`groupshared` scratchpad).
    uses_wave64: bool,
    /// Compute shader uses LDS (`groupshared uint bx_lds[...]`).
    uses_lds: bool,
    /// (root parameter, table entry) of UAV buffers (`RWByteAddressBuffer`) bound via tables.
    pub uav_buffers: BTreeSet<(u32, u32)>,
    /// (root parameter, table entry) of UAV textures (`RWTexture*`) bound via tables.
    pub uav_textures: BTreeSet<(u32, u32)>,
    /// Image dimension of each table UAV texture (MIMG `dim`).
    uav_texture_dims: BTreeMap<(u32, u32), u8>,
    /// (root parameter, table entry) of buffers with runtime format codes (`buffer_load_format_*` /
    /// `buffer_store_format_*`).
    pub typed_buffers: BTreeSet<(u32, u32)>,
    /// Subset of `typed_buffers` read by `buffer_load_format_*`.
    typed_load_buffers: BTreeSet<(u32, u32)>,
    /// Subset of `typed_buffers` written by `buffer_store_format_*`.
    typed_store_buffers: BTreeSet<(u32, u32)>,
    /// The format-code slot of each typed buffer, in slot order: the pipeline's, when its stages
    /// share the codes; otherwise this stage's own `typed_buffers`.
    format_slots: Vec<(u32, u32)>,
    /// Pending uniform prelude for the current compute DPP64 instruction (emitted before the write).
    dpp64_prelude: Vec<String>,
    /// Pending write condition for the current compute DPP64 instruction.
    dpp64_conds: Vec<String>,
    /// Mesh shader: the most vertices and primitives one group outputs (`PSV0`).
    pub(crate) ms_clip_distances: Option<u32>,
    pub(crate) shader_code: crate::shader_code::ShaderCode,
    ms_max_vertices: u32,
    ms_max_primitives: u32,
    /// Mesh shader: reads `s3` (wave index in bits 27:24) or `v5` (group index above bit 7)
    /// as they are on entry.
    reads_entry_s3: bool,
    reads_entry_v5: bool,
    /// Mesh shader: writes `m0` (`bx_m0`), the operand of `s_sendmsg`.
    uses_m0: bool,
    /// Mesh shader: sends the output allocation (`s_sendmsg` GS_ALLOC_REQ).
    sends_alloc: bool,
    /// Whether the byte-permute helper (`bx_perm`) is needed.
    uses_perm: bool,
    /// Directly indexed heap descriptor loads so far: `bx_heap_index<n>` slots.
    heap_loads: usize,
    /// Conditions of the heap reads of the image instruction being translated: each index is
    /// below its heap's count.
    heap_reads: Vec<String>,
}

impl Translator {
    pub fn new(stage: Stage) -> Self {
        Translator {
            stage,
            lines: Vec::new(),
            sprov: HashMap::new(),
            cbs: BTreeSet::new(),
            textures: BTreeSet::new(),
            samplers: BTreeSet::new(),
            inline_samplers: BTreeSet::new(),
            smp0_reasons: BTreeSet::new(),
            texture_dims: BTreeMap::new(),
            texture_arrays: BTreeSet::new(),
            buffer_arrays: BTreeSet::new(),
            inputs: Vec::new(),
            attrs: BTreeSet::new(),
            exports: BTreeMap::new(),
            used_v: BTreeSet::new(),
            used_s: BTreeSet::new(),
            written_v: BTreeSet::new(),
            fetch_call: false,
            fetch_attrs: BTreeSet::new(),
            nexp: 0,
            ntmp: 0,
            tmps: Vec::new(),
            structured: false,
            uses_bfe: false,
            masks: BTreeSet::new(),
            mask_decls: BTreeSet::new(),
            hoisted: Vec::new(),
            uses_class: false,
            vconst: HashMap::new(),
            root: None,
            root_buffers: BTreeSet::new(),
            root_constants: BTreeSet::new(),
            reads_vertex_id: false,
            numthreads: [64, 1, 1],
            written_s: BTreeSet::new(),
            reads_gid: [false; 3],
            reads_gtid: [false; 3],
            uses_gi: false,
            uses_class_f16: false,
            uses_wave64: false,
            uses_lds: false,
            uav_buffers: BTreeSet::new(),
            uav_textures: BTreeSet::new(),
            uav_texture_dims: BTreeMap::new(),
            typed_buffers: BTreeSet::new(),
            typed_load_buffers: BTreeSet::new(),
            typed_store_buffers: BTreeSet::new(),
            format_slots: Vec::new(),
            dpp64_prelude: Vec::new(),
            dpp64_conds: Vec::new(),
            ms_clip_distances: None,
            shader_code: crate::shader_code::ShaderCode::default(),
            ms_max_vertices: 0,
            ms_max_primitives: 0,
            reads_entry_s3: false,
            reads_entry_v5: false,
            uses_m0: false,
            sends_alloc: false,
            uses_perm: false,
            heap_loads: 0,
            heap_reads: Vec::new(),
        }
    }

    /// A compute translator with `[numthreads]` and an optional root signature layout.
    pub fn with_compute(numthreads: [u32; 3], root: Option<RootLayout>) -> Self {
        let mut t = Self::new(Stage::Compute);
        t.numthreads = numthreads;
        t.root = root;
        t
    }

    /// A mesh shader translator: the group's thread count (`[numthreads]` from `PSV0`), the most
    /// vertices and primitives it outputs, and an optional root signature layout.
    ///
    /// Entry registers and outputs (inferred from every mesh shader of the target build's local
    /// corpus, 1,569 of 1,569, all `[numthreads(128, 1, 1)]` with 128 vertices and 128
    /// triangles, and confirmed by probes of the project's own compiled with the console
    /// compiler: docs/research/console-shader-abi.md, "Mesh stage"):
    /// * waves are 64 lanes; bits 27:24 of `s3` are the wave's index in the group, so the thread
    ///   index is `(s3 >> 24 & 15) * 64 + lane`. No other bit of `s3` is read on entry.
    /// * `v5` is read only as `v_readfirstlane_b32` followed by a right shift by 7: the group
    ///   index. It is modelled as `SV_GroupID.x << 7 | thread index`.
    /// * root data starts at `s16`, in root-parameter order without padding (a table pointer
    ///   is read like `s8` of a vertex shader).
    /// * `s_sendmsg 9` (GS_ALLOC_REQ) with `m0 = primitives << 12 | vertices` sets the output
    ///   counts. Thread i exports vertex i (`exp pos0`, `exp paramN`) and primitive i (`exp
    ///   prim`: vertex indices in bits 8:0, 18:10 and 28:20; bit 31 a null primitive).
    pub fn with_mesh(
        numthreads: [u32; 3],
        max_vertices: u32,
        max_primitives: u32,
        root: Option<RootLayout>,
    ) -> Self {
        let mut t = Self::new(Stage::Mesh);
        t.numthreads = numthreads;
        t.ms_max_vertices = max_vertices;
        t.ms_max_primitives = max_primitives;
        t.root = root;
        t
    }

    fn group_threads(&self) -> u32 {
        self.numthreads[0]
            .saturating_mul(self.numthreads[1])
            .saturating_mul(self.numthreads[2])
            .max(1)
    }

    fn first_root_sgpr(&self) -> u16 {
        match self.stage {
            Stage::Compute => 4,
            Stage::Mesh => FIRST_MESH_ROOT_SGPR,
            _ => FIRST_TABLE_SGPR,
        }
    }

    /// Whether the stage runs as 64-lane waves emulated over the group (`bx_gi`): compute and
    /// mesh shaders. Vertex and pixel shaders run one HLSL lane per console lane.
    fn wave64(&self) -> bool {
        matches!(self.stage, Stage::Compute | Stage::Mesh)
    }

    /// Whether structured code runs every wave of the group in lockstep (`bx_group_min`): a
    /// group of more than one wave that uses cross-lane operations or LDS. A mesh shader always
    /// does, because its outputs are written after the whole group has run.
    fn multi_wave(&self) -> bool {
        self.wave64()
            && (self.uses_wave64 || self.uses_lds || self.stage == Stage::Mesh)
            && self.group_threads() > 64
    }

    /// The first SGPR holding `SV_GroupID.x` in a compute shader (`s(4 + root_dwords)`, or `s4`
    /// in the memory-based ABI).
    fn group_id_base(&self) -> Option<u16> {
        if self.stage != Stage::Compute {
            return None;
        }
        match &self.root {
            Some(layout) if layout.memory_based => Some(4),
            Some(layout) => Some(4 + layout.total_dwords() as u16),
            None => None,
        }
    }

    fn wave_any(&mut self, expr: &str) -> String {
        if self.wave64() {
            self.uses_wave64 = true;
            self.uses_gi = true;
            format!("bx_any64({expr}, bx_gi)")
        } else {
            format!("WaveActiveAnyTrue({expr})")
        }
    }

    fn emit(&mut self, s: impl AsRef<str>) {
        self.lines.push(format!("    {}", s.as_ref()));
    }

    /// Low and high dwords of an integer operand, in register order.
    fn pair_words(&mut self, op: &Operand) -> Result<[String; 2], Unsupported> {
        Ok(match *op {
            Operand::Sgpr { n, count: 2 } => [
                self.src(&Operand::Sgpr { n, count: 1 }, false, false)?,
                self.src(&Operand::Sgpr { n: n + 1, count: 1 }, false, false)?,
            ],
            Operand::Vgpr { n, count: 2 } => [
                self.src(&Operand::Vgpr { n, count: 1 }, false, false)?,
                self.src(&Operand::Vgpr { n: n + 1, count: 1 }, false, false)?,
            ],
            Operand::Int(v) => [format!("{}u", v as u32), format!("{}u", (v >> 31) as u32)],
            Operand::Literal(v) => [format!("0x{v:x}u"), "0u".into()],
            _ => return refuse(format!("integer pair operand {op}")),
        })
    }

    /// HLSL uint expression for a 32-bit source operand; `float` wraps it in asfloat.
    fn src(&mut self, op: &Operand, neg: bool, float: bool) -> Result<String, Unsupported> {
        let e = match *op {
            Operand::Sgpr { n, count: 1 } => {
                self.used_s.insert(n);
                if let Some(base) = self.group_id_base()
                    && !self.written_s.contains(&n)
                    && (base..base + 3).contains(&n)
                {
                    self.reads_gid[usize::from(n - base)] = true;
                }
                if self.stage == Stage::Mesh && n == 3 && !self.written_s.contains(&3) {
                    self.reads_entry_s3 = true;
                    self.uses_gi = true;
                }
                format!("s{n}")
            }
            Operand::Vgpr { n, count: 1 } => {
                self.used_v.insert(n);
                if self.fetch_call && n >= 4 && !self.written_v.contains(&n) {
                    self.fetch_attrs.insert((n - 4) / 4);
                }
                // On entry to a vertex shader that fetches its own data, v0 is the vertex index
                // (console-shader-abi.md, probe g0). Only with a root layout: without one such
                // a shader is refused earlier, and the output of the others must not change.
                if n == 0
                    && self.stage == Stage::Vertex
                    && self.root.is_some()
                    && !self.fetch_call
                    && !self.written_v.contains(&0)
                {
                    self.reads_vertex_id = true;
                }
                if self.stage == Stage::Mesh && n == 5 && !self.written_v.contains(&5) {
                    self.reads_entry_v5 = true;
                    self.uses_gi = true;
                }
                if self.stage == Stage::Compute && n < 3 && !self.written_v.contains(&n) {
                    self.reads_gtid[usize::from(n)] = true;
                }
                format!("v{n}")
            }
            Operand::Float(text, _) => format!("asuint({text}f)"),
            Operand::Literal(v) => format!("0x{v:x}u"),
            Operand::Int(v) => format!("{}u", v as u32),
            _ => return refuse(format!("operand {op}")),
        };
        let e = if neg {
            format!("(asuint(-asfloat({e})))")
        } else {
            e
        };
        Ok(if float { format!("asfloat({e})") } else { e })
    }

    /// Source `i` (counting from the instruction's first source) with its input modifiers.
    ///
    /// Order, as the ISA applies them: SDWA byte/word select and sign-extend, or a DPP lane
    /// read of src0; then `abs`; then `neg`. `abs` and `neg` are float modifiers, so they are
    /// refused when this source is consumed as an integer.
    fn source(&mut self, inst: &Inst, i: usize, float: bool) -> Result<String, Unsupported> {
        let at = if matches!(inst.format, Format::Vop3 | Format::Vop3p) {
            inst.first_src + i
        } else if matches!(inst.format, Format::Vopc | Format::Sopc) {
            // Compares: the two sources are the last operands (a vcc destination may be shown).
            (inst.ops.len() + i).saturating_sub(2)
        } else {
            1 + i
        };
        let op = inst
            .ops
            .get(at)
            .ok_or_else(|| Unsupported(format!("missing source in '{inst}'")))?
            .clone();
        let mut e = self.src(&op, false, false)?;
        e = self.extended_source(inst, i, e)?;
        let (abs, neg) = self.input_modifiers(inst, i, float)?;
        if abs {
            // |x| applies before negation (ISA: input modifiers abs, then neg).
            e = format!("(asuint(abs(asfloat({e}))))");
        }
        if neg {
            e = format!("(asuint(-asfloat({e})))");
        }
        Ok(if float { format!("asfloat({e})") } else { e })
    }

    /// `abs` and `neg` for source `i`: VOP3 modifier bits, or the same bits in an SDWA/DPP word.
    fn input_modifiers(
        &self,
        inst: &Inst,
        i: usize,
        float: bool,
    ) -> Result<(bool, bool), Unsupported> {
        let (abs, neg) = if inst.format == Format::Vop3 && i < 3 {
            (inst.mods.abs & (1 << i) != 0, inst.mods.neg & (1 << i) != 0)
        } else if let Some(Extension::Sdwa(w)) = inst.ext {
            let s = Sdwa::parse(w);
            match i {
                0 => (s.src0_abs, s.src0_neg),
                1 => (s.src1_abs, s.src1_neg),
                _ => (false, false),
            }
        } else if let Some(Extension::Dpp(w)) = inst.ext {
            match dpp_marker(inst) {
                DPP8_FI0 | DPP8_FI1 => (false, false),
                _ => {
                    let d = Dpp16::parse(w);
                    match i {
                        0 => (d.src0_abs, d.src0_neg),
                        1 => (d.src1_abs, d.src1_neg),
                        _ => (false, false),
                    }
                }
            }
        } else {
            (false, false)
        };
        if (abs || neg) && !float {
            return refuse(format!("modifier in '{inst}'"));
        }
        Ok((abs, neg))
    }

    /// SDWA sub-dword select on either source, or the DPP permutation of source 0.
    fn extended_source(&mut self, inst: &Inst, i: usize, e: String) -> Result<String, Unsupported> {
        match inst.ext {
            Some(Extension::Sdwa(w)) if i < 2 => {
                let s = Sdwa::parse(w);
                let (sel, sext) = if i == 0 {
                    (s.src0_sel, s.src0_sext)
                } else {
                    (s.src1_sel, s.src1_sext)
                };
                sdwa_extract(&e, sel, sext, inst)
            }
            Some(Extension::Dpp(w)) if i == 0 => self.dpp_source(inst, w, &e),
            _ => Ok(e),
        }
    }

    fn dst(&mut self, op: &Operand) -> Result<String, Unsupported> {
        match *op {
            Operand::Sgpr { n, count: 1 } => {
                self.used_s.insert(n);
                self.written_s.insert(n);
                self.masks.remove(&n); // now holds data, not a mask
                Ok(format!("s{n}"))
            }
            Operand::Vgpr { n, count: 1 } => {
                self.write_v(n);
                Ok(format!("v{n}"))
            }
            _ => refuse(format!("destination {op}")),
        }
    }

    fn write_v(&mut self, n: u16) {
        self.used_v.insert(n);
        self.written_v.insert(n);
        self.vconst.remove(&n);
    }

    /// A translator that knows the pipeline's root signature layout.
    pub fn with_root(stage: Stage, root: RootLayout) -> Self {
        let mut t = Self::new(stage);
        t.root = Some(root);
        t
    }

    /// The root value a provenance stands for: one read from root data in memory, or, in the
    /// register form, user-data register s(first_root + d) as it is on entry.
    fn root_value(&self, p: &Prov) -> Option<u32> {
        let layout = self.root.as_ref()?;
        let base = self.first_root_sgpr();
        match *p {
            Prov::Root(d) => Some(d),
            Prov::Sgpr(r) if !layout.memory_based && r >= base => Some(u32::from(r - base)),
            _ => None,
        }
    }

    fn prov_of(&self, n: u16) -> Prov {
        self.sprov.get(&n).cloned().unwrap_or(Prov::Sgpr(n))
    }

    /// The root CBV, SRV or UAV whose buffer descriptor a shader built in s[n : n+3]: the
    /// parameter, its kind, and the stride the shader put in word 1 (0 when it is not known).
    fn root_buffer(&self, n: u16) -> Option<(usize, RootKind, u32)> {
        let layout = self.root.as_ref()?;
        let d = self.root_value(&self.prov_of(n))?;
        let (param, 0) = layout.locate(d)? else {
            return None;
        };
        let kind = layout.parameters[param].kind;
        if !matches!(kind, RootKind::Cbv | RootKind::Srv | RootKind::Uav) {
            return None;
        }
        let stride = match self.prov_of(n + 1) {
            Prov::RootHigh(p, stride) if p == param => stride,
            _ => 0,
        };
        Some((param, kind, stride))
    }

    /// `s_or_b32 dst, <high half of a root address>, <stride << 16>` and `s_bitset1_b32` on the
    /// high half: word 1 of a root buffer's descriptor. Returns whether `inst` was one.
    fn root_high(&mut self, inst: &Inst) -> Result<bool, Unsupported> {
        let Some(layout) = self.root.clone() else {
            return Ok(false);
        };
        let is_high = |t: &Translator, n: u16| -> Option<(usize, u32)> {
            match t.prov_of(n) {
                Prov::RootHigh(p, stride) => Some((p, stride)),
                other => {
                    let (param, word) = layout.locate(t.root_value(&other)?)?;
                    let buffer = matches!(
                        layout.parameters[param].kind,
                        RootKind::Cbv | RootKind::Srv | RootKind::Uav
                    );
                    (buffer && word == 1).then_some((param, 0))
                }
            }
        };
        let (dst, src, bits) = match (inst.name, inst.ops.as_slice()) {
            (
                "s_or_b32",
                [
                    Operand::Sgpr { n: dst, count: 1 },
                    Operand::Sgpr { n: src, count: 1 },
                    Operand::Literal(v),
                ],
            ) => (*dst, *src, *v),
            ("s_bitset1_b32", [Operand::Sgpr { n: dst, count: 1 }, Operand::Int(bit)])
                if (16..30).contains(bit) =>
            {
                (*dst, *dst, 1u32 << *bit)
            }
            _ => return Ok(false),
        };
        let Some((param, stride)) = is_high(self, src) else {
            return Ok(false);
        };
        // STRIDE is bits 29:16 of word 1; the address's own high bits are below it.
        if bits & 0xc000_ffff != 0 {
            return refuse(format!("'{inst}' on the high half of a root address"));
        }
        self.sprov
            .insert(dst, Prov::RootHigh(param, stride | (bits >> 16)));
        Ok(true)
    }

    /// `s_load_dword*` from the root data in memory (`memory_based`): the destination registers
    /// hold root values off / 4 and up. A constant gets its value; the rest are followed by
    /// provenance. Returns whether `inst` was such a load.
    fn root_data_load(&mut self, inst: &Inst, ndw: u16) -> Result<bool, Unsupported> {
        let Some(layout) = self.root.clone() else {
            return Ok(false);
        };
        let base = inst.ops[1].sgpr().map(|(n, _)| n);
        if !layout.memory_based || base.map(|n| self.prov_of(n)) != Some(Prov::Sgpr(0)) {
            return Ok(false);
        }
        let (d, _) = inst.ops[0]
            .sgpr()
            .ok_or_else(|| Unsupported(format!("destination in '{inst}'")))?;
        let off = match inst.ops[2] {
            Operand::Imm(off) => off as u32,
            Operand::Special("null") => 0,
            _ => return refuse(format!("register offset into root data in '{inst}'")),
        };
        if off % 4 != 0 {
            return refuse(format!("unaligned root data offset in '{inst}'"));
        }
        for i in 0..ndw {
            let value = off / 4 + u32::from(i);
            let reg = d + i;
            if let Some((param, word)) = layout.locate(value) {
                if layout.parameters[param].kind == RootKind::Constants {
                    self.root_constants.insert(param);
                    self.used_s.insert(reg);
                    self.emit(format!("s{reg} = rootc{param}_{word};"));
                }
            } else if self.stage != Stage::Pixel || layout.direct_heap(value).is_none() {
                return refuse(format!(
                    "root value {value}, beyond the root signature, in '{inst}'"
                ));
            }
            self.sprov.insert(reg, Prov::Root(value));
        }
        Ok(true)
    }

    /// A read of `count` dwords from a root buffer at byte expression `at`, as HLSL for word i.
    fn root_buffer_word(&mut self, param: usize, kind: RootKind, at: &str, i: u32) -> String {
        self.root_buffers.insert(param);
        if kind == RootKind::Cbv {
            format!("rootcb{param}_word((({at}) >> 2) + {i}u)")
        } else {
            format!("rootbuf{param}.Load(({at}) + {}u)", 4 * i)
        }
    }

    pub fn run(&mut self, insts: &[Inst]) -> Result<(), Unsupported> {
        if insts.iter().any(|i| needs_structure(i.name)) {
            return self.run_structured(insts);
        }
        for inst in insts {
            self.one(inst)?;
        }
        Ok(())
    }

    /// Structured mode, for shaders with compares, execution masks or branches (#717).
    ///
    /// Each HLSL invocation is one lane, so `exec` (is this lane active), `vcc` and every mask
    /// held in SGPRs become per-lane `bool`s. Vector instructions run under `if (exec)`; compares
    /// write `exec && condition`. The code is split into blocks at branch targets and after
    /// branches, each block numbered by its first word, and run by a dispatch loop:
    /// `while (blk != END) { if (blk == 0u) { ... blk = next; } else if ... }`. Branch
    /// conditions are wave-uniform (scc, or WaveActiveAnyTrue of a mask), so `blk` is too.
    fn run_structured(&mut self, insts: &[Inst]) -> Result<(), Unsupported> {
        self.structured = true;
        let mut starts: BTreeSet<usize> = BTreeSet::from([insts.first().map_or(0, |i| i.at)]);
        for (k, inst) in insts.iter().enumerate() {
            if let Some(target) = branch_target(inst) {
                starts.insert(target);
                if let Some(next) = insts.get(k + 1) {
                    starts.insert(next.at);
                }
            }
        }
        let known: BTreeSet<usize> = insts.iter().map(|i| i.at).collect();
        if let Some(bad) = starts.iter().find(|t| !known.contains(t)) {
            return refuse(format!("branch to word {bad}, which starts no instruction"));
        }
        let body = std::mem::take(&mut self.lines);
        let mut blocks: Vec<(usize, Vec<String>)> = Vec::new();
        let mut open = false;
        // Register provenance is followed in program order. A block that only forward branches
        // reach (the code before it ends in s_branch or s_endpgm) starts with the provenance those
        // branches carried, where they agree, rather than with that of the code before it.
        // A block reached both by falling through and by forward branches keeps only the
        // provenance every path agrees on; a register that differs is Unknown (#750: a sampler
        // word set on one path only must not be taken as a constant). A loop head (a backward
        // branch target) keeps no constant in an SGPR the loop's instructions name, since a later
        // iteration may arrive with another value.
        let mut carried: HashMap<usize, HashMap<u16, Prov>> = HashMap::new();
        let mut loop_regs: HashMap<usize, BTreeSet<u16>> = HashMap::new();
        for back in insts {
            if let Some(head) = branch_target(back).filter(|&t| t <= back.at) {
                let regs = loop_regs.entry(head).or_default();
                for i in insts.iter().filter(|i| i.at >= head && i.at <= back.at) {
                    for op in &i.ops {
                        if let Some((n, count)) = op.sgpr() {
                            regs.extend(n..n + u16::from(count));
                        }
                    }
                }
            }
        }
        for (k, inst) in insts.iter().enumerate() {
            let next = insts.get(k + 1).map(|i| i.at);
            if starts.contains(&inst.at) {
                if let Some(prov) = carried.remove(&inst.at) {
                    if open {
                        let at = |m: &HashMap<u16, Prov>, r: u16| {
                            m.get(&r).cloned().unwrap_or(Prov::Sgpr(r))
                        };
                        let regs: BTreeSet<u16> =
                            self.sprov.keys().chain(prov.keys()).copied().collect();
                        for r in regs {
                            if at(&self.sprov, r) != at(&prov, r) {
                                self.sprov.insert(r, Prov::Unknown);
                            }
                        }
                    } else {
                        self.sprov = prov;
                    }
                }
                if let Some(regs) = loop_regs.get(&inst.at) {
                    for (r, p) in self.sprov.iter_mut() {
                        if regs.contains(r) && matches!(p, Prov::Imm(_)) {
                            *p = Prov::Unknown;
                        }
                    }
                }
                self.vconst.clear();
                if open {
                    self.lines.push(format!("    blk = {}u;", inst.at));
                    let lines = std::mem::take(&mut self.lines);
                    blocks.last_mut().expect("open block").1 = lines;
                }
                blocks.push((inst.at, Vec::new()));
                open = true;
            }
            if !open {
                continue; // unreachable code after an unconditional branch or s_endpgm
            }
            if let Some(t) = branch_target(inst)
                && t > inst.at
            {
                let prov = self.sprov.clone();
                carried
                    .entry(t)
                    .and_modify(|c| c.retain(|r, p| prov.get(r) == Some(p)))
                    .or_insert(prov);
            }
            let next_word = next.map_or_else(|| "0xffffffffu".to_string(), |n| format!("{n}u"));
            match inst.name {
                "s_endpgm" => {
                    self.lines.push("    blk = 0xffffffffu;".into());
                    open = false;
                }
                "s_branch" => {
                    let t = branch_target(inst).expect("branch target");
                    self.lines.push(format!("    blk = {t}u;"));
                    open = false;
                }
                _ if branch_target(inst).is_some() => {
                    let t = branch_target(inst).expect("branch target");
                    let taken = match inst.name {
                        "s_cbranch_scc0" => "!scc".to_string(),
                        "s_cbranch_scc1" => "scc".to_string(),
                        "s_cbranch_vccz" => format!("!{}", self.wave_any("vcc")),
                        "s_cbranch_vccnz" => self.wave_any("vcc"),
                        "s_cbranch_execz" => format!("!{}", self.wave_any("exec")),
                        "s_cbranch_execnz" => self.wave_any("exec"),
                        _ => return refuse(format!("instruction '{inst}'")),
                    };
                    if self.wave64() && taken.contains("bx_any64(") {
                        self.lines.push(format!("    bool bx_br = {taken};"));
                        self.lines
                            .push(format!("    blk = (bx_br) ? {t}u : {next_word};"));
                    } else {
                        self.lines
                            .push(format!("    blk = ({taken}) ? {t}u : {next_word};"));
                    }
                    open = false;
                }
                _ => {
                    let before = self.lines.len();
                    self.one(inst)?;
                    if is_lane_instruction(inst, self.stage) && self.lines.len() > before {
                        let inner: Vec<String> = self.lines.drain(before..).collect();
                        self.predicate(inst, inner);
                    }
                }
            }
            if !open || next.is_none() {
                if open {
                    self.lines.push("    blk = 0xffffffffu;".into());
                    open = false;
                }
                let lines = std::mem::take(&mut self.lines);
                blocks.last_mut().expect("block").1 = lines;
            }
        }
        let mut out = body;
        out.push("    uint blk = 0u;".into());
        out.push(format!("    blk = {}u;", blocks.first().map_or(0, |b| b.0)));
        let multi_wave = self.multi_wave();
        if multi_wave {
            self.uses_gi = true;
            out.push("    uint bx_iter = 0u;".into());
            out.push("    [loop] while (++bx_iter < 65536u) {".into());
            out.push("        uint bx_cur = bx_group_min(blk, bx_gi);".into());
            out.push("        if (bx_cur == 0xffffffffu) { break; }".into());
            out.push("        bool bx_run = (blk == bx_cur);".into());
            out.push("        bool bx_saved_exec = exec;".into());
            out.push("        if (!bx_run) { exec = false; }".into());
            for (k, (id, lines)) in blocks.iter().enumerate() {
                out.push(format!(
                    "        {}if (bx_cur == {id}u) {{",
                    if k == 0 { "" } else { "else " }
                ));
                let mut depth = 0i32;
                for l in lines {
                    let trimmed = l.trim();
                    let has_sync = trimmed.contains("GroupMemoryBarrierWithGroupSync")
                        || trimmed.contains("bx_any64(")
                        || trimmed.contains("bx_ballot64(")
                        || trimmed.contains("bx_readlane64(")
                        || trimmed.contains("bx_readfirstlane64(")
                        || trimmed.contains("bx_w64_data");
                    // A whole statement on one line (balanced braces) runs for the threads at this
                    // block only; group-wide operations are handled below.
                    let whole = !has_sync
                        && !trimmed.starts_with('}')
                        && trimmed.matches('{').count() == trimmed.matches('}').count();
                    if depth == 0 && (trimmed.starts_with("blk = ") || whole) {
                        out.push(format!("            if (bx_run) {{ {trimmed} }}"));
                    } else if depth == 0 && has_sync && trimmed.starts_with("scc = ") {
                        let rhs = trimmed.trim_start_matches("scc = ").trim_end_matches(';');
                        out.push(format!(
                            "            {{ bool bx_sc = {rhs}; if (bx_run) scc = bx_sc; }}"
                        ));
                    } else if depth == 0
                        && has_sync
                        && !trimmed.starts_with('{')
                        && (trimmed.contains(" = bx_readlane64(")
                            || trimmed.contains(" = bx_readfirstlane64("))
                    {
                        let (lhs, rhs) = trimmed.split_once(" = ").expect("assign");
                        let rhs = rhs.trim_end_matches(';');
                        out.push(format!(
                            "            {{ uint bx_rl = {rhs}; if (bx_run) {lhs} = bx_rl; }}"
                        ));
                    } else {
                        out.push(format!("        {l}"));
                    }
                    depth += trimmed.matches('{').count() as i32;
                    depth -= trimmed.matches('}').count() as i32;
                }
                out.push("        }".into());
            }
            out.push("        else { if (bx_run) { blk = 0xffffffffu; } }".into());
            out.push("        if (!bx_run) { exec = bx_saved_exec; }".into());
            out.push("    }".into());
        } else if self.wave64() {
            out.push("    uint bx_iter = 0u;".into());
            out.push("    [loop] while (blk != 0xffffffffu && ++bx_iter < 65536u) {".into());
            for (k, (id, lines)) in blocks.iter().enumerate() {
                out.push(format!(
                    "        {}if (blk == {id}u) {{",
                    if k == 0 { "" } else { "else " }
                ));
                out.extend(lines.iter().map(|l| format!("        {l}")));
                out.push("        }".into());
            }
            out.push("        else { blk = 0xffffffffu; }".into());
            out.push("    }".into());
        } else {
            out.push("    [loop] while (blk != 0xffffffffu) {".into());
            for (k, (id, lines)) in blocks.iter().enumerate() {
                out.push(format!(
                    "        {}if (blk == {id}u) {{",
                    if k == 0 { "" } else { "else " }
                ));
                out.extend(lines.iter().map(|l| format!("        {l}")));
                out.push("        }".into());
            }
            out.push("        else { blk = 0xffffffffu; }".into());
            out.push("    }".into());
        }
        self.lines = out;
        Ok(())
    }

    /// Whether the shader needed structured mode (compares, masks or branches).
    pub fn is_structured(&self) -> bool {
        self.structured
    }

    /// One instruction outside the block structure.
    fn one(&mut self, inst: &Inst) -> Result<(), Unsupported> {
        {
            // In structured mode s_wqm writes a mask that later instructions read.
            let wqm = self.structured && inst.name.starts_with("s_wqm");
            if IGNORED.contains(&inst.name) && !wqm {
                return Ok(());
            }
            self.check_extension(inst)?;
            // VOP3 modifiers. abs and neg act on float sources; omod (x2, x4, /2) and then clamp
            // (saturate to [0, 1]) act on a 32-bit float result. On integer instructions clamp
            // means saturating integer arithmetic and abs has no meaning: those, and op_sel
            // (16-bit halves), are refused.
            let float_op = inst.name.contains("_f32");
            let result_mods = inst.format == Format::Vop3
                && inst.name != "v_cvt_f16_f32_e64"
                && (inst.mods.clamp || inst.mods.omod != 0);
            if inst.format == Format::Vop3 {
                let m = &inst.mods;
                // v_permlane16 / v_permlanex16 use op_sel bits 0..1 for fi and bc.
                let permlane = matches!(inst.name, "v_permlane16_b32" | "v_permlanex16_b32");
                let float_sources = float_op || inst.name == "v_cndmask_b32_e64";
                if (!permlane && m.op_sel != 0)
                    || (permlane && (m.op_sel & !0x3) != 0)
                    || (!float_op && (m.clamp || m.omod != 0))
                    || (!float_sources && m.abs != 0)
                {
                    return refuse(format!("modifier in '{inst}'"));
                }
            }
            self.dpp64_prelude.clear();
            self.dpp64_conds.clear();
            // A scalar memory load overwrites its destination: it holds data, not a mask.
            if inst.format == Format::Smem
                && let Some(Operand::Sgpr { n, count }) = inst.ops.first()
            {
                for r in *n..*n + u16::from(*count) {
                    self.masks.remove(&r);
                }
            }
            let before = self.lines.len();
            self.step(inst).map_err(|e| {
                // Name the instruction a mask operand was refused in.
                if e.0.starts_with("mask operand") && !e.0.contains(" in '") {
                    Unsupported(format!("{} in '{inst}'", e.0))
                } else {
                    e
                }
            })?;
            if result_mods {
                self.apply_result_modifiers(inst, before)?;
            }
            self.apply_extension(inst, before)?;
        }
        Ok(())
    }

    /// Makes a lane instruction's lines act only where `exec` is set. Image instructions run in
    /// whole-quad mode on the GPU (their derivatives use the quad's other lanes), so they are
    /// computed in uniform control flow and only their register writes are selected:
    /// `vN = exec ? <value> : vN;`. Other instructions go under `if (exec) { ... }`.
    fn predicate(&mut self, inst: &Inst, lines: Vec<String>) {
        if inst.format == Format::Mimg
            && !inst.name.starts_with("image_store")
            && !inst.name.starts_with("image_atomic")
        {
            // Each emitted string may hold several lines (`{ float4 r = ...;\n  v4 = ...;\n}`).
            // Register writes become selects; braces and local declarations stay as they are.
            let mut ok = true;
            let selected: Vec<String> = lines
                .iter()
                .map(|text| {
                    text.split('\n')
                        .map(|l| match select_register_write(l) {
                            Some(sel) => sel,
                            None => {
                                let t = l.trim().trim_start_matches("{ ").trim();
                                let local = t.is_empty()
                                    || t == "}"
                                    || (t.starts_with("float4 ") || t.starts_with("uint4 "))
                                        && !t.contains(" v")
                                        && t.matches(" = ").count() == 1
                                    || t.starts_with("float4 r = 0.0f; if (")
                                        && t.contains("bx_heap_count");
                                ok &= local;
                                l.to_string()
                            }
                        })
                        .collect::<Vec<_>>()
                        .join("\n")
                })
                .collect();
            if ok {
                self.lines.extend(selected);
                return;
            }
        }
        self.lines.push("    if (exec) {".into());
        self.lines
            .extend(lines.into_iter().map(|l| format!("    {l}")));
        self.lines.push("    }".into());
    }

    /// A per-lane mask operand: vcc, exec, an SGPR (pair) holding a mask, or a constant.
    fn mask_src(&mut self, op: &Operand) -> Result<String, Unsupported> {
        Ok(match *op {
            Operand::Special("vcc" | "vcc_lo") => "vcc".into(),
            Operand::Special("exec" | "exec_lo") => "exec".into(),
            Operand::Sgpr { n, .. } if self.masks.contains(&n) => format!("m{n}"),
            Operand::Sgpr { n, .. } if self.wave64() && n & 1 == 0 => {
                self.used_s.insert(n);
                self.used_s.insert(n + 1);
                self.uses_gi = true;
                let n1 = n + 1;
                format!(
                    "(((bx_gi & 63u) < 32u ? ((s{n} >> (bx_gi & 31u)) & 1u) : ((s{n1} >> ((bx_gi & 63u) - 32u)) & 1u)) != 0u)"
                )
            }
            Operand::Int(0) => "false".into(),
            Operand::Int(-1) => "true".into(),
            Operand::Int(v) if self.wave64() => {
                self.uses_gi = true;
                let v64 = i64::from(v) as u64;
                let lo = v64 as u32;
                let hi = (v64 >> 32) as u32;
                if hi == 0 {
                    format!("((bx_gi & 63u) < 32u && (((0x{lo:x}u >> (bx_gi & 31u)) & 1u) != 0u))")
                } else {
                    format!(
                        "(((bx_gi & 63u) < 32u ? ((0x{lo:x}u >> (bx_gi & 31u)) & 1u) : ((0x{hi:x}u >> ((bx_gi & 63u) - 32u)) & 1u)) != 0u)"
                    )
                }
            }
            Operand::Literal(v) if self.wave64() => {
                self.uses_gi = true;
                format!("((bx_gi & 63u) < 32u && (((0x{v:x}u >> (bx_gi & 31u)) & 1u) != 0u))")
            }
            _ => return refuse(format!("mask operand {op}")),
        })
    }

    /// A per-lane mask destination, or None for `null`.
    fn mask_dst(&mut self, op: &Operand) -> Result<Option<String>, Unsupported> {
        Ok(match *op {
            Operand::Special("vcc" | "vcc_lo") => Some("vcc".into()),
            Operand::Special("exec" | "exec_lo") => Some("exec".into()),
            Operand::Special("null") => None,
            Operand::Sgpr { n, .. } => {
                self.masks.insert(n);
                self.mask_decls.insert(n);
                self.sprov.insert(n, Prov::Unknown);
                Some(format!("m{n}"))
            }
            _ => return refuse(format!("mask destination {op}")),
        })
    }

    /// Whether `op` is a per-lane mask (so a 32-bit scalar operation on it is a mask operation).
    fn is_mask(&self, op: &Operand) -> bool {
        match *op {
            Operand::Special(s) => matches!(s, "vcc" | "vcc_lo" | "exec" | "exec_lo"),
            Operand::Sgpr { n, .. } => self.masks.contains(&n),
            _ => false,
        }
    }

    /// Compares, selects and scalar mask operations (structured mode). Returns Ok(false) when
    /// `inst` is none of those.
    fn control(&mut self, inst: &Inst) -> Result<bool, Unsupported> {
        let name = inst.name;
        let ops = &inst.ops;
        // v_cmp / v_cmpx: a per-lane condition.
        if let Some(rest) = name
            .strip_prefix("v_cmpx_")
            .or_else(|| name.strip_prefix("v_cmp_"))
        {
            let exec_form = name.starts_with("v_cmpx_");
            let rest = rest.trim_end_matches("_e32").trim_end_matches("_e64");
            let (op, ty) = rest
                .rsplit_once('_')
                .ok_or_else(|| Unsupported(format!("instruction '{inst}'")))?;
            let cond = if op == "class" && ty == "f32" {
                self.uses_class = true;
                let a = self.source(inst, 0, true)?;
                let m = self.source(inst, 1, false)?;
                format!("bx_class({a}, {m})")
            } else if op == "class" && ty == "f16" {
                self.uses_class_f16 = true;
                let a = self.source(inst, 0, false)?;
                let m = self.source(inst, 1, false)?;
                format!("bx_class_f16({a}, {m})")
            } else if matches!(ty, "u64" | "i64") && matches!(op, "eq" | "lg" | "ne") {
                if inst.ext.is_some() || inst.mods.abs != 0 || inst.mods.neg != 0 {
                    return refuse(format!("64-bit compare modifier in '{inst}'"));
                }
                let [alo, ahi] = self.pair_words(&ops[ops.len() - 2])?;
                let [blo, bhi] = self.pair_words(&ops[ops.len() - 1])?;
                if op == "eq" {
                    format!("({alo} == {blo} && {ahi} == {bhi})")
                } else {
                    format!("({alo} != {blo} || {ahi} != {bhi})")
                }
            } else {
                let float = ty == "f32";
                if !matches!(ty, "f32" | "u32" | "i32") {
                    return refuse(format!("instruction '{inst}'"));
                }
                let (a, b) = (self.source(inst, 0, float)?, self.source(inst, 1, float)?);
                let (a, b) = if ty == "i32" {
                    (format!("asint({a})"), format!("asint({b})"))
                } else {
                    (a, b)
                };
                compare(op, &a, &b, float)
                    .ok_or_else(|| Unsupported(format!("instruction '{inst}'")))?
            };
            if exec_form {
                self.emit(format!("exec = exec && ({cond});"));
            } else if let Some(d) = self.mask_dst(&ops[0])? {
                // VOPC writes vcc. An SDWA compare may name another SGPR; the decoder has put
                // that destination in ops[0].
                self.emit(format!("{d} = exec && ({cond});"));
            }
            return Ok(true);
        }
        let (base, _) = base_name(name);
        if matches!(
            base,
            "v_add_co_u32"
                | "v_add_co_ci_u32"
                | "v_sub_co_u32"
                | "v_sub_co_ci_u32"
                | "v_subrev_co_u32"
                | "v_subrev_co_ci_u32"
        ) {
            self.vector_carry(inst, base)?;
            return Ok(true);
        }
        match name {
            "v_cndmask_b32_e32" | "v_cndmask_b32_e64" => {
                let fmod = inst.mods.neg != 0 || inst.mods.abs != 0;
                let a = self.source(inst, 0, fmod)?;
                let b = self.source(inst, 1, fmod)?;
                let m = if inst.format == Format::Vop3 {
                    let op = ops[inst.first_src + 2].clone();
                    self.mask_src(&op)?
                } else {
                    "vcc".into()
                };
                let d = self.dst(&ops[0])?;
                if fmod {
                    self.emit(format!("{d} = asuint({m} ? ({b}) : ({a}));"));
                } else {
                    self.emit(format!("{d} = {m} ? {b} : {a};"));
                }
                Ok(true)
            }
            "s_cselect_b32" if !self.is_mask(&ops[1]) && !self.is_mask(&ops[2]) => {
                let a = self.source(inst, 0, false)?;
                let b = self.source(inst, 1, false)?;
                if let Some((n, _)) = ops[0].sgpr() {
                    self.sprov.insert(n, Prov::Unknown);
                }
                let d = self.dst(&ops[0])?;
                self.emit(format!("{d} = scc ? {a} : {b};"));
                Ok(true)
            }
            "s_cselect_b32" | "s_cselect_b64" => {
                let a = self.mask_src(&ops[1].clone())?;
                let b = self.mask_src(&ops[2].clone())?;
                if let Some(d) = self.mask_dst(&ops[0].clone())? {
                    self.emit(format!("{d} = scc ? {a} : {b};"));
                }
                Ok(true)
            }
            _ if name.starts_with("s_cmpk_") => {
                // SOPK compare: SCC = sN <op> SIMM16, sign-extended for the i32 forms and
                // zero-extended for the u32 ones.
                let rest = &name["s_cmpk_".len()..];
                let (op, ty) = rest
                    .rsplit_once('_')
                    .ok_or_else(|| Unsupported(format!("instruction '{inst}'")))?;
                let Operand::Imm(v) = ops[1] else {
                    return refuse(format!("instruction '{inst}'"));
                };
                let a = self.src(&ops[0], false, false)?;
                let (a, b) = match ty {
                    "i32" => (format!("asint({a})"), format!("{}", v as u16 as i16)),
                    "u32" => (a, format!("{}u", v as u16)),
                    _ => return refuse(format!("instruction '{inst}'")),
                };
                let op = if op == "lg" { "ne" } else { op };
                let cond = compare(op, &a, &b, false)
                    .ok_or_else(|| Unsupported(format!("instruction '{inst}'")))?;
                self.emit(format!("scc = {cond};"));
                Ok(true)
            }
            _ if name.starts_with("s_cmp_") => {
                let rest = &name["s_cmp_".len()..];
                let (op, ty) = rest
                    .rsplit_once('_')
                    .ok_or_else(|| Unsupported(format!("instruction '{inst}'")))?;
                if !matches!(ty, "u32" | "i32") {
                    return refuse(format!("instruction '{inst}'"));
                }
                let (a, b) = (self.source(inst, 0, false)?, self.source(inst, 1, false)?);
                let (a, b) = if ty == "i32" {
                    (format!("asint({a})"), format!("asint({b})"))
                } else {
                    (a, b)
                };
                let op = if op == "lg" { "ne" } else { op };
                let cond = compare(op, &a, &b, false)
                    .ok_or_else(|| Unsupported(format!("instruction '{inst}'")))?;
                self.emit(format!("scc = {cond};"));
                Ok(true)
            }
            _ => self.mask_op(inst),
        }
    }

    /// Add or subtract with a per-lane carry or borrow. Capture all inputs before
    /// writing either destination, since the outgoing mask can alias the incoming one.
    fn vector_carry(&mut self, inst: &Inst, base: &str) -> Result<(), Unsupported> {
        let mut a = self.source(inst, 0, false)?;
        let mut b = self.source(inst, 1, false)?;
        if base.starts_with("v_subrev") {
            std::mem::swap(&mut a, &mut b);
        }
        let carry = if base.contains("_ci_") {
            let src = if inst.format == Format::Vop3 {
                inst.first_src + 2
            } else {
                3
            };
            let op = inst
                .ops
                .get(src)
                .ok_or_else(|| Unsupported(format!("missing carry input in '{inst}'")))?;
            if *op == Operand::Special("null") {
                "false".into()
            } else {
                self.mask_src(op)?
            }
        } else {
            "false".into()
        };
        let d = self.dst(&inst.ops[0])?;
        let mask = self.mask_dst(if inst.format == Format::Vop3 {
            &inst.ops[1]
        } else {
            &Operand::Special("vcc")
        })?;
        let add = base.starts_with("v_add");
        let op = if add { "+" } else { "-" };
        self.emit(format!(
            "{{ uint bx_a = {a}; uint bx_b = {b}; bool bx_ci = {carry}; uint bx_r = bx_a {op} bx_b;"
        ));
        self.emit(format!("if (exec) {d} = bx_r {op} uint(bx_ci);"));
        if let Some(mask) = mask {
            let carry_out = if add {
                "bx_r < bx_a || (bx_ci && bx_r == 0xffffffffu)"
            } else {
                "bx_b > bx_a || (bx_ci && bx_a == bx_b)"
            };
            self.emit(format!("{mask} = exec && ({carry_out});"));
        }
        self.emit("}");
        Ok(())
    }

    /// Scalar operations on per-lane masks: 64-bit forms (wave64), and 32-bit forms whose
    /// operands are masks (wave32). SCC is whether any lane is set.
    fn mask_op(&mut self, inst: &Inst) -> Result<bool, Unsupported> {
        let name = inst.name;
        let ops = inst.ops.clone();
        if name == "s_bfm_b64" {
            let width = self.source(inst, 0, false)?;
            let offset = self.source(inst, 1, false)?;
            let lane = if self.wave64() {
                self.uses_gi = true;
                "(bx_gi & 63u)"
            } else {
                LANE
            };
            if let Some(d) = self.mask_dst(&ops[0])? {
                self.emit(format!(
                    "{d} = (({lane} >= ({offset} & 63u)) && ({lane} < (({offset} & 63u) + ({width} & 63u))));"
                ));
            }
            return Ok(true);
        }
        if name == "s_bitreplicate_b64_b32" {
            let src = self.source(inst, 0, false)?;
            let lane = if self.wave64() {
                self.uses_gi = true;
                "(bx_gi & 63u)"
            } else {
                LANE
            };
            if let Some(d) = self.mask_dst(&ops[0])? {
                self.emit(format!("{d} = ((({src}) >> ({lane} >> 1)) & 1u) != 0u;"));
            }
            return Ok(true);
        }
        const MASK_BASES: &[&str] = &[
            "s_mov",
            "s_not",
            "s_and",
            "s_or",
            "s_xor",
            "s_andn2",
            "s_orn2",
            "s_nand",
            "s_nor",
            "s_xnor",
            "s_wqm",
            "s_and_saveexec",
            "s_or_saveexec",
            "s_andn2_saveexec",
            "s_orn2_saveexec",
            "s_andn2_wrexec",
            "s_and_wrexec",
            "s_or_wrexec",
            "s_xor_wrexec",
        ];
        let base = name.trim_end_matches("_b64").trim_end_matches("_b32");
        // A mask operation has a known base and at least one mask operand (exec, vcc or an SGPR
        // that holds a mask); the same instructions on ordinary data keep their data rules.
        let any_mask = base.ends_with("_saveexec")
            || base.ends_with("_wrexec")
            || ops
                .get(1..)
                .is_some_and(|rest| rest.iter().any(|o| self.is_mask(o)))
            || matches!(
                ops.first(),
                Some(Operand::Special("exec" | "exec_lo" | "vcc" | "vcc_lo"))
            );
        if base == name || !MASK_BASES.contains(&base) || !any_mask {
            return Ok(false);
        }
        let needed = match base {
            "s_mov" | "s_not" | "s_wqm" => 2,
            b if b.ends_with("_saveexec") || b.ends_with("_wrexec") => 2,
            _ => 3,
        };
        if ops.len() < needed {
            return refuse(format!("instruction '{inst}'"));
        }
        if base == "s_wqm" {
            // Whole-quad mode: a lane is set if any lane of its 4-lane quad is.
            if self.stage == Stage::Pixel {
                let m = self.mask_src(&ops[1])?;
                if let Some(d) = self.mask_dst(&ops[0])? {
                    self.emit(format!(
                        "{d} = {m} || QuadReadAcrossX(uint({m})) != 0u || QuadReadAcrossY(uint({m})) != 0u || QuadReadAcrossDiagonal(uint({m})) != 0u;"
                    ));
                    let any = self.wave_any(&d);
                    self.emit(format!("scc = {any};"));
                }
                return Ok(true);
            }
            if self.wave64() {
                let m = self.mask_src(&ops[1])?;
                self.uses_wave64 = true;
                self.uses_gi = true;
                if let Some(d) = self.mask_dst(&ops[0])? {
                    let guard = if self.structured && self.group_threads() > 64 {
                        "if (bx_run) "
                    } else {
                        ""
                    };
                    self.emit(format!(
                        "{{ uint2 bx_qb = bx_ballot64({m}, bx_gi); uint bx_ql = bx_gi & 63u; uint bx_qw = (bx_ql < 32u) ? bx_qb.x : bx_qb.y; {guard}{{ {d} = ((bx_qw >> (bx_ql & 28u)) & 0xfu) != 0u; scc = (bx_qb.x | bx_qb.y) != 0u; }} }}"
                    ));
                }
                return Ok(true);
            }
            return refuse(format!(
                "instruction '{inst}' outside a pixel or compute shader"
            ));
        }
        if let Some(kind) = base.strip_suffix("_wrexec") {
            // RDNA2 ISA: EXEC = op(S0, EXEC); D = EXEC; SCC = (EXEC != 0).
            let src = self.mask_src(&ops[1])?;
            let new_exec = match kind {
                "s_andn2" => format!("{src} && !exec"),
                "s_and" => format!("{src} && exec"),
                "s_or" => format!("{src} || exec"),
                "s_xor" => format!("{src} != exec"),
                _ => return refuse(format!("instruction '{inst}'")),
            };
            let d = self.mask_dst(&ops[0])?;
            let any = self.wave_any("exec");
            self.emit(format!("exec = {new_exec};"));
            if let Some(d) = d {
                self.emit(format!("{d} = exec;"));
            }
            self.emit(format!("scc = {any};"));
            return Ok(true);
        }
        let saveexec = base.strip_suffix("_saveexec");
        if let Some(kind) = saveexec {
            let src = self.mask_src(&ops[1])?;
            let new_exec = match kind {
                "s_and" => format!("exec && {src}"),
                "s_or" => format!("exec || {src}"),
                "s_andn2" => format!("{src} && !exec"),
                "s_orn2" => format!("{src} || !exec"),
                _ => return refuse(format!("instruction '{}'", inst)),
            };
            let d = self.mask_dst(&ops[0])?;
            if matches!(self.stage, Stage::Mesh | Stage::Compute)
                && self.structured
                && self.group_threads() > 64
            {
                // Waves run in lockstep (`multi_wave`): a wave not at this block has exec forced
                // off and must not overwrite its saved mask or SCC. The ballot stays outside the
                // guard so every thread reaches its barriers.
                let any = self.wave_any("bx_ne");
                let save = d.map(|d| format!(" {d} = old_exec;")).unwrap_or_default();
                self.emit(format!(
                    "{{ bool old_exec = exec; bool bx_ne = {new_exec}; bool bx_sc = {any}; if (bx_run) {{ exec = bx_ne;{save} scc = bx_sc; }} }}"
                ));
                return Ok(true);
            }
            let any = self.wave_any("exec");
            self.emit("{ bool old_exec = exec;");
            self.emit(format!("  exec = {new_exec};"));
            if let Some(d) = d {
                self.emit(format!("  {d} = old_exec;"));
            }
            self.emit(format!("  scc = {any}; }}"));
            return Ok(true);
        }
        let expr = match base {
            "s_mov" => self.mask_src(&ops[1])?,
            "s_not" => format!("!{}", self.mask_src(&ops[1])?),
            _ => {
                let a = self.mask_src(&ops[1])?;
                let b = self.mask_src(&ops[2])?;
                match base {
                    "s_and" => format!("{a} && {b}"),
                    "s_or" => format!("{a} || {b}"),
                    "s_xor" => format!("{a} != {b}"),
                    "s_andn2" => format!("{a} && !{b}"),
                    "s_orn2" => format!("{a} || !{b}"),
                    "s_nand" => format!("!({a} && {b})"),
                    "s_nor" => format!("!({a} || {b})"),
                    "s_xnor" => format!("{a} == {b}"),
                    _ => return refuse(format!("instruction '{inst}'")),
                }
            }
        };
        let d = self.mask_dst(&ops[0])?;
        match d {
            Some(d) => {
                self.emit(format!("{d} = {expr};"));
                if base != "s_mov" {
                    let any = self.wave_any(&d);
                    self.emit(format!("scc = {any};"));
                }
            }
            // A null destination still sets SCC (whether any lane of the result is set).
            None if base != "s_mov" => {
                let any = self.wave_any(&expr);
                self.emit(format!("scc = {any};"));
            }
            None => {}
        }
        Ok(true)
    }

    /// Applies a VOP3 instruction's omod and clamp to the one line its rule emitted, which must
    /// have the form `vN = asuint(<float expression>);`.
    fn apply_result_modifiers(&mut self, inst: &Inst, before: usize) -> Result<(), Unsupported> {
        let line = match self.lines.get(before..) {
            Some([line]) => line.clone(),
            _ => return refuse(format!("modifier in '{inst}'")),
        };
        let Some((lhs, rhs)) = line.split_once(" = asuint(") else {
            return refuse(format!("modifier in '{inst}'"));
        };
        let Some(expr) = rhs.strip_suffix(");") else {
            return refuse(format!("modifier in '{inst}'"));
        };
        let e = scale_clamp(expr, inst.mods.omod, inst.mods.clamp);
        self.lines[before] = format!("{lhs} = asuint({e});");
        Ok(())
    }

    /// Refuses an SDWA or DPP form this translator does not model, before any line is emitted.
    fn check_extension(&self, inst: &Inst) -> Result<(), Unsupported> {
        match inst.ext {
            None => Ok(()),
            Some(Extension::Sdwa(w)) => {
                let s = Sdwa::parse(w);
                if s.src0_sel > 6 || s.src1_sel > 6 {
                    return refuse(format!("unmodeled SDWA selector in '{inst}'"));
                }
                if inst.format == Format::Vopc {
                    return Ok(());
                }
                if s.dst_sel > 6 || s.dst_unused > 2 {
                    return refuse(format!("unmodeled SDWA selector in '{inst}'"));
                }
                if !inst.name.contains("_f32") && (s.clamp || s.omod != 0) {
                    return refuse(format!("modifier in '{inst}'"));
                }
                Ok(())
            }
            Some(Extension::Dpp(w)) => {
                if inst.format == Format::Vopc {
                    return refuse(format!("DPP form of '{inst}' is not translated"));
                }
                match dpp_marker(inst) {
                    DPP8_FI0 | DPP8_FI1 => Ok(()),
                    DPP16_MARK => {
                        if dpp16_kind(Dpp16::parse(w).ctrl).is_none() {
                            refuse(format!("unmodeled DPP control in '{inst}'"))
                        } else {
                            Ok(())
                        }
                    }
                    _ => refuse(format!("unmodeled DPP form of '{inst}'")),
                }
            }
        }
    }

    /// SDWA destination merge (and its omod/clamp), or a DPP row/bank mask around the write.
    fn apply_extension(&mut self, inst: &Inst, before: usize) -> Result<(), Unsupported> {
        match inst.ext {
            None => Ok(()),
            Some(Extension::Sdwa(w)) => {
                if inst.format == Format::Vopc {
                    return Ok(());
                }
                self.apply_sdwa(inst, before, Sdwa::parse(w))
            }
            Some(Extension::Dpp(w)) => self.apply_dpp_mask(inst, before, w),
        }
    }

    fn apply_sdwa(&mut self, inst: &Inst, before: usize, s: Sdwa) -> Result<(), Unsupported> {
        if s.dst_sel == 6 && s.omod == 0 && !s.clamp {
            return Ok(());
        }
        let line = match self.lines.get(before..) {
            Some([line]) => line.clone(),
            _ => return refuse(format!("SDWA form of '{inst}' is not translated")),
        };
        let Some((lhs, rhs)) = assignment(&line) else {
            return refuse(format!("SDWA form of '{inst}' is not translated"));
        };
        let (lhs, rhs) = (lhs.to_string(), rhs.to_string());
        let result = if let Some(expr) = rhs
            .strip_prefix("asuint(")
            .and_then(|r| r.strip_suffix(')'))
        {
            format!("asuint({})", scale_clamp(expr, s.omod, s.clamp))
        } else if s.omod != 0 || s.clamp {
            return refuse(format!("modifier in '{inst}'"));
        } else {
            rhs
        };
        let merged = sdwa_store(&lhs, &result, s.dst_sel, s.dst_unused, inst)?;
        self.lines[before] = format!("    {lhs} = {merged};");
        Ok(())
    }

    fn apply_dpp_mask(&mut self, inst: &Inst, before: usize, word: u32) -> Result<(), Unsupported> {
        if self.wave64() {
            let line = match self.lines.get(before..) {
                Some([line]) => line.clone(),
                _ => return refuse(format!("DPP form of '{inst}' is not translated")),
            };
            let Some((lhs, rhs)) = assignment(&line) else {
                return refuse(format!("DPP form of '{inst}' is not translated"));
            };
            let (lhs, rhs) = (lhs.to_string(), rhs.to_string());
            let mut conds = std::mem::take(&mut self.dpp64_conds);
            if self.structured {
                conds.insert(0, "exec".to_string());
            }
            if matches!(dpp_marker(inst), DPP16_MARK) {
                let d = Dpp16::parse(word);
                if d.row_mask != 0xf || d.bank_mask != 0xf {
                    conds.push(format!(
                        "((0x{row:x}u >> ((bx_gi & 63u) >> 4)) & 1u) != 0u",
                        row = d.row_mask
                    ));
                    conds.push(format!(
                        "((0x{bank:x}u >> (((bx_gi & 63u) >> 2) & 3u)) & 1u) != 0u",
                        bank = d.bank_mask
                    ));
                }
            }
            let prelude = std::mem::take(&mut self.dpp64_prelude);
            self.lines.truncate(before);
            self.emit("{");
            for p in prelude {
                self.emit(format!("  {p}"));
            }
            if conds.is_empty() {
                self.emit(format!("  {lhs} = {rhs};"));
            } else {
                self.emit(format!(
                    "  if ({}) {{ {lhs} = {rhs}; }}",
                    conds.join(" && ")
                ));
            }
            self.emit("}");
            return Ok(());
        }
        if !matches!(dpp_marker(inst), DPP16_MARK) {
            return Ok(());
        }
        let d = Dpp16::parse(word);
        // A lane whose row or bank bit is clear keeps its destination. Bank k is four
        // consecutive lanes of the row of 16 (lanes 4k..4k+3). The bank index repeats
        // every row: `(lane >> 2) & 3`.
        let mut parts = Vec::new();
        if d.row_mask != 0xf || d.bank_mask != 0xf {
            parts.push(format!(
                "((0x{row:x}u >> ({LANE} >> 4)) & 1u) != 0u",
                row = d.row_mask
            ));
            parts.push(format!(
                "((0x{bank:x}u >> (({LANE} >> 2) & 3u)) & 1u) != 0u",
                bank = d.bank_mask
            ));
        }
        // `bound_ctrl` clear: an invalid source disables the write (`dst = valid ? op(read) : dst`).
        // The 0 fallback stays in `dpp_read`, and only when the bit is set.
        if !d.bound_zero {
            let kind = dpp16_kind(d.ctrl)
                .ok_or_else(|| Unsupported(format!("unmodeled DPP control in '{inst}'")))?;
            let (index, in_range) = dpp16_index(&kind);
            parts.extend(invalid_source_conds(
                &index,
                in_range.as_deref(),
                self.structured,
                d.fi,
            ));
        }
        if parts.is_empty() {
            return Ok(());
        }
        let line = match self.lines.get(before..) {
            Some([line]) => line.clone(),
            _ => return refuse(format!("DPP form of '{inst}' is not translated")),
        };
        let Some((lhs, rhs)) = assignment(&line) else {
            return refuse(format!("DPP form of '{inst}' is not translated"));
        };
        let cond = format!("({})", parts.join(" && "));
        self.lines[before] = format!("    {lhs} = {cond} ? ({rhs}) : {lhs};");
        Ok(())
    }

    /// DPP read of `reg` (the raw src0 bits) for this instruction.
    fn dpp_source(&mut self, inst: &Inst, word: u32, reg: &str) -> Result<String, Unsupported> {
        if self.wave64() {
            self.uses_wave64 = true;
            self.uses_gi = true;
            let (index, in_range, fi, zero_if_invalid) = match dpp_marker(inst) {
                DPP8_FI0 | DPP8_FI1 => {
                    let d = Dpp8::parse(word, dpp_marker(inst) == DPP8_FI1);
                    let index = format!(
                        "((bx_gi & 63u) & ~7u) + ((0x{sel:x}u >> (((bx_gi & 63u) & 7u) * 3u)) & 7u)",
                        sel = d.sel
                    );
                    (index, None, d.fi, true)
                }
                DPP16_MARK => {
                    let d = Dpp16::parse(word);
                    let kind = dpp16_kind(d.ctrl)
                        .ok_or_else(|| Unsupported(format!("unmodeled DPP control in '{inst}'")))?;
                    let (index, in_range) = dpp16_index_for(&kind, "(bx_gi & 63u)");
                    (index, in_range, d.fi, d.bound_zero)
                }
                _ => return refuse(format!("unmodeled DPP form of '{inst}'")),
            };
            self.dpp64_prelude.push(format!("uint bx_dsl = {index};"));
            self.dpp64_prelude
                .push(format!("uint bx_dv = bx_readlane64({reg}, bx_dsl, bx_gi);"));
            let mut valid = Vec::new();
            if let Some(r) = in_range {
                valid.push(r);
            }
            if self.structured && !fi {
                self.dpp64_prelude
                    .push("uint2 bx_deb = bx_ballot64(exec, bx_gi);".to_string());
                valid.push(
                    "(((bx_dsl < 32u ? (bx_deb.x >> bx_dsl) : (bx_deb.y >> (bx_dsl - 32u))) & 1u) != 0u)"
                        .to_string(),
                );
            }
            if !valid.is_empty() {
                if zero_if_invalid {
                    self.dpp64_prelude
                        .push(format!("if (!({})) {{ bx_dv = 0u; }}", valid.join(" && ")));
                } else {
                    self.dpp64_conds.extend(valid);
                }
            }
            return Ok("bx_dv".to_string());
        }
        match dpp_marker(inst) {
            DPP8_FI0 | DPP8_FI1 => {
                let d = Dpp8::parse(word, dpp_marker(inst) == DPP8_FI1);
                let index = format!(
                    "({LANE} & ~7u) + ((0x{sel:x}u >> (({LANE} & 7u) * 3u)) & 7u)",
                    sel = d.sel
                );
                Ok(dpp_read(reg, &index, None, self.structured, d.fi, true))
            }
            DPP16_MARK => {
                let d = Dpp16::parse(word);
                let kind = dpp16_kind(d.ctrl)
                    .ok_or_else(|| Unsupported(format!("unmodeled DPP control in '{inst}'")))?;
                let (index, in_range) = dpp16_index(&kind);
                Ok(dpp_read(
                    reg,
                    &index,
                    in_range.as_deref(),
                    self.structured,
                    d.fi,
                    d.bound_zero,
                ))
            }
            _ => refuse(format!("unmodeled DPP form of '{inst}'")),
        }
    }

    fn table_of(&self, base: &Operand) -> Result<TableRef, Unsupported> {
        let Some((n, _)) = base.sgpr() else {
            return refuse(format!("descriptor load from {base}"));
        };
        let p = self.sprov.get(&n).cloned().unwrap_or(Prov::Sgpr(n));
        let memory_based = self.root.as_ref().is_some_and(|l| l.memory_based);
        if p == Prov::Sgpr(0) && self.stage == Stage::Vertex && !memory_based {
            return Ok(TableRef::VertexBuffers);
        }
        let first = self.first_root_sgpr();
        if let Some(layout) = &self.root {
            // With a layout, the table is the parameter the pointer's root value belongs to.
            if let Some(d) = self.root_value(&p) {
                return match layout.locate(d) {
                    Some((param, 0)) if layout.parameters[param].kind == RootKind::Table => {
                        Ok(TableRef::Root(param as u32))
                    }
                    Some((param, _)) => refuse(format!(
                        "descriptor load from '{base}': root value {d} belongs to root parameter {param}, which is not a table"
                    )),
                    None => {
                        let heap =
                            if matches!(self.stage, Stage::Pixel | Stage::Compute | Stage::Mesh) {
                                layout.direct_heap(d)
                            } else {
                                None
                            };
                        heap.map(TableRef::Heap).ok_or_else(|| Unsupported(format!(
                            "descriptor load from '{base}': root value {d} is beyond the root signature"
                        )))
                    }
                };
            }
        } else if let Prov::Sgpr(r) = p
            && (first..first + TABLE_COUNT).contains(&r)
        {
            // Without one, every root parameter is taken for a table.
            return Ok(TableRef::Root(u32::from(r - first)));
        }
        refuse(format!("descriptor load from '{base}' (provenance {p:?})"))
    }

    fn smem_load(&mut self, inst: &Inst, ndw: u16) -> Result<(), Unsupported> {
        if self.shader_code.loads.contains(&inst.at) {
            let [lo, hi] = self.pair_words(&inst.ops[1])?;
            let d = self.dst(&inst.ops[0])?;
            if let Some((reg, _)) = inst.ops[0].sgpr() {
                self.sprov.insert(reg, Prov::Unknown);
            }
            let segment = crate::shader_code::CODE_SEGMENT;
            self.emit(format!(
                "{d} = {hi} == {segment}u ? bx_code_word({lo}) : 0u;"
            ));
            return Ok(());
        }
        if self.root_data_load(inst, ndw)? {
            return Ok(());
        }
        if ndw != 4 && ndw != 8 {
            return refuse(format!("'{inst}'"));
        }
        let (d, _) = inst.ops[0]
            .sgpr()
            .ok_or_else(|| Unsupported(format!("destination in '{inst}'")))?;
        let table = match self.table_of(&inst.ops[1]) {
            Ok(t) => t,
            Err(e) => {
                if ndw != 4 {
                    return Err(e);
                }
                for i in 0..ndw {
                    self.sprov.insert(d + i, Prov::Smp(inst.ops[1].to_string()));
                }
                return Ok(());
            }
        };
        if let TableRef::Heap(heap) = table {
            let (base, count) = inst.ops[1].sgpr().expect("descriptor table base");
            let shift = heap.offset_shift();
            if count != 2
                || self.prov_of(base + 1) != Prov::Imm(0)
                || u32::from(ndw) * 4 != 1 << shift
            {
                return refuse(format!("direct heap descriptor load in '{inst}'"));
            }
            let index = match &inst.ops[2] {
                Operand::Imm(off) if (*off as u32) & ((1 << shift) - 1) == 0 => {
                    format!("{}u", (*off as u32) >> shift)
                }
                Operand::Special("null") => "0u".to_string(),
                reg @ Operand::Sgpr { count: 1, .. } => {
                    let reg = self.src(reg, false, false)?;
                    if inst.mods.offset == 0 {
                        format!("{reg} >> {shift}u")
                    } else {
                        format!("({reg} + {}u) >> {shift}u", inst.mods.offset)
                    }
                }
                _ => return refuse(format!("direct heap offset in '{inst}'")),
            };
            // Capture the offset at the descriptor load: the shader may reuse its SGPR
            // before sampling. Declarations are hoisted across structured blocks.
            let slot = self.heap_loads;
            self.heap_loads += 1;
            self.emit(format!("bx_heap_index{slot} = {index};"));
            for i in 0..ndw {
                self.sprov.insert(d + i, Prov::HeapDescriptor(heap, slot));
            }
            return Ok(());
        }
        let off = match inst.ops[2] {
            Operand::Imm(off) => off as u32,
            Operand::Special("null") => 0, // no offset
            // A 4-dword buffer descriptor at a computed entry of a root table (32 bytes each): the
            // entry index is kept in the first destination register. Read as a sampler, it is the
            // fallback sampler, as a descriptor of unknown origin is.
            Operand::Sgpr { n, count: 1 }
                if ndw == 4 && inst.mods.offset % 32 == 0 && matches!(table, TableRef::Root(_)) =>
            {
                let TableRef::Root(k) = table else {
                    unreachable!("matched above")
                };
                self.used_s.insert(n);
                self.used_s.insert(d);
                let at = if inst.mods.offset != 0 {
                    format!("(s{n} + {}u)", inst.mods.offset)
                } else {
                    format!("s{n}")
                };
                self.emit(format!("s{d} = {at} >> 5;"));
                for i in 0..ndw {
                    self.sprov.insert(d + i, Prov::BufferAt(k, d));
                }
                return Ok(());
            }
            // Any other computed 4-dword descriptor is kept as before (unknown origin; an error
            // only if it is later read as a buffer).
            _ if ndw == 4 => {
                for i in 0..ndw {
                    self.sprov.insert(d + i, Prov::Smp(inst.ops[1].to_string()));
                }
                return Ok(());
            }
            // An 8-dword texture descriptor at a computed entry of a root table: the entry index
            // (byte offset / 32) is kept in the first destination register.
            Operand::Sgpr { n, count: 1 } if ndw == 8 => {
                let TableRef::Root(k) = table else {
                    return refuse(format!("register offset in '{inst}'"));
                };
                self.used_s.insert(n);
                self.used_s.insert(d);
                let at = if inst.mods.offset != 0 {
                    format!("(s{n} + {}u)", inst.mods.offset)
                } else {
                    format!("s{n}")
                };
                self.emit(format!("s{d} = {at} >> 5;"));
                for i in 0..ndw {
                    self.sprov.insert(d + i, Prov::TextureAt(k, d));
                }
                return Ok(());
            }
            _ => return refuse(format!("register offset in '{inst}'")),
        };
        let root = match table {
            TableRef::Root(k) => k,
            TableRef::VertexBuffers => 0,
            TableRef::Heap(_) => unreachable!("handled above"),
        };
        let prov = if table == TableRef::VertexBuffers {
            Prov::VertexBuffer(off / 16)
        } else if ndw == 4 {
            Prov::TableDescriptor(root, off)
        } else if ndw == 8 {
            Prov::Texture(root, off / 32)
        } else {
            return refuse(format!("'{inst}'"));
        };
        for i in 0..ndw {
            self.sprov.insert(d + i, prov.clone());
        }
        Ok(())
    }

    fn s_buffer_load(&mut self, inst: &Inst, ndw: u32) -> Result<(), Unsupported> {
        let (d, _) = inst.ops[0]
            .sgpr()
            .ok_or_else(|| Unsupported(format!("destination in '{inst}'")))?;
        let (desc, _) = inst.ops[1]
            .sgpr()
            .ok_or_else(|| Unsupported(format!("descriptor in '{inst}'")))?;
        if let Some((param, kind, _)) = self.root_buffer(desc) {
            // A root CBV, SRV or UAV: the bytes at the offset, whatever the element type.
            let at = match inst.ops[2] {
                Operand::Imm(off) => format!("{}u", off as u32),
                Operand::Special("null") => "0u".to_string(),
                Operand::Sgpr { n, count: 1 } => {
                    self.used_s.insert(n);
                    format!("s{n} + {}u", inst.mods.offset)
                }
                _ => return refuse(format!("register offset in '{inst}'")),
            };
            for i in 0..ndw {
                let reg = d + i as u16;
                let word = self.root_buffer_word(param, kind, &at, i);
                self.sprov.insert(reg, Prov::Unknown);
                self.used_s.insert(reg);
                self.emit(format!("s{reg} = {word};"));
            }
            return Ok(());
        }
        if let Some(&Prov::BufferAt(table, index)) = self.sprov.get(&desc) {
            // A buffer at a computed table entry: dwords of its slot in the buffer array.
            let at = match inst.ops[2] {
                Operand::Imm(off) => format!("{}u", off as u32),
                Operand::Special("null") => "0u".to_string(),
                Operand::Sgpr { n, count: 1 } => {
                    self.used_s.insert(n);
                    format!("(s{n} + {}u)", inst.mods.offset)
                }
                _ => return refuse(format!("register offset in '{inst}'")),
            };
            self.buffer_arrays.insert(table);
            self.used_s.insert(index);
            for i in 0..ndw {
                let reg = d + i as u16;
                self.sprov.insert(reg, Prov::Unknown);
                self.used_s.insert(reg);
                self.emit(format!(
                    "s{reg} = bx_arrw{table}(s{index}, (({at}) & ~3u) + {}u);",
                    4 * i
                ));
            }
            return Ok(());
        }
        let (table, cb) = match self.sprov.get(&desc) {
            Some(Prov::TableDescriptor(t, off)) => (*t, *off / 32),
            p => return refuse(format!("s_buffer_load from {p:?}")),
        };
        self.cbs.insert((table, cb));
        let name = res_suffix(table, cb);
        // The byte offset is an immediate, or a register (an index computed by the shader). The
        // immediate offset of the SMEM encoding is added to the register (decode keeps it in
        // mods.offset).
        let base: Result<u32, String> = match inst.ops[2] {
            Operand::Imm(off) => Ok(off as u32),
            Operand::Special("null") => Ok(0),
            Operand::Sgpr { n, count: 1 } => {
                self.used_s.insert(n);
                Err(if inst.mods.offset != 0 {
                    format!("((s{n} + {}u) >> 2)", inst.mods.offset)
                } else {
                    format!("(s{n} >> 2)")
                })
            }
            _ => return refuse(format!("register offset in '{inst}'")),
        };
        for i in 0..ndw {
            let reg = d + i as u16;
            match &base {
                Ok(off) => {
                    let word = off / 4 + i;
                    self.sprov.insert(reg, Prov::CbWord(table, cb, word));
                    self.emit(format!("s{reg} = cb{name}_word({word});"));
                }
                Err(index) => {
                    self.sprov.insert(reg, Prov::Unknown);
                    self.emit(format!("s{reg} = cb{name}_word({index} + {i}u);"));
                }
            }
            self.used_s.insert(reg);
        }
        Ok(())
    }

    /// Byte address expression for a buffer instruction on a root buffer.
    fn root_buffer_addr(
        &mut self,
        inst: &Inst,
        param: usize,
        stride: u32,
        scalar_expr: Option<&String>,
    ) -> Result<String, Unsupported> {
        let scalar = scalar_expr.map_or_else(String::new, |s| format!(" + {s}"));
        match (inst.mods.idxen, inst.mods.offen, &inst.ops[1]) {
            (true, false, Operand::Vgpr { count: 1, .. }) => {
                if stride == 0 {
                    return refuse(format!(
                        "'{inst}': the stride of root parameter {param}'s buffer is not known"
                    ));
                }
                let idx = self.src(&inst.ops[1].clone(), false, false)?;
                Ok(format!("{idx} * {stride}u{scalar} + {}u", inst.mods.offset))
            }
            (false, true, Operand::Vgpr { count: 1, .. }) => {
                let off = self.src(&inst.ops[1].clone(), false, false)?;
                Ok(format!("{off}{scalar} + {}u", inst.mods.offset))
            }
            (true, true, Operand::Vgpr { n, count: 2 }) => {
                if stride == 0 {
                    return refuse(format!(
                        "'{inst}': the stride of root parameter {param}'s buffer is not known"
                    ));
                }
                let idx = self.src(&Operand::Vgpr { n: *n, count: 1 }, false, false)?;
                let off = self.src(&Operand::Vgpr { n: n + 1, count: 1 }, false, false)?;
                Ok(format!(
                    "{idx} * {stride}u + {off}{scalar} + {}u",
                    inst.mods.offset
                ))
            }
            (false, false, Operand::Off) => Ok(match scalar_expr {
                Some(s) => format!("{s} + {}u", inst.mods.offset),
                None => format!("{}u", inst.mods.offset),
            }),
            _ => refuse(format!("'{inst}'")),
        }
    }

    /// Read a packed MTBUF element from a root buffer. The instruction, rather than the
    /// view, specifies how to unpack the element.
    fn fetch_packed_root(
        &mut self,
        inst: &Inst,
        components: &[&str],
        two_words: bool,
    ) -> Result<(), Unsupported> {
        let (resource, _) = inst.ops[2]
            .sgpr()
            .ok_or_else(|| Unsupported(format!("'{inst}'")))?;
        let Some((param, kind, stride)) = self.root_buffer(resource) else {
            return refuse(format!("'{inst}': packed format requires a root buffer"));
        };
        let (dest, count) = inst.ops[0]
            .vgpr()
            .ok_or_else(|| Unsupported(format!("'{inst}'")))?;
        if usize::from(count) > components.len() {
            return refuse(format!("'{inst}'"));
        }
        let scalar = match inst.ops.get(3) {
            None | Some(Operand::Int(0)) => None,
            Some(op) => Some(self.src(op, false, false)?),
        };
        let address = self.root_buffer_addr(inst, param, stride, scalar.as_ref())?;
        let packed = self.root_buffer_word(param, kind, &address, 0);
        let upper = if two_words && count > 2 {
            format!(
                " uint upper = {};",
                self.root_buffer_word(param, kind, &address, 1)
            )
        } else {
            String::new()
        };
        // Read before writing any result, since the destination can also hold the byte offset.
        let mut assignments = Vec::with_capacity(usize::from(count));
        for (i, component) in (0..count).zip(components) {
            let reg = self.dst(&Operand::Vgpr {
                n: dest + u16::from(i),
                count: 1,
            })?;
            assignments.push(format!("{reg} = {component};"));
        }
        self.emit(format!(
            "{{ uint packed = {packed};{upper} {} }}",
            assignments.join(" ")
        ));
        Ok(())
    }

    fn fetch(&mut self, inst: &Inst, format: &'static str, float: bool) -> Result<(), Unsupported> {
        let rsrc = inst.ops[2].sgpr().map(|(n, _)| n).unwrap_or(u16::MAX);
        let scalar_expr = match inst.ops.get(3) {
            None | Some(Operand::Int(0)) => None,
            Some(op) => Some(self.src(&op.clone(), false, false)?),
        };
        if let Some((param, kind, stride)) = self.root_buffer(rsrc) {
            // A load from a root buffer. `idxen`: element `index` of `stride` bytes; `offen`: a
            // byte offset in a register; `off`: neither (scalar/immediate offset only).
            let at = self.root_buffer_addr(inst, param, stride, scalar_expr.as_ref())?;
            let (d, count) = inst.ops[0]
                .vgpr()
                .ok_or_else(|| Unsupported(format!("'{inst}'")))?;
            let t = self.ntmp;
            for i in 0..u32::from(count) {
                let word = self.root_buffer_word(param, kind, &at, i);
                self.emit(format!("t{t}_{i} = {word};"));
            }
            for i in 0..usize::from(count) {
                let dst = self.dst(&Operand::Vgpr {
                    n: d + i as u16,
                    count: 1,
                })?;
                self.emit(format!("{dst} = t{t}_{i};"));
            }
            self.tmps.push((t, usize::from(count)));
            self.ntmp += 1;
            return Ok(());
        }
        let (d, count) = inst.ops[0]
            .vgpr()
            .ok_or_else(|| Unsupported(format!("'{inst}'")))?;
        let array_read = match self.sprov.get(&rsrc) {
            Some(&Prov::BufferAt(table, index)) => {
                self.used_s.insert(index);
                Some((table, format!("s{index}"), "bx_arrb"))
            }
            Some(&Prov::TableDescriptor(table, offset))
                if inst.name.starts_with("buffer_load_dword")
                    && inst.mods.idxen
                    && inst.mods.offen
                    && offset % 32 == 0 =>
            {
                // The sum depends on the bound view's stride. Use the same array metadata as a
                // computed descriptor, with a fixed entry and a dword-aligned raw read.
                Some((table, format!("{}u", offset / 32), "bx_arrw"))
            }
            _ => None,
        };
        if let Some((table, entry, read)) = array_read {
            let (element, at) = self.array_buffer_addr(inst, table, scalar_expr)?;
            let t = self.ntmp;
            for i in 0..usize::from(count) {
                self.emit(format!(
                    "t{t}_{i} = {read}{table}({entry}, {element} * bx_arrstride{table}({entry}) + {at} + {}u);",
                    4 * i
                ));
            }
            for i in 0..usize::from(count) {
                let dst = self.dst(&Operand::Vgpr {
                    n: d + i as u16,
                    count: 1,
                })?;
                self.emit(format!("{dst} = t{t}_{i};"));
            }
            self.tmps.push((t, usize::from(count)));
            self.ntmp += 1;
            return Ok(());
        }
        if let Some(Prov::TableDescriptor(table, off)) = self.sprov.get(&rsrc).cloned() {
            let cb = off / 32;
            // A load from a buffer bound through a root table: element i is 16 bytes.
            self.cbs.insert((table, cb));
            let cb = res_suffix(table, cb);
            let t = self.ntmp;
            match (inst.mods.idxen, inst.mods.offen, &inst.ops[1]) {
                (true, false, Operand::Vgpr { count: 1, .. })
                    if inst.mods.offset == 0 && scalar_expr.is_none() =>
                {
                    let idx = self.src(&inst.ops[1].clone(), false, false)?;
                    for i in 0..usize::from(count) {
                        self.emit(format!(
                            "t{t}_{i} = cb{cb}[{idx}].{};",
                            ["x", "y", "z", "w"][i]
                        ));
                    }
                }
                (true, false, Operand::Vgpr { count: 1, .. })
                    if inst.mods.offset % 4 == 0 && scalar_expr.is_none() =>
                {
                    // Element `index` (16 bytes each, as above) plus a byte offset: a member
                    // of the element, or an array that begins part-way into the buffer.
                    let idx = self.src(&inst.ops[1].clone(), false, false)?;
                    let first = inst.mods.offset / 4;
                    for i in 0..u32::from(count) {
                        self.emit(format!(
                            "t{t}_{i} = cb{cb}_word(({idx} << 2) + {}u);",
                            first + i
                        ));
                    }
                }
                (false, false, Operand::Off)
                    if inst.mods.offset % 16 == 0 && scalar_expr.is_none() =>
                {
                    let idx = inst.mods.offset / 16;
                    for i in 0..usize::from(count) {
                        self.emit(format!(
                            "t{t}_{i} = cb{cb}[{idx}].{};",
                            ["x", "y", "z", "w"][i]
                        ));
                    }
                }
                (false, false, Operand::Off) | (false, true, Operand::Vgpr { count: 1, .. }) => {
                    let mut terms = Vec::new();
                    if inst.mods.offen {
                        terms.push(self.src(&inst.ops[1].clone(), false, false)?);
                    }
                    if let Some(s) = scalar_expr {
                        terms.push(s);
                    }
                    if inst.mods.offset != 0 || terms.is_empty() {
                        terms.push(format!("{}u", inst.mods.offset));
                    }
                    let byte_off = terms.join(" + ");
                    for i in 0..usize::from(count) {
                        let word = if i == 0 {
                            format!("(({byte_off}) >> 2)")
                        } else {
                            format!("((({byte_off}) >> 2) + {i}u)")
                        };
                        self.emit(format!("t{t}_{i} = cb{cb}_word({word});"));
                    }
                }
                _ => return refuse(format!("'{inst}'")),
            }
            for i in 0..usize::from(count) {
                let dst = self.dst(&Operand::Vgpr {
                    n: d + i as u16,
                    count: 1,
                })?;
                self.emit(format!("{dst} = t{t}_{i};"));
            }
            self.tmps.push((t, usize::from(count)));
            self.ntmp += 1;
            return Ok(());
        }
        if inst.mods.offen || scalar_expr.is_some() {
            return refuse(format!("'{inst}'"));
        }
        let slot = match self.sprov.get(&rsrc) {
            Some(Prov::VertexBuffer(slot)) => *slot,
            p => return refuse(format!("vertex fetch through {p:?}")),
        };
        let semantic = self.inputs.len();
        let components = usize::from(count);
        self.inputs.push(InputElement {
            semantic,
            format,
            slot,
            offset: inst.mods.offset,
            components,
            float,
        });
        for i in 0..components {
            let src = format!("in{semantic}.{}", ["x", "y", "z", "w"][i]);
            let reg = d + i as u16;
            self.emit(format!(
                "v{reg} = {};",
                if float { format!("asuint({src})") } else { src }
            ));
            self.write_v(reg);
        }
        Ok(())
    }

    /// The element index and byte offset (voffset + soffset + imm) of a MUBUF access
    /// through a root parameter's buffer array. Marks the array used.
    fn array_buffer_addr(
        &mut self,
        inst: &Inst,
        table: u32,
        scalar_expr: Option<String>,
    ) -> Result<(String, String), Unsupported> {
        let (element, voffset) = match (inst.mods.idxen, inst.mods.offen, &inst.ops[1]) {
            (true, false, Operand::Vgpr { n, count: 1 }) => (
                self.src(&Operand::Vgpr { n: *n, count: 1 }, false, false)?,
                None,
            ),
            (false, true, Operand::Vgpr { n, count: 1 }) => (
                "0u".to_string(),
                Some(self.src(&Operand::Vgpr { n: *n, count: 1 }, false, false)?),
            ),
            (true, true, Operand::Vgpr { n, count: 2 }) => (
                self.src(&Operand::Vgpr { n: *n, count: 1 }, false, false)?,
                Some(self.src(&Operand::Vgpr { n: n + 1, count: 1 }, false, false)?),
            ),
            (false, false, Operand::Off) => ("0u".to_string(), None),
            _ => return refuse(format!("'{inst}'")),
        };
        let mut terms: Vec<String> = voffset.into_iter().collect();
        terms.extend(scalar_expr);
        terms.push(format!("{}u", inst.mods.offset));
        self.buffer_arrays.insert(table);
        Ok((format!("({element})"), format!("({})", terms.join(" + "))))
    }

    /// `buffer_load_format_*` from a buffer bound through a descriptor table (#822): the bytes are
    /// read as the table entry's constant buffer, as raw loads are, and unpacked by the binding's
    /// format code (see [`FORMAT_KIND_32`] and its neighbours), which also gives the index stride.
    /// Typed loads through a root buffer or a vertex buffer are refused.
    fn typed_load(&mut self, inst: &Inst) -> Result<(), Unsupported> {
        let rsrc = inst.ops[2].sgpr().map(|(n, _)| n).unwrap_or(u16::MAX);
        if let Some(&Prov::BufferAt(table, index)) = self.sprov.get(&rsrc) {
            // A typed buffer at a computed table entry: unpacked by the entry's format code, which
            // the array slice's metadata holds.
            let (d, count) = inst.ops[0]
                .vgpr()
                .ok_or_else(|| Unsupported(format!("'{inst}'")))?;
            let scalar_expr = match inst.ops.get(3) {
                None | Some(Operand::Int(0)) => None,
                Some(op) => Some(self.src(&op.clone(), false, false)?),
            };
            self.used_s.insert(index);
            let (element, at) = self.array_buffer_addr(inst, table, scalar_expr)?;
            let t = self.ntmp;
            let lanes = ["x", "y", "z", "w"];
            let picks: Vec<String> = (0..usize::from(count))
                .map(|i| format!("t{t}_{i} = bx_f.{};", lanes[i]))
                .collect();
            self.emit(format!(
                "{{ uint4 bx_f = bx_arrfmt{table}(s{index}, {element}, {at}); {} }}",
                picks.join(" ")
            ));
            for i in 0..usize::from(count) {
                let dst = self.dst(&Operand::Vgpr {
                    n: d + i as u16,
                    count: 1,
                })?;
                self.emit(format!("{dst} = t{t}_{i};"));
            }
            self.tmps.push((t, usize::from(count)));
            self.ntmp += 1;
            return Ok(());
        }
        let (table, entry) = match self.sprov.get(&rsrc) {
            Some(Prov::TableDescriptor(table, off)) if off % 32 == 0 => (*table, off / 32),
            p => {
                return refuse(format!(
                    "'{inst}': a typed buffer load through {p:?}; only descriptor-table buffers have a format code (#822)"
                ));
            }
        };
        let (d, count) = inst.ops[0]
            .vgpr()
            .ok_or_else(|| Unsupported(format!("'{inst}'")))?;
        if !self.typed_buffers.contains(&(table, entry)) && self.typed_buffers.len() >= FORMAT_SLOTS
        {
            return refuse(format!(
                "'{inst}': more than {FORMAT_SLOTS} typed buffers in one shader"
            ));
        }
        // Address = index * stride + voffset + soffset + offset (MUBUF addressing; the stride
        // comes with the format code).
        let (index, voffset) = match (inst.mods.idxen, inst.mods.offen, &inst.ops[1]) {
            (true, false, Operand::Vgpr { n, count: 1 }) => (
                self.src(&Operand::Vgpr { n: *n, count: 1 }, false, false)?,
                None,
            ),
            (false, true, Operand::Vgpr { n, count: 1 }) => (
                "0u".to_string(),
                Some(self.src(&Operand::Vgpr { n: *n, count: 1 }, false, false)?),
            ),
            (true, true, Operand::Vgpr { n, count: 2 }) => (
                self.src(&Operand::Vgpr { n: *n, count: 1 }, false, false)?,
                Some(self.src(&Operand::Vgpr { n: n + 1, count: 1 }, false, false)?),
            ),
            (false, false, Operand::Off) => ("0u".to_string(), None),
            _ => return refuse(format!("'{inst}'")),
        };
        let mut terms: Vec<String> = voffset.into_iter().collect();
        match inst.ops.get(3) {
            None | Some(Operand::Int(0)) => {}
            Some(op) => terms.push(self.src(&op.clone(), false, false)?),
        }
        terms.push(format!("{}u", inst.mods.offset));
        self.cbs.insert((table, entry));
        self.typed_buffers.insert((table, entry));
        self.typed_load_buffers.insert((table, entry));
        let n = res_suffix(table, entry);
        let t = self.ntmp;
        let lanes = ["x", "y", "z", "w"];
        let picks: Vec<String> = (0..usize::from(count))
            .map(|i| format!("t{t}_{i} = bx_f.{};", lanes[i]))
            .collect();
        self.emit(format!(
            "{{ uint4 bx_f = bx_fmtload{n}({index}, {}); {} }}",
            terms.join(" + "),
            picks.join(" ")
        ));
        for i in 0..usize::from(count) {
            let dst = self.dst(&Operand::Vgpr {
                n: d + i as u16,
                count: 1,
            })?;
            self.emit(format!("{dst} = t{t}_{i};"));
        }
        self.tmps.push((t, usize::from(count)));
        self.ntmp += 1;
        Ok(())
    }

    /// The typed buffers in format-code slot order.
    fn format_slots(&self) -> Vec<(u32, u32)> {
        if self.format_slots.is_empty() {
            self.typed_buffers.iter().copied().collect()
        } else {
            self.format_slots.clone()
        }
    }

    fn sop2(&mut self, inst: &Inst, template: &str) -> Result<(), Unsupported> {
        if matches!(inst.ops[0], Operand::Special(s) if s.starts_with("exec")) {
            return refuse(format!("'{inst}'"));
        }
        let a = self.source(inst, 0, false)?;
        let b = self.source(inst, 1, false)?;
        if let Some((n, _)) = inst.ops[0].sgpr() {
            self.sprov.insert(n, Prov::Unknown);
        }
        // SCC, read by a later s_cbranch_scc/s_cselect (only present in structured mode). It is
        // computed from the sources before the destination, which may be one of them, is written.
        let before = match inst.name {
            _ if !self.structured => None,
            "s_add_u32" => Some(format!("(({a} + {b}) < {a})")), // carry out
            "s_sub_u32" => Some(format!("({b} > {a})")),         // borrow
            "s_add_i32" => Some(format!(
                "(((({a} ^ ({a} + {b})) & ({b} ^ ({a} + {b}))) >> 31) != 0u)"
            )), // signed overflow
            "s_sub_i32" => Some(format!(
                "(((({a} ^ {b}) & ({a} ^ ({a} - {b}))) >> 31) != 0u)"
            )),
            // Minimum and maximum: whether the first source was the one chosen.
            "s_min_u32" => Some(format!("({a} < {b})")),
            "s_max_u32" => Some(format!("({a} > {b})")),
            "s_min_i32" => Some(format!("((int){a} < (int){b})")),
            "s_max_i32" => Some(format!("((int){a} > (int){b})")),
            _ => None,
        };
        if let Some(scc) = before {
            self.emit(format!("scc = {scc};"));
        }
        let d = self.dst(&inst.ops[0])?;
        self.emit(format!("{d} = {};", fill(template, &a, &b)));
        if self.structured
            && matches!(
                inst.name,
                "s_and_b32" | "s_or_b32" | "s_xor_b32" | "s_lshr_b32" | "s_ashr_i32"
            )
        {
            self.emit(format!("scc = {d} != 0u;"));
        }
        Ok(())
    }

    fn step(&mut self, inst: &Inst) -> Result<(), Unsupported> {
        if self.structured && self.control(inst)? {
            return Ok(());
        }
        if self.root_high(inst)? {
            return Ok(());
        }
        let name = inst.name;
        let (base, suffix) = base_name(name);
        let ops = &inst.ops;

        if let Some(&(_, t)) = VOP2_UINT.iter().find(|(n, _)| *n == base) {
            let a = self.source(inst, 0, false)?;
            let b = self.source(inst, 1, false)?;
            let d = self.dst(&ops[0])?;
            self.emit(format!("{d} = {};", fill(t, &a, &b)));
            return Ok(());
        }
        if let Some(&(_, t32, t64)) = VOP2_FLOAT.iter().find(|(n, _, _)| *n == base)
            && !suffix.is_empty()
        {
            let a = self.source(inst, 0, true)?;
            let b = self.source(inst, 1, true)?;
            let d = self.dst(&ops[0])?;
            self.emit(format!(
                "{d} = asuint({});",
                fill(if suffix == "_e64" { t64 } else { t32 }, &a, &b)
            ));
            return Ok(());
        }
        if let Some(&(_, t)) = VOP1_FLOAT.iter().find(|(n, _)| *n == base)
            && !suffix.is_empty()
        {
            let a = self.source(inst, 0, true)?;
            let d = self.dst(&ops[0])?;
            self.emit(format!("{d} = asuint({});", fill(t, &a, "")));
            return Ok(());
        }
        // `s_and_b32 exec_lo, exec_lo, sN`: the 32-lane form of the mask restore below.
        if name == "s_and_b32" && is_exec(&ops[0]) && is_exec(&ops[1]) {
            return Ok(());
        }
        if let Some(&(_, t)) = SOP2_UINT.iter().find(|(n, _)| *n == name) {
            return self.sop2(inst, t);
        }
        if let Some(&(_, t)) = VOP1_FROM_UINT.iter().find(|(n, _)| *n == base)
            && !suffix.is_empty()
        {
            let a = self.source(inst, 0, false)?;
            let d = self.dst(&ops[0])?;
            self.emit(format!("{d} = asuint({});", fill(t, &a, "")));
            return Ok(());
        }
        if let Some(&(_, t)) = VOP1_TO_UINT.iter().find(|(n, _)| *n == base)
            && !suffix.is_empty()
        {
            let a = self.source(inst, 0, true)?;
            let d = self.dst(&ops[0])?;
            self.emit(format!("{d} = {};", fill(t, &a, "")));
            return Ok(());
        }
        if let Some(&(_, t)) = VOP3_UINT3.iter().find(|(n, _)| *n == name) {
            let a = self.source(inst, 0, false)?;
            let b = self.source(inst, 1, false)?;
            let c = self.source(inst, 2, false)?;
            let d = self.dst(&ops[0])?;
            self.emit(format!("{d} = {};", fill3(t, &a, &b, &c)));
            return Ok(());
        }

        match name {
            "s_mov_b32" => {
                // A mesh shader's m0 is the operand of its output allocation message; elsewhere
                // m0 is not modelled. A write to `null` is discarded by the hardware.
                if self.stage == Stage::Mesh && matches!(ops[0], Operand::Special("m0")) {
                    let s = self.source(inst, 0, false)?;
                    self.uses_m0 = true;
                    self.emit(format!("bx_m0 = {s};"));
                    return Ok(());
                }
                if matches!(ops[0], Operand::Special("m0" | "null")) {
                    return Ok(());
                }
                // Saving the 32-lane execution mask before s_wqm_b32 (as s_mov_b64 does for exec).
                if is_exec(&ops[1]) {
                    if let Some((n, _)) = ops[0].sgpr() {
                        self.sprov.insert(n, Prov::Unknown);
                    }
                    return Ok(());
                }
                let r = ops[0]
                    .sgpr()
                    .map(|(n, _)| n)
                    .ok_or_else(|| Unsupported(format!("destination in '{inst}'")))?;
                let p = match ops[1] {
                    Operand::Sgpr { n, .. } => self.sprov.get(&n).cloned().unwrap_or(Prov::Sgpr(n)),
                    Operand::Int(v) => Prov::Imm(v as u32),
                    Operand::Literal(v) => Prov::Imm(v),
                    _ => Prov::Unknown,
                };
                self.sprov.insert(r, p);
                let s = self.source(inst, 0, false)?;
                let d = self.dst(&ops[0])?;
                self.emit(format!("{d} = {s};"));
            }
            "s_swappc_b64" => {
                // The call to the vertex-fetch subroutine: on return, input element k is in
                // v[4+4k : 7+4k]. The host input assembler does the fetch.
                let pair = Operand::Sgpr { n: 4, count: 2 };
                if self.stage != Stage::Vertex
                    || !self.lines.is_empty()
                    || ops[0] != pair
                    || ops[1] != pair
                {
                    return refuse(format!("'{inst}'"));
                }
                self.fetch_call = true;
            }
            "s_getpc_b64" if self.shader_code.relocations.contains(&inst.at) => {
                let (reg, _) = ops[0]
                    .sgpr()
                    .ok_or_else(|| Unsupported(format!("'{inst}'")))?;
                let lo = self.dst(&Operand::Sgpr { n: reg, count: 1 })?;
                let hi = self.dst(&Operand::Sgpr {
                    n: reg + 1,
                    count: 1,
                })?;
                self.sprov.insert(reg, Prov::Unknown);
                self.sprov.insert(reg + 1, Prov::Unknown);
                let pc = (inst.at + inst.words.len()) * 4;
                let segment = crate::shader_code::CODE_SEGMENT;
                self.emit(format!("{lo} = {pc}u; {hi} = {segment}u;"));
            }
            "s_addc_u32" => {
                let a = self.source(inst, 0, false)?;
                let b = self.source(inst, 1, false)?;
                let d = self.dst(&ops[0])?;
                if let Some((n, _)) = ops[0].sgpr() {
                    self.sprov.insert(n, Prov::Unknown);
                }
                self.emit(format!(
                    "{{ uint bx_a = {a}; uint bx_sum = bx_a + {b}; bool bx_ci = scc; {d} = bx_sum + uint(bx_ci); scc = bx_sum < bx_a || (bx_ci && bx_sum == 0xffffffffu); }}"
                ));
            }
            "s_xor_b64" => {
                let [alo, ahi] = self.pair_words(&ops[1])?;
                let [blo, bhi] = self.pair_words(&ops[2])?;
                let (d, _) = ops[0]
                    .sgpr()
                    .ok_or_else(|| Unsupported(format!("'{inst}'")))?;
                let lo = self.dst(&Operand::Sgpr { n: d, count: 1 })?;
                let hi = self.dst(&Operand::Sgpr { n: d + 1, count: 1 })?;
                self.sprov.insert(d, Prov::Unknown);
                self.sprov.insert(d + 1, Prov::Unknown);
                self.emit(format!("{lo} = {alo} ^ {blo};"));
                self.emit(format!("{hi} = {ahi} ^ {bhi};"));
                self.emit(format!("scc = ({lo} | {hi}) != 0u;"));
            }
            "s_mov_b64" => {
                if matches!(ops[0], Operand::Special("exec"))
                    || matches!(ops[1], Operand::Special("exec"))
                {
                    return Ok(());
                }
                let (d, _) = ops[0]
                    .sgpr()
                    .ok_or_else(|| Unsupported(format!("'{inst}'")))?;
                self.masks.remove(&d);
                self.written_s.insert(d);
                self.written_s.insert(d + 1);
                match ops[1] {
                    Operand::Sgpr { n, .. } => {
                        let mut root_addr = false;
                        for i in 0..2 {
                            let p = self
                                .sprov
                                .get(&(n + i))
                                .cloned()
                                .unwrap_or(Prov::Sgpr(n + i));
                            if self.root_value(&p).is_some() {
                                root_addr = true;
                            }
                            self.sprov.insert(d + i, p);
                        }
                        if self.wave64() && !root_addr {
                            for i in 0..2 {
                                self.used_s.insert(d + i);
                                self.used_s.insert(n + i);
                                self.emit(format!("s{} = s{};", d + i, n + i));
                            }
                        }
                    }
                    Operand::Int(v) => {
                        let v = i64::from(v) as u64;
                        let lo = v as u32;
                        let hi = (v >> 32) as u32;
                        self.sprov.insert(d, Prov::Imm(lo));
                        self.sprov.insert(d + 1, Prov::Imm(hi));
                        if self.wave64() {
                            self.used_s.insert(d);
                            self.used_s.insert(d + 1);
                            self.emit(format!("s{d} = {lo}u;"));
                            self.emit(format!("s{} = {hi}u;", d + 1));
                        }
                    }
                    Operand::Literal(v) => {
                        self.sprov.insert(d, Prov::Imm(v));
                        self.sprov.insert(d + 1, Prov::Imm(0));
                        if self.wave64() {
                            self.used_s.insert(d);
                            self.used_s.insert(d + 1);
                            self.emit(format!("s{d} = 0x{v:x}u;"));
                            self.emit(format!("s{} = 0u;", d + 1));
                        }
                    }
                    _ => return refuse(format!("'{inst}'")),
                }
            }
            "s_and_b64" => {
                // `s_and_b64 exec, exec, s[n:n+1]` restores the execution mask saved before
                // s_wqm_b64 (helper-pixel bookkeeping); it has no HLSL counterpart.
                if !matches!(ops[0], Operand::Special("exec"))
                    || !matches!(ops[1], Operand::Special("exec"))
                {
                    return refuse(format!("'{inst}'"));
                }
            }
            "s_movk_i32" => {
                // SIMM16 is sign-extended (the prototype read it unsigned).
                let Operand::Imm(v) = ops[1] else {
                    return refuse(format!("'{inst}'"));
                };
                let v = i32::from(v as u16 as i16) as u32;
                if let Some((n, _)) = ops[0].sgpr() {
                    self.sprov.insert(n, Prov::Imm(v));
                }
                let d = self.dst(&ops[0])?;
                self.emit(format!("{d} = {v}u;"));
            }
            "s_addk_i32" | "s_mulk_i32" => {
                // SIMM16 is sign-extended, and the arithmetic keeps the low dword. Multiply
                // preserves SCC. The signed-overflow SCC of add is not modelled here.
                let Operand::Imm(v) = ops[1] else {
                    return refuse(format!("'{inst}'"));
                };
                let v = i32::from(v as u16 as i16) as u32;
                let a = self.src(&ops[0], false, false)?;
                if let Some((n, _)) = ops[0].sgpr() {
                    self.sprov.insert(n, Prov::Unknown);
                }
                let d = self.dst(&ops[0])?;
                let op = if name == "s_mulk_i32" { "*" } else { "+" };
                self.emit(format!("{d} = {a} {op} {v}u;"));
            }
            "v_cvt_f16_f32_e32" | "v_cvt_f16_f32_e64" => {
                let a = self.source(inst, 0, true)?;
                if inst.mods.omod != 0 || inst.mods.clamp {
                    return refuse(format!("conversion output modifier in '{inst}'"));
                }
                let d = self.dst(&ops[0])?;
                self.emit(format!("{d} = f32tof16({a});"));
            }
            "v_pack_b32_f16" => {
                let a = self.source(inst, 0, false)?;
                let b = self.source(inst, 1, false)?;
                let d = self.dst(&ops[0])?;
                self.emit(format!("{d} = ({a} & 0xffffu) | ({b} << 16);"));
            }
            "v_cvt_f32_f16_e32" | "v_cvt_f32_f16_e64" => {
                // The half is the low 16 bits of the source.
                let a = self.source(inst, 0, false)?;
                let d = self.dst(&ops[0])?;
                self.emit(format!("{d} = asuint(f16tof32({a} & 0xffffu));"));
            }
            "s_lshl_b32" => {
                if let Some((n, _)) = ops[0].sgpr() {
                    self.sprov.insert(n, Prov::Unknown);
                }
                let a = self.source(inst, 0, false)?;
                let b = self.source(inst, 1, false)?;
                let d = self.dst(&ops[0])?;
                self.emit(format!("{d} = {a} << ({b} & 31u);"));
                if self.structured {
                    self.emit(format!("scc = {d} != 0u;"));
                }
            }
            "s_bfe_u32" | "s_bfe_i32" => {
                // Masking the high half of a copied table pointer in place: provenance is unchanged.
                let pointer_mask = name == "s_bfe_u32"
                    && ops[0] == ops[1]
                    && matches!(ops[2], Operand::Literal(0x18_0000))
                    && ops[0].sgpr().is_some_and(|(n, _)| {
                        !matches!(
                            self.sprov.get(&n),
                            None | Some(Prov::Unknown) | Some(Prov::Imm(_))
                        )
                    });
                if !pointer_mask {
                    // D = `width` bits of S0 from bit `offset` (S1[22:16] and S1[4:0]), sign-extended
                    // by s_bfe_i32; SCC = D != 0.
                    let a = self.source(inst, 0, false)?;
                    let b = self.source(inst, 1, false)?;
                    if let Some((n, _)) = ops[0].sgpr() {
                        self.sprov.insert(n, Prov::Unknown);
                    }
                    let d = self.dst(&ops[0])?;
                    if name == "s_bfe_u32" {
                        self.emit(format!("{d} = bx_bfe_u({a}, {b});"));
                    } else {
                        self.emit(format!("{d} = bx_bfe_i({a}, {b});"));
                    }
                    self.uses_bfe = true;
                    if self.structured {
                        self.emit(format!("scc = {d} != 0u;"));
                    }
                }
            }
            "s_ff1_i32_b32" => {
                let a = self.source(inst, 0, false)?;
                if let Some((n, _)) = ops[0].sgpr() {
                    self.sprov.insert(n, Prov::Unknown);
                }
                let d = self.dst(&ops[0])?;
                self.emit(format!("{d} = firstbitlow({a});")); // 0xffffffff when no bit is set
            }
            "v_ffbh_u32_e32" | "v_ffbh_u32_e64" => {
                let a = self.source(inst, 0, false)?;
                let d = self.dst(&ops[0])?;
                // RDNA counts from the MSB and returns -1 for zero. HLSL returns the bit index.
                self.emit(format!(
                    "{d} = ({a} == 0u ? 0xffffffffu : 31u - firstbithigh({a}));"
                ));
            }
            "v_ffbh_i32_e32" | "v_ffbh_i32_e64" => {
                let a = self.source(inst, 0, false)?;
                let d = self.dst(&ops[0])?;
                // RDNA counts from the MSB to the first bit differing from the sign bit; -1 for 0 and -1.
                self.emit(format!(
                    "{{ uint bx_x = {a}; {d} = (bx_x == 0u || bx_x == 0xffffffffu) ? 0xffffffffu : (31u - firstbithigh(asint(bx_x))); }}"
                ));
            }
            "v_ffbl_b32_e32" | "v_ffbl_b32_e64" => {
                let a = self.source(inst, 0, false)?;
                let d = self.dst(&ops[0])?;
                self.emit(format!("{d} = firstbitlow({a});")); // 0xffffffff when no bit is set
            }
            "v_not_b32_e32" | "v_not_b32_e64" => {
                let a = self.source(inst, 0, false)?;
                let d = self.dst(&ops[0])?;
                self.emit(format!("{d} = ~{a};"));
            }
            "v_bfrev_b32_e32" | "v_bfrev_b32_e64" => {
                let a = self.source(inst, 0, false)?;
                let d = self.dst(&ops[0])?;
                self.emit(format!("{d} = reversebits({a});"));
            }
            "s_load_dword" => self.smem_load(inst, 1)?,
            "s_load_dwordx2" => self.smem_load(inst, 2)?,
            "s_load_dwordx4" => self.smem_load(inst, 4)?,
            "s_load_dwordx8" => self.smem_load(inst, 8)?,
            "s_buffer_load_dword" => self.s_buffer_load(inst, 1)?,
            "s_buffer_load_dwordx2" => self.s_buffer_load(inst, 2)?,
            "s_buffer_load_dwordx4" => self.s_buffer_load(inst, 4)?,
            "s_buffer_load_dwordx8" => self.s_buffer_load(inst, 8)?,
            "s_buffer_load_dwordx16" => self.s_buffer_load(inst, 16)?,
            "buffer_load_dword" => self.fetch(inst, "R32_UINT", false)?,
            "buffer_load_dwordx2" => self.fetch(inst, "R32G32_UINT", false)?,
            "buffer_load_dwordx3" => self.fetch(inst, "R32G32B32_UINT", false)?,
            "buffer_load_dwordx4" => self.fetch(inst, "R32G32B32A32_UINT", false)?,
            // Typed loads take their data format from the buffer descriptor, known only at
            // submission: a raw read unpacked by a format code (`typed_load`, #822).
            "buffer_load_format_x"
            | "buffer_load_format_xy"
            | "buffer_load_format_xyz"
            | "buffer_load_format_xyzw" => self.typed_load(inst)?,
            "tbuffer_load_format_x"
            | "tbuffer_load_format_xy"
            | "tbuffer_load_format_xyz"
            | "tbuffer_load_format_xyzw" => {
                let buf = BUF_FORMATS
                    .iter()
                    .find(|(v, _)| *v == u16::from(inst.mods.buf_format))
                    .map(|(_, n)| *n);
                let packed: &[&str] = match buf {
                    Some("BUF_FMT_8_8_8_8_UINT") => &[
                        "packed & 255u",
                        "(packed >> 8u) & 255u",
                        "(packed >> 16u) & 255u",
                        "packed >> 24u",
                    ],
                    Some("BUF_FMT_16_16_16_16_UINT") => &[
                        "packed & 65535u",
                        "packed >> 16u",
                        "upper & 65535u",
                        "upper >> 16u",
                    ],
                    // RDNA names the packed widths from most to least significant. X is
                    // bits 9:0 of 2_10_10_10, and W is bits 31:30.
                    Some("BUF_FMT_2_10_10_10_UNORM") => &[
                        "asuint(float(packed & 1023u) / 1023.0f)",
                        "asuint(float((packed >> 10u) & 1023u) / 1023.0f)",
                        "asuint(float((packed >> 20u) & 1023u) / 1023.0f)",
                        "asuint(float(packed >> 30u) / 3.0f)",
                    ],
                    // Sign-extend each half and clamp -32768 to -1.
                    Some("BUF_FMT_16_16_SNORM") => &[
                        "asuint(max(-1.0f, float(asint(packed << 16u) >> 16) / 32767.0f))",
                        "asuint(max(-1.0f, float(asint(packed) >> 16) / 32767.0f))",
                        "0u",
                        "0u",
                    ],
                    _ => &[],
                };
                if !packed.is_empty() {
                    return self.fetch_packed_root(
                        inst,
                        packed,
                        buf == Some("BUF_FMT_16_16_16_16_UINT"),
                    );
                }
                let Some(&(_, format, _, float)) =
                    TBUF_FORMATS.iter().find(|(b, ..)| Some(*b) == buf)
                else {
                    return refuse(format!("'{inst}'"));
                };
                self.fetch(inst, format, float)?;
            }
            "v_fmac_f32_e32" | "v_fmac_f32_e64" => {
                let d = self.dst(&ops[0])?;
                let a = self.source(inst, 0, true)?;
                let b = self.source(inst, 1, true)?;
                self.emit(format!("{d} = asuint(mad({a}, {b}, asfloat({d})));"));
            }
            "v_perm_b32" => {
                let a = self.source(inst, 0, false)?;
                let b = self.source(inst, 1, false)?;
                let c = self.source(inst, 2, false)?;
                let d = self.dst(&ops[0])?;
                self.uses_perm = true;
                self.emit(format!("{d} = bx_perm({a}, {b}, {c});"));
            }
            "s_bitset1_b32" => {
                // Data form (a root address's high half is handled by root_high): D[S0[4:0]] = 1.
                let a = self.source(inst, 0, false)?;
                if let Some((n, _)) = ops[0].sgpr() {
                    self.sprov.insert(n, Prov::Unknown);
                }
                let d = self.dst(&ops[0])?;
                self.emit(format!("{d} = {d} | (1u << ({a} & 31u));"));
            }
            "s_not_b32" => {
                // Data form (the mask form is handled by mask_op): D = ~S0, SCC = D != 0.
                if let Some((n, _)) = ops[0].sgpr() {
                    self.sprov.insert(n, Prov::Unknown);
                }
                let a = self.source(inst, 0, false)?;
                let d = self.dst(&ops[0])?;
                self.emit(format!("{d} = ~{a};"));
                if self.structured {
                    self.emit(format!("scc = {d} != 0u;"));
                }
            }
            "s_brev_b32" => {
                // A constant source stays a known constant (sampler words built inline, #750).
                let folded = self.const_operand(&ops[1]).map(u32::reverse_bits);
                if let Some((n, _)) = ops[0].sgpr() {
                    self.sprov
                        .insert(n, folded.map_or(Prov::Unknown, Prov::Imm));
                }
                let a = self.source(inst, 0, false)?;
                let d = self.dst(&ops[0])?;
                self.emit(format!("{d} = reversebits({a});"));
            }
            "s_setreg_imm32_b32" => {} // mode register (rounding, denormals): the host defaults are used
            "v_cvt_i32_f32_e32" => {
                let a = self.source(inst, 0, true)?;
                let d = self.dst(&ops[0])?;
                self.emit(format!("{d} = (uint)(int){a};"));
            }
            "v_med3_f32" => {
                let a = self.source(inst, 0, true)?;
                let b = self.source(inst, 1, true)?;
                let c = self.source(inst, 2, true)?;
                let d = self.dst(&ops[0])?;
                self.emit(format!(
                    "{d} = asuint(max(min({a}, {b}), min(max({a}, {b}), {c})));"
                ));
            }
            "v_mul_legacy_f32_e32" | "v_mul_legacy_f32_e64" => {
                let a = self.source(inst, 0, true)?;
                let b = self.source(inst, 1, true)?;
                let d = self.dst(&ops[0])?;
                self.emit(format!(
                    "{d} = asuint(({a} == 0.0f || {b} == 0.0f) ? 0.0f : {a} * {b});"
                ));
            }
            "v_cvt_pkrtz_f16_f32_e32" | "v_cvt_pkrtz_f16_f32_e64" => {
                let a = self.source(inst, 0, true)?;
                let b = self.source(inst, 1, true)?;
                let d = self.dst(&ops[0])?;
                self.emit(format!("{d} = f32tof16({a}) | (f32tof16({b}) << 16);"));
            }
            "v_interp_mov_f32_e32" | "v_interp_p2_f32_e32" => {
                let Operand::Attr { n, chan } = ops[2] else {
                    return refuse(format!("'{inst}'"));
                };
                self.attrs.insert(u32::from(n));
                let d = self.dst(&ops[0])?;
                self.emit(format!(
                    "{d} = asuint(attr{n}.{});",
                    ["x", "y", "z", "w"][usize::from(chan)]
                ));
            }
            "v_interp_p1_f32_e32" | "v_interp_p1ll_f16" | "v_interp_p1lv_f16" => {}
            // 16-bit interpolation: whether the result replaces the whole register or one half,
            // and how packed 16-bit attributes are laid out, have no source here yet.
            "v_interp_p2_f16" => {
                return refuse(format!(
                    "'{inst}': 16-bit interpolation is not translated yet"
                ));
            }
            // The value of the first active lane, as a scalar.
            "v_readfirstlane_b32" => {
                let a = self.source(inst, 0, false)?;
                if let Some((n, _)) = ops[0].sgpr() {
                    self.sprov.insert(n, Prov::Unknown);
                }
                let d = self.dst(&ops[0])?;
                if self.wave64() {
                    self.uses_wave64 = true;
                    self.uses_gi = true;
                    if self.structured {
                        self.emit(format!("{d} = bx_readfirstlane64({a}, exec, bx_gi);"));
                    } else {
                        self.emit(format!("{d} = bx_readlane64({a}, 0u, bx_gi);"));
                    }
                } else {
                    self.emit(format!("{d} = WaveReadLaneFirst({a});"));
                }
            }
            "v_readlane_b32" => {
                let a = self.source(inst, 0, false)?;
                let lane = self.source(inst, 1, false)?;
                if let Some((n, _)) = ops[0].sgpr() {
                    self.sprov.insert(n, Prov::Unknown);
                }
                let d = self.dst(&ops[0])?;
                if self.wave64() {
                    self.uses_wave64 = true;
                    self.uses_gi = true;
                    self.emit(format!("{d} = bx_readlane64({a}, {lane}, bx_gi);"));
                } else {
                    self.emit(format!("{d} = WaveReadLaneAt({a}, ({lane}) & 31u);"));
                }
            }
            "v_writelane_b32" => {
                if !self.wave64() {
                    return refuse(format!("instruction '{inst}'"));
                }
                let value = self.source(inst, 0, false)?;
                let lane = self.source(inst, 1, false)?;
                let dest = self.dst(&ops[0])?;
                self.uses_wave64 = true;
                self.uses_gi = true;
                // Unlike ordinary vector instructions, a write targets the selected lane even
                // when its EXEC bit is clear (RDNA 2 ISA, VOP3 opcode 865).
                self.emit(format!(
                    "if ((bx_gi & 63u) == ({lane} & 63u)) {{ {dest} = {value}; }}"
                ));
            }
            "v_permlane16_b32" | "v_permlanex16_b32" => {
                self.permlane16(inst, name == "v_permlanex16_b32")?;
            }
            "v_mbcnt_lo_u32_b32" => {
                let a = self.source(inst, 0, false)?;
                let b = self.source(inst, 1, false)?;
                let d = self.dst(&ops[0])?;
                let lane = if self.wave64() {
                    self.uses_gi = true;
                    "(bx_gi & 63u)"
                } else {
                    LANE
                };
                self.emit(format!(
                    "{d} = ({b} + countbits({a} & (({lane} < 32u) ? ((1u << ({lane} & 31u)) - 1u) : 0xffffffffu)));"
                ));
            }
            "v_mbcnt_hi_u32_b32" => {
                let a = self.source(inst, 0, false)?;
                let b = self.source(inst, 1, false)?;
                let d = self.dst(&ops[0])?;
                let lane = if self.wave64() {
                    self.uses_gi = true;
                    "(bx_gi & 63u)"
                } else {
                    LANE
                };
                self.emit(format!(
                    "{d} = ({b} + countbits({a} & (({lane} >= 32u) ? ((1u << (({lane} - 32u) & 31u)) - 1u) : 0u)));"
                ));
            }
            "v_lshrrev_b64" | "v_lshlrev_b64" | "v_ashrrev_i64" => {
                self.v_shift64(inst)?;
            }
            "s_sendmsg" => {
                // GS_ALLOC_REQ (message 9): the group's vertex and primitive counts, from m0.
                // Every other message, and this one outside a mesh shader, is refused.
                if self.stage != Stage::Mesh || ops.first() != Some(&Operand::Int(9)) {
                    return refuse(format!("instruction '{inst}'"));
                }
                if !self.uses_m0 {
                    return refuse(format!("'{inst}' before any write to m0"));
                }
                self.sends_alloc = true;
                self.emit("bx_ms_alloc = bx_m0;");
            }
            "s_barrier" => {
                if !self.wave64() {
                    return refuse(format!("instruction '{inst}'"));
                }
                self.emit("GroupMemoryBarrierWithGroupSync();");
            }
            "s_flbit_i32_b64" => {
                self.s_bit_mask_scalar(inst, "flbit64")?;
            }
            "s_flbit_i32_b32" => {
                let a = self.source(inst, 0, false)?;
                if let Some((n, _)) = ops[0].sgpr() {
                    self.sprov.insert(n, Prov::Unknown);
                }
                let d = self.dst(&ops[0])?;
                self.emit(format!(
                    "{d} = ({a} != 0u) ? (31u - firstbithigh({a})) : 0xffffffffu;"
                ));
            }
            "s_ff1_i32_b64" => {
                self.s_bit_mask_scalar(inst, "ff1_64")?;
            }
            "s_bcnt1_i32_b64" => {
                self.s_bit_mask_scalar(inst, "bcnt1_64")?;
            }
            "s_bcnt1_i32_b32" => {
                self.s_bcnt1_32(inst)?;
            }
            "buffer_store_dword" => self.buffer_store(inst, 1)?,
            "buffer_store_dwordx2" => self.buffer_store(inst, 2)?,
            "buffer_store_dwordx3" => self.buffer_store(inst, 3)?,
            "buffer_store_dwordx4" => self.buffer_store(inst, 4)?,
            "buffer_store_format_x" => self.typed_store(inst, 1)?,
            "buffer_store_format_xy" => self.typed_store(inst, 2)?,
            "buffer_store_format_xyz" => self.typed_store(inst, 3)?,
            "buffer_store_format_xyzw" => self.typed_store(inst, 4)?,
            _ if name.starts_with("buffer_atomic_") => self.buffer_atomic(inst)?,
            "global_load_dword" => self.global_mem(inst, 1, false)?,
            "global_load_dwordx2" => self.global_mem(inst, 2, false)?,
            "global_load_dwordx3" => self.global_mem(inst, 3, false)?,
            "global_load_dwordx4" => self.global_mem(inst, 4, false)?,
            "global_store_dword" => self.global_mem(inst, 1, true)?,
            "global_store_dwordx2" => self.global_mem(inst, 2, true)?,
            "global_store_dwordx3" => self.global_mem(inst, 3, true)?,
            "global_store_dwordx4" => self.global_mem(inst, 4, true)?,
            "ds_swizzle_b32" => self.ds_swizzle(inst)?,
            _ if inst.format == Format::Ds => self.ds_op(inst)?,
            // Multiply-add. v_mac/v_mad (GFX10.1 forms the console compiler still emits) are
            // unfused and v_fma* fused; HLSL `mad` lets the compiler choose, as for v_fma_f32.
            "v_mac_f32_e32" | "v_mac_f32_e64" => {
                let d = self.dst(&ops[0])?;
                let a = self.source(inst, 0, true)?;
                let b = self.source(inst, 1, true)?;
                self.emit(format!("{d} = asuint(mad({a}, {b}, asfloat({d})));"));
            }
            // D = S0 * S1 + K (madak/fmaak) and D = S0 * K + S1 (madmk/fmamk): the operands are
            // already in that order (the literal K printed where it is used).
            "v_mad_f32" | "v_madak_f32" | "v_madmk_f32" | "v_fmaak_f32" | "v_fmamk_f32" => {
                let d = self.dst(&ops[0])?;
                let a = self.source(inst, 0, true)?;
                let b = self.source(inst, 1, true)?;
                let c = self.source(inst, 2, true)?;
                self.emit(format!("{d} = asuint(mad({a}, {b}, {c}));"));
            }
            "v_fma_f32" => {
                let d = self.dst(&ops[0])?;
                let a = self.source(inst, 0, true)?;
                let b = self.source(inst, 1, true)?;
                let c = self.source(inst, 2, true)?;
                self.emit(format!("{d} = asuint(mad({a}, {b}, {c}));"));
            }
            "v_fma_legacy_f32" => {
                let d = self.dst(&ops[0])?;
                let a = self.source(inst, 0, true)?;
                let b = self.source(inst, 1, true)?;
                let c = self.source(inst, 2, true)?;
                self.emit(format!(
                    "{d} = asuint((({a}) == 0.0f || ({b}) == 0.0f) ? ({c}) : mad({a}, {b}, {c}));"
                ));
            }
            "v_max3_f32" => {
                let d = self.dst(&ops[0])?;
                let a = self.source(inst, 0, true)?;
                let b = self.source(inst, 1, true)?;
                let c = self.source(inst, 2, true)?;
                self.emit(format!("{d} = asuint(max(max({a}, {b}), {c}));"));
            }
            "v_min3_f32" => {
                let d = self.dst(&ops[0])?;
                let a = self.source(inst, 0, true)?;
                let b = self.source(inst, 1, true)?;
                let c = self.source(inst, 2, true)?;
                self.emit(format!("{d} = asuint(min(min({a}, {b}), {c}));"));
            }
            "v_mov_b32_e32" | "v_mov_b32_e64" => {
                let d = self.dst(&ops[0])?;
                let a = self.source(inst, 0, false)?;
                self.emit(format!("{d} = {a};"));
                // A sub-dword or cross-lane move is not the constant the next offset check wants.
                if inst.ext.is_some() {
                    return Ok(());
                }
                if let Operand::Vgpr { n, count: 1 } = ops[0] {
                    match ops[1] {
                        Operand::Int(v) => {
                            self.vconst.insert(n, v as u32);
                        }
                        Operand::Imm(v) => {
                            self.vconst.insert(n, v as u32);
                        }
                        Operand::Literal(v) => {
                            self.vconst.insert(n, v);
                        }
                        _ => {}
                    }
                }
            }
            "v_add_nc_u32_e32" | "v_add_nc_u32_e64" => {
                // Without a root layout, a VS is taken to use a plain add only to adjust the
                // vertex index, which the input assembler does (the prototype's rule). A shader
                // translated with a layout may compute buffer offsets with it. An SDWA or DPP
                // add is a real operation either way.
                if name == "v_add_nc_u32_e32"
                    && self.stage == Stage::Vertex
                    && self.root.is_none()
                    && inst.ext.is_none()
                {
                    return Ok(());
                }
                let d = self.dst(&ops[0])?;
                let a = self.source(inst, 0, false)?;
                let b = self.source(inst, 1, false)?;
                self.emit(format!("{d} = {a} + {b};"));
            }
            "v_fma_mix_f32" => self.fma_mix(inst, None)?,
            "v_fma_mixlo_f16" | "v_fma_mixhi_f16" => {
                self.fma_mix(inst, Some(name == "v_fma_mixhi_f16"))?
            }
            "v_pk_add_f16" | "v_pk_mul_f16" | "v_pk_min_f16" | "v_pk_max_f16" | "v_pk_fma_f16" => {
                self.pk_f16(inst, name)?
            }
            _ if name.starts_with("image_sample") => self.image_sample(inst)?,
            "image_load" | "image_load_mip" => self.image_load(inst)?,
            "image_store" | "image_store_mip" => self.image_store(inst)?,
            _ if name.starts_with("image_gather4") => self.image_gather(inst)?,
            "image_get_lod" => self.image_get_lod(inst)?,
            "exp" => self.export(inst)?,
            _ => return refuse(format!("instruction '{inst}'")),
        }
        Ok(())
    }

    fn permlane16(&mut self, inst: &Inst, x16: bool) -> Result<(), Unsupported> {
        if !self.wave64() {
            return self.permlane16_lanes(inst, x16);
        }
        let src0 = self.source(inst, 0, false)?;
        let s0 = self.source(inst, 1, false)?;
        let s1 = self.source(inst, 2, false)?;
        let d = self.dst(&inst.ops[0])?;
        let fi = (inst.mods.op_sel & 1) != 0;
        let bc = (inst.mods.op_sel & 2) != 0;
        self.uses_wave64 = true;
        self.uses_gi = true;
        let row_expr = if x16 {
            "((bx_pl & ~15u) ^ 16u)"
        } else {
            "(bx_pl & ~15u)"
        };
        self.emit("{");
        self.emit("  uint bx_pl = bx_gi & 63u;");
        self.emit(format!(
            "  uint bx_psel = ((((bx_pl & 8u) != 0u) ? ({s1}) : ({s0})) >> ((bx_pl & 7u) * 4u)) & 15u;"
        ));
        self.emit(format!("  uint bx_psrc = {row_expr} + bx_psel;"));
        self.emit(format!(
            "  uint bx_pv = bx_readlane64({src0}, bx_psrc, bx_gi);"
        ));
        let mut conds = Vec::new();
        if self.structured {
            conds.push("exec".to_string());
        }
        if self.structured && !fi {
            self.emit("  uint2 bx_peb = bx_ballot64(exec, bx_gi);");
            let active = "(((bx_psrc < 32u ? (bx_peb.x >> bx_psrc) : (bx_peb.y >> (bx_psrc - 32u))) & 1u) != 0u)";
            if bc {
                self.emit(format!("  if (!{active}) {{ bx_pv = 0u; }}"));
            } else {
                conds.push(active.to_string());
            }
        }
        if conds.is_empty() {
            self.emit(format!("  {d} = bx_pv;"));
        } else {
            self.emit(format!("  if ({}) {{ {d} = bx_pv; }}", conds.join(" && ")));
        }
        self.emit("}");
        Ok(())
    }

    /// `v_permlane16_b32` / `v_permlanex16_b32` in a vertex or pixel shader (RDNA 2 ISA VOP3
    /// 887, 888): lane `16 * row + i` reads lane `lanesel[4i+3:4i]` of its own row (permlane16) or
    /// of row `{row[1], ~row[0]}` (permlanex16), with `lanesel = {S2, S1}`. Both stay within a
    /// group of 32 lanes. OP_SEL[0] is FI (an inactive source is read anyway) and OP_SEL[1]
    /// BOUND_CTRL (an inactive source reads 0; otherwise the lane keeps its destination). The
    /// read is made in uniform control flow; the write follows `exec`.
    fn permlane16_lanes(&mut self, inst: &Inst, x16: bool) -> Result<(), Unsupported> {
        let src0 = self.source(inst, 0, false)?;
        let s0 = self.source(inst, 1, false)?;
        let s1 = self.source(inst, 2, false)?;
        let d = self.dst(&inst.ops[0])?;
        let fi = (inst.mods.op_sel & 1) != 0;
        let bc = (inst.mods.op_sel & 2) != 0;
        let mut lines = vec![
            "{".to_string(),
            format!("  uint bx_psrc = {};", permlane_source(LANE, &s0, &s1, x16)),
            format!("  uint bx_pv = WaveReadLaneAt({src0}, bx_psrc);"),
        ];
        let mut conds = Vec::new();
        if self.structured {
            conds.push("exec".to_string());
            if !fi {
                lines.push(
                    "  bool bx_pa = WaveReadLaneAt(exec ? 1u : 0u, bx_psrc) != 0u;".to_string(),
                );
                if bc {
                    lines.push("  if (!bx_pa) { bx_pv = 0u; }".to_string());
                } else {
                    conds.push("bx_pa".to_string());
                }
            }
        }
        if conds.is_empty() {
            lines.push(format!("  {d} = bx_pv;"));
        } else {
            lines.push(format!("  if ({}) {{ {d} = bx_pv; }}", conds.join(" && ")));
        }
        lines.push("}".to_string());
        for l in lines {
            self.emit(l);
        }
        Ok(())
    }

    fn v_shift64(&mut self, inst: &Inst) -> Result<(), Unsupported> {
        let (d, _) = inst.ops[0]
            .vgpr()
            .ok_or_else(|| Unsupported(format!("'{inst}'")))?;
        let shift = self.source(inst, 0, false)?;
        let (s_lo, s_hi) = match inst.ops[inst.first_src + 1] {
            Operand::Sgpr { n, count: 2 } => {
                let lo = self.src(&Operand::Sgpr { n, count: 1 }, false, false)?;
                let hi = self.src(&Operand::Sgpr { n: n + 1, count: 1 }, false, false)?;
                (lo, hi)
            }
            Operand::Vgpr { n, count: 2 } => {
                let lo = self.src(&Operand::Vgpr { n, count: 1 }, false, false)?;
                let hi = self.src(&Operand::Vgpr { n: n + 1, count: 1 }, false, false)?;
                (lo, hi)
            }
            Operand::Int(v) => {
                let v = i64::from(v) as u64;
                (format!("{}u", v as u32), format!("{}u", (v >> 32) as u32))
            }
            Operand::Literal(v) => (format!("0x{v:x}u"), "0u".to_string()),
            _ => return refuse(format!("'{inst}'")),
        };
        let d_lo = self.dst(&Operand::Vgpr { n: d, count: 1 })?;
        let d_hi = self.dst(&Operand::Vgpr { n: d + 1, count: 1 })?;
        self.emit("{");
        self.emit(format!("  uint bx_sh = ({shift}) & 63u;"));
        self.emit(format!("  uint bx_lo = {s_lo}; uint bx_hi = {s_hi};"));
        match inst.name {
            "v_lshrrev_b64" => {
                self.emit("  uint bx_rlo = (bx_sh == 0u) ? bx_lo : (bx_sh < 32u ? ((bx_lo >> bx_sh) | (bx_hi << (32u - bx_sh))) : (bx_hi >> (bx_sh - 32u)));");
                self.emit("  uint bx_rhi = (bx_sh < 32u) ? (bx_hi >> bx_sh) : 0u;");
            }
            "v_lshlrev_b64" => {
                self.emit("  uint bx_rlo = (bx_sh < 32u) ? (bx_lo << bx_sh) : 0u;");
                self.emit("  uint bx_rhi = (bx_sh == 0u) ? bx_hi : (bx_sh < 32u ? ((bx_hi << bx_sh) | (bx_lo >> (32u - bx_sh))) : (bx_lo << (bx_sh - 32u)));");
            }
            "v_ashrrev_i64" => {
                self.emit("  uint bx_rlo = (bx_sh == 0u) ? bx_lo : (bx_sh < 32u ? ((bx_lo >> bx_sh) | (bx_hi << (32u - bx_sh))) : (uint)((int)bx_hi >> (bx_sh - 32u)));");
                self.emit("  uint bx_rhi = (bx_sh < 32u) ? (uint)((int)bx_hi >> bx_sh) : (uint)((int)bx_hi >> 31);");
            }
            _ => return refuse(format!("'{inst}'")),
        }
        self.emit(format!("  {d_lo} = bx_rlo; {d_hi} = bx_rhi;"));
        self.emit("}");
        Ok(())
    }

    fn s_bit_mask_scalar(&mut self, inst: &Inst, op: &str) -> Result<(), Unsupported> {
        if !self.wave64() {
            return refuse(format!("instruction '{inst}'"));
        }
        let m = self.mask_src(&inst.ops[1].clone())?;
        if let Some((n, _)) = inst.ops[0].sgpr() {
            self.sprov.insert(n, Prov::Unknown);
        }
        let d = self.dst(&inst.ops[0])?;
        self.uses_wave64 = true;
        self.uses_gi = true;
        let body = match op {
            "flbit64" => {
                "(bx_b.y != 0u) ? (31u - firstbithigh(bx_b.y)) : ((bx_b.x != 0u) ? (63u - firstbithigh(bx_b.x)) : 0xffffffffu)"
            }
            "ff1_64" => {
                "(bx_b.x != 0u) ? firstbitlow(bx_b.x) : ((bx_b.y != 0u) ? (32u + firstbitlow(bx_b.y)) : 0xffffffffu)"
            }
            "bcnt1_64" => "countbits(bx_b.x) + countbits(bx_b.y)",
            _ => return refuse(format!("instruction '{inst}'")),
        };
        self.emit(format!(
            "{{ uint2 bx_b = bx_ballot64({m}, bx_gi); {d} = {body}; }}"
        ));
        Ok(())
    }

    fn s_bcnt1_32(&mut self, inst: &Inst) -> Result<(), Unsupported> {
        if let Some((n, _)) = inst.ops[0].sgpr() {
            self.sprov.insert(n, Prov::Unknown);
        }
        let d = self.dst(&inst.ops[0])?;
        match inst.ops[1] {
            Operand::Special(s @ ("vcc_lo" | "vcc_hi" | "exec_lo" | "exec_hi"))
                if self.wave64() =>
            {
                let mask = if s.starts_with("vcc") { "vcc" } else { "exec" };
                let half = if s.ends_with("_hi") { "y" } else { "x" };
                self.uses_wave64 = true;
                self.uses_gi = true;
                self.emit(format!(
                    "{{ uint2 bx_b = bx_ballot64({mask}, bx_gi); {d} = countbits(bx_b.{half}); }}"
                ));
                Ok(())
            }
            _ => {
                let a = self.source(inst, 0, false)?;
                self.emit(format!("{d} = countbits({a});"));
                if self.structured {
                    self.emit(format!("scc = {d} != 0u;"));
                }
                Ok(())
            }
        }
    }

    /// Resolve a buffer descriptor register (`s[rsrc:rsrc+3]`) as a writable UAV buffer:
    /// either a root UAV (`rootbuf{param}`) or a table UAV (`uavbuf{suffix}`).
    fn uav_buffer_target(
        &mut self,
        inst: &Inst,
        rsrc: u16,
        scalar_expr: Option<&String>,
    ) -> Result<(String, String), Unsupported> {
        if let Some((param, kind, stride)) = self.root_buffer(rsrc) {
            if kind != RootKind::Uav {
                return refuse(format!("'{inst}': write to non-UAV root parameter {param}"));
            }
            let at = self.root_buffer_addr(inst, param, stride, scalar_expr)?;
            self.root_buffers.insert(param);
            return Ok((format!("rootbuf{param}"), at));
        }
        if let Some(Prov::TableDescriptor(table, off)) = self.sprov.get(&rsrc).cloned()
            && off % 32 == 0
        {
            let entry = off / 32;
            let at = self.root_buffer_addr(inst, table as usize, 0, scalar_expr)?;
            self.uav_buffers.insert((table, entry));
            return Ok((format!("uavbuf{}", res_suffix(table, entry)), at));
        }
        refuse(format!(
            "'{inst}': buffer write through {:?}",
            self.sprov.get(&rsrc)
        ))
    }

    fn buffer_store(&mut self, inst: &Inst, count: u16) -> Result<(), Unsupported> {
        let (v, _) = inst.ops[0]
            .vgpr()
            .ok_or_else(|| Unsupported(format!("'{inst}'")))?;
        let rsrc = inst.ops[2].sgpr().map(|(n, _)| n).unwrap_or(u16::MAX);
        let scalar_expr = match inst.ops.get(3) {
            None | Some(Operand::Int(0)) => None,
            Some(op) => Some(self.src(&op.clone(), false, false)?),
        };
        let (buf, at) = self.uav_buffer_target(inst, rsrc, scalar_expr.as_ref())?;
        for i in 0..count {
            let val = self.src(&Operand::Vgpr { n: v + i, count: 1 }, false, false)?;
            self.emit(format!(
                "{buf}.Store(({at}) + {}u, {val});",
                4 * u32::from(i)
            ));
        }
        Ok(())
    }

    /// `buffer_store_format_*` to a UAV buffer bound through a descriptor table: packs 1–4 lanes
    /// according to the binding's runtime format code (`BXFMT`) and stores into `uavbuf{n}`.
    fn typed_store(&mut self, inst: &Inst, count: u16) -> Result<(), Unsupported> {
        let (v, _) = inst.ops[0]
            .vgpr()
            .ok_or_else(|| Unsupported(format!("'{inst}'")))?;
        let rsrc = inst.ops[2].sgpr().map(|(n, _)| n).unwrap_or(u16::MAX);
        let (table, entry) = match self.sprov.get(&rsrc) {
            Some(Prov::TableDescriptor(table, off)) if off % 32 == 0 => (*table, off / 32),
            p => {
                return refuse(format!(
                    "'{inst}': a typed buffer store through {p:?}; only descriptor-table UAV buffers have a format code"
                ));
            }
        };
        if !self.typed_buffers.contains(&(table, entry)) && self.typed_buffers.len() >= FORMAT_SLOTS
        {
            return refuse(format!(
                "'{inst}': more than {FORMAT_SLOTS} typed buffers in one shader"
            ));
        }
        let (index, voffset) = match (inst.mods.idxen, inst.mods.offen, &inst.ops[1]) {
            (true, false, Operand::Vgpr { n, count: 1 }) => (
                self.src(&Operand::Vgpr { n: *n, count: 1 }, false, false)?,
                None,
            ),
            (false, true, Operand::Vgpr { n, count: 1 }) => (
                "0u".to_string(),
                Some(self.src(&Operand::Vgpr { n: *n, count: 1 }, false, false)?),
            ),
            (true, true, Operand::Vgpr { n, count: 2 }) => (
                self.src(&Operand::Vgpr { n: *n, count: 1 }, false, false)?,
                Some(self.src(&Operand::Vgpr { n: n + 1, count: 1 }, false, false)?),
            ),
            (false, false, Operand::Off) => ("0u".to_string(), None),
            _ => return refuse(format!("'{inst}'")),
        };
        let mut terms: Vec<String> = voffset.into_iter().collect();
        match inst.ops.get(3) {
            None | Some(Operand::Int(0)) => {}
            Some(op) => terms.push(self.src(&op.clone(), false, false)?),
        }
        terms.push(format!("{}u", inst.mods.offset));
        let mut vals = Vec::with_capacity(4);
        for i in 0..4u16 {
            if i < count {
                vals.push(self.src(&Operand::Vgpr { n: v + i, count: 1 }, false, false)?);
            } else {
                vals.push("0u".to_string());
            }
        }
        self.uav_buffers.insert((table, entry));
        self.typed_buffers.insert((table, entry));
        self.typed_store_buffers.insert((table, entry));
        let n = res_suffix(table, entry);
        self.emit(format!(
            "bx_fmtstore{n}({index}, {}, uint4({}, {}, {}, {}), {count}u);",
            terms.join(" + "),
            vals[0],
            vals[1],
            vals[2],
            vals[3],
        ));
        Ok(())
    }

    fn buffer_atomic(&mut self, inst: &Inst) -> Result<(), Unsupported> {
        let (v, _) = inst.ops[0]
            .vgpr()
            .ok_or_else(|| Unsupported(format!("'{inst}'")))?;
        let rsrc = inst.ops[2].sgpr().map(|(n, _)| n).unwrap_or(u16::MAX);
        let scalar_expr = match inst.ops.get(3) {
            None | Some(Operand::Int(0)) => None,
            Some(op) => Some(self.src(&op.clone(), false, false)?),
        };
        let (buf, at) = self.uav_buffer_target(inst, rsrc, scalar_expr.as_ref())?;
        let val = self.src(&Operand::Vgpr { n: v, count: 1 }, false, false)?;
        let ret = inst.mods.glc;
        if ret {
            self.write_v(v);
        }
        let op = inst.name.trim_start_matches("buffer_atomic_");
        match op {
            "add" | "sub" | "umin" | "umax" | "and" | "or" | "xor" | "swap" => {
                let (method, arg) = match op {
                    "add" => ("InterlockedAdd", val),
                    "sub" => ("InterlockedAdd", format!("(0u - {val})")),
                    "umin" => ("InterlockedMin", val),
                    "umax" => ("InterlockedMax", val),
                    "and" => ("InterlockedAnd", val),
                    "or" => ("InterlockedOr", val),
                    "xor" => ("InterlockedXor", val),
                    "swap" => ("InterlockedExchange", val),
                    _ => unreachable!(),
                };
                if ret {
                    self.emit(format!(
                        "{{ uint bx_orig = 0u; {buf}.{method}({at}, {arg}, bx_orig); v{v} = bx_orig; }}"
                    ));
                } else if op == "swap" {
                    self.emit(format!(
                        "{{ uint bx_orig = 0u; {buf}.{method}({at}, {arg}, bx_orig); }}"
                    ));
                } else {
                    self.emit(format!("{buf}.{method}({at}, {arg});"));
                }
                Ok(())
            }
            "cmpswap" => {
                let cmp = self.src(&Operand::Vgpr { n: v + 1, count: 1 }, false, false)?;
                if ret {
                    self.emit(format!(
                        "{{ uint bx_orig = 0u; {buf}.InterlockedCompareExchange({at}, {cmp}, {val}, bx_orig); v{v} = bx_orig; }}"
                    ));
                } else {
                    self.emit(format!(
                        "{{ uint bx_orig = 0u; {buf}.InterlockedCompareExchange({at}, {cmp}, {val}, bx_orig); }}"
                    ));
                }
                Ok(())
            }
            _ => refuse(format!("instruction '{inst}'")),
        }
    }

    fn global_mem(&mut self, inst: &Inst, count: u16, store: bool) -> Result<(), Unsupported> {
        // global_load_dword*: ops = [vdst, vaddr, saddr]
        // global_store_dword*: ops = [vaddr, vdata, saddr]
        let (vdata_op, vaddr_op, saddr_op) = if store {
            (&inst.ops[1], &inst.ops[0], &inst.ops[2])
        } else {
            (&inst.ops[0], &inst.ops[1], &inst.ops[2])
        };
        if !store && self.shader_code.loads.contains(&inst.at) {
            let (reg, _) = vaddr_op
                .vgpr()
                .ok_or_else(|| Unsupported(format!("'{inst}'")))?;
            let lo = self.src(&Operand::Vgpr { n: reg, count: 1 }, false, false)?;
            let hi = self.src(
                &Operand::Vgpr {
                    n: reg + 1,
                    count: 1,
                },
                false,
                false,
            )?;
            let d = self.dst(vdata_op)?;
            let segment = crate::shader_code::CODE_SEGMENT;
            self.emit(format!(
                "{d} = {hi} == {segment}u ? bx_code_word({lo}) : 0u;"
            ));
            return Ok(());
        }
        let Some((sbase, _)) = saddr_op.sgpr() else {
            return refuse(format!("instruction '{inst}'"));
        };
        let Some((param, kind, _)) = self.root_buffer(sbase) else {
            return refuse(format!("instruction '{inst}'"));
        };
        if store && kind != RootKind::Uav {
            return refuse(format!("'{inst}': write to non-UAV root parameter {param}"));
        }
        let vaddr = self.src(&vaddr_op.clone(), false, false)?;
        let at = if inst.mods.offset != 0 {
            format!("({vaddr} + {}u)", inst.mods.offset)
        } else {
            vaddr
        };
        let (v, _) = vdata_op
            .vgpr()
            .ok_or_else(|| Unsupported(format!("'{inst}'")))?;
        if store {
            self.root_buffers.insert(param);
            for i in 0..count {
                let val = self.src(&Operand::Vgpr { n: v + i, count: 1 }, false, false)?;
                self.emit(format!(
                    "rootbuf{param}.Store({at} + {}u, {val});",
                    4 * u32::from(i)
                ));
            }
        } else {
            let t = self.ntmp;
            for i in 0..u32::from(count) {
                let word = self.root_buffer_word(param, kind, &at, i);
                self.emit(format!("t{t}_{i} = {word};"));
            }
            for i in 0..usize::from(count) {
                let dst = self.dst(&Operand::Vgpr {
                    n: v + i as u16,
                    count: 1,
                })?;
                self.emit(format!("{dst} = t{t}_{i};"));
            }
            self.tmps.push((t, usize::from(count)));
            self.ntmp += 1;
        }
        Ok(())
    }

    fn image_store(&mut self, inst: &Inst) -> Result<(), Unsupported> {
        if inst.mods.d16 || inst.mods.tfe {
            return refuse(format!(
                "image_store modifiers (d16={} tfe={}) in '{inst}'",
                inst.mods.d16, inst.mods.tfe
            ));
        }
        if !matches!(inst.mods.dim, 0 | 1 | 2 | 4 | 5) {
            return refuse(format!("'{inst}'"));
        }
        let (rsrc, _) = inst.ops[2]
            .sgpr()
            .ok_or_else(|| Unsupported(format!("'{inst}'")))?;
        let (table, tex) = match self.sprov.get(&rsrc) {
            Some(Prov::Texture(t, tex)) => (*t, *tex),
            p => return refuse(format!("image_store through {p:?}")),
        };
        if let Some(&prev) = self.uav_texture_dims.get(&(table, tex))
            && prev != inst.mods.dim
        {
            return refuse(format!(
                "uavtex {} used with two dimensions",
                res_suffix(table, tex)
            ));
        }
        self.uav_textures.insert((table, tex));
        self.uav_texture_dims.insert((table, tex), inst.mods.dim);
        let name = res_suffix(table, tex);

        let (vdata, _) = inst.ops[0]
            .vgpr()
            .ok_or_else(|| Unsupported(format!("'{inst}'")))?;
        let dmask = inst.mods.dmask;
        if dmask == 0 {
            return refuse(format!("'{inst}'"));
        }
        let mut reg_i = 0u16;
        let mut vals = Vec::with_capacity(4);
        for bit in 0..4 {
            if dmask & (1 << bit) != 0 {
                let s = self.src(
                    &Operand::Vgpr {
                        n: vdata + reg_i,
                        count: 1,
                    },
                    false,
                    true,
                )?;
                vals.push(s);
                reg_i += 1;
            } else {
                vals.push("0.0f".to_string());
            }
        }
        let n_coords = match inst.mods.dim {
            0 => 1,
            1 | 4 => 2,
            _ => 3,
        };
        let mut a = Vec::new();
        for k in 0..n_coords {
            a.push(self.uint_addr_elem(inst, k)?);
        }
        let coords = match inst.mods.dim {
            0 => a[0].clone(),
            1 | 4 => format!("uint2({}, {})", a[0], a[1]),
            _ => format!("uint3({}, {}, {})", a[0], a[1], a[2]),
        };
        self.emit(format!(
            "uavtex{name}[{coords}] = float4({});",
            vals.join(", ")
        ));
        Ok(())
    }

    /// `ds_swizzle_b32 vdst, vaddr offset:o`: each active lane writes the value of `vaddr` in the
    /// lane the offset names, or 0 when that lane is inactive (RDNA 2 ISA, "DS_SWIZZLE_B32
    /// Details": "reading from an invalid thread results in 0x0"). It reads other lanes, so it is
    /// computed in uniform control flow and only its write follows `exec`. In a pixel shader the
    /// quad mode reads with `QuadReadLaneAt`, which includes helper lanes as the console's
    /// whole-quad mode does.
    fn ds_swizzle(&mut self, inst: &Inst) -> Result<(), Unsupported> {
        if inst.mods.gds {
            return refuse(format!("instruction '{inst}'"));
        }
        let (Some((d, 1)), Some((a, 1))) =
            (inst.ops[0].vgpr(), inst.ops.get(1).and_then(|o| o.vgpr()))
        else {
            return refuse(format!("'{inst}'"));
        };
        let off = inst.mods.offset;
        let src = self.src(&Operand::Vgpr { n: a, count: 1 }, false, false)?;
        let structured = self.structured;
        if self.wave64() {
            let Some(lane) = swizzle_lane(off, "(bx_gi & 63u)") else {
                return refuse(format!(
                    "'{inst}': FFT and rotate swizzle modes are not translated"
                ));
            };
            self.uses_wave64 = true;
            self.uses_gi = true;
            if structured {
                self.emit(format!(
                    "{{ uint bx_sl = {lane}; uint bx_sw = bx_readlane64({src}, bx_sl, bx_gi); uint2 bx_se = bx_ballot64(exec, bx_gi); \
bool bx_sv = (((bx_sl < 32u) ? (bx_se.x >> bx_sl) : (bx_se.y >> (bx_sl - 32u))) & 1u) != 0u; if (exec) {{ v{d} = bx_sv ? bx_sw : 0u; }} }}"
                ));
            } else {
                self.emit(format!("v{d} = bx_readlane64({src}, {lane}, bx_gi);"));
            }
            self.write_v(d);
            return Ok(());
        }
        let Some(lane) = swizzle_lane(off, LANE) else {
            return refuse(format!(
                "'{inst}': FFT and rotate swizzle modes are not translated"
            ));
        };
        let quad = self.stage == Stage::Pixel && off & 0x8000 != 0;
        let read = |val: &str| -> String {
            if !quad {
                return format!("WaveReadLaneAt({val}, {lane})");
            }
            match swizzle_quad_broadcast(off) {
                Some(k) => format!("QuadReadLaneAt({val}, {k}u)"),
                None => format!(
                    "uint4(QuadReadLaneAt({val}, 0u), QuadReadLaneAt({val}, 1u), QuadReadLaneAt({val}, 2u), QuadReadLaneAt({val}, 3u))[(0x{:x}u >> (({LANE} & 3u) << 1)) & 3u]",
                    off & 0xff
                ),
            }
        };
        let value = read(&src);
        if structured {
            let valid = read("(exec ? 1u : 0u)");
            self.emit(format!(
                "{{ uint bx_sw = {value}; bool bx_sv = {valid} != 0u; if (exec) {{ v{d} = bx_sv ? bx_sw : 0u; }} }}"
            ));
        } else {
            self.emit(format!("v{d} = {value};"));
        }
        self.write_v(d);
        Ok(())
    }

    fn ds_op(&mut self, inst: &Inst) -> Result<(), Unsupported> {
        if !self.wave64() || inst.mods.gds {
            return refuse(format!("instruction '{inst}'"));
        }
        self.uses_lds = true;
        let off = inst.mods.offset;
        match inst.name {
            "ds_write_b32" | "ds_write_b64" | "ds_write_b128" => {
                let count = match inst.name {
                    "ds_write_b64" => 2u16,
                    "ds_write_b128" => 4u16,
                    _ => 1u16,
                };
                let addr = self.src(&inst.ops[0].clone(), false, false)?;
                let (v, _) = inst.ops[1]
                    .vgpr()
                    .ok_or_else(|| Unsupported(format!("'{inst}'")))?;
                let mut writes = Vec::new();
                for i in 0..count {
                    let val = self.src(&Operand::Vgpr { n: v + i, count: 1 }, false, false)?;
                    writes.push(format!(
                        "bx_lds[((({addr}) + {off}u) >> 2) + {i}u] = {val};"
                    ));
                }
                if self.structured {
                    self.emit(format!("if (exec) {{ {} }}", writes.join(" ")));
                } else {
                    self.emit(writes.join(" "));
                }
                // Wave64 hardware runs all 64 lanes in lockstep; on Wave32 hosts (Apple Silicon)
                // synchronize the two 32-lane halves uniformly after every LDS write.
                self.emit("GroupMemoryBarrierWithGroupSync();");
                Ok(())
            }
            "ds_write2_b32" | "ds_write2st64_b32" => {
                let stride = if inst.name.contains("st64") {
                    64u32
                } else {
                    1u32
                };
                let off0 = (off & 0xff) * stride;
                let off1 = ((off >> 8) & 0xff) * stride;
                let addr = self.src(&inst.ops[0].clone(), false, false)?;
                let d0 = self.src(&inst.ops[1].clone(), false, false)?;
                let d1 = self.src(&inst.ops[2].clone(), false, false)?;
                let body = format!(
                    "bx_lds[(({addr}) >> 2) + {off0}u] = {d0}; bx_lds[(({addr}) >> 2) + {off1}u] = {d1};"
                );
                if self.structured {
                    self.emit(format!("if (exec) {{ {body} }}"));
                } else {
                    self.emit(body);
                }
                self.emit("GroupMemoryBarrierWithGroupSync();");
                Ok(())
            }
            "ds_read_b32" | "ds_read_b64" | "ds_read_b128" => {
                let count = match inst.name {
                    "ds_read_b64" => 2u16,
                    "ds_read_b128" => 4u16,
                    _ => 1u16,
                };
                let (d, _) = inst.ops[0]
                    .vgpr()
                    .ok_or_else(|| Unsupported(format!("'{inst}'")))?;
                let addr = self.src(&inst.ops[1].clone(), false, false)?;
                let t = self.ntmp;
                for i in 0..count {
                    self.emit(format!(
                        "t{t}_{i} = bx_lds[((({addr}) + {off}u) >> 2) + {i}u];"
                    ));
                }
                for i in 0..count {
                    let dst = self.dst(&Operand::Vgpr { n: d + i, count: 1 })?;
                    self.emit(format!("{dst} = t{t}_{i};"));
                }
                self.tmps.push((t, usize::from(count)));
                self.ntmp += 1;
                Ok(())
            }
            "ds_read2_b32" | "ds_read2st64_b32" => {
                let stride = if inst.name.contains("st64") {
                    64u32
                } else {
                    1u32
                };
                let off0 = (off & 0xff) * stride;
                let off1 = ((off >> 8) & 0xff) * stride;
                let (d, _) = inst.ops[0]
                    .vgpr()
                    .ok_or_else(|| Unsupported(format!("'{inst}'")))?;
                let addr = self.src(&inst.ops[1].clone(), false, false)?;
                let t = self.ntmp;
                self.emit(format!("t{t}_0 = bx_lds[(({addr}) >> 2) + {off0}u];"));
                self.emit(format!("t{t}_1 = bx_lds[(({addr}) >> 2) + {off1}u];"));
                let d0 = self.dst(&Operand::Vgpr { n: d, count: 1 })?;
                let d1 = self.dst(&Operand::Vgpr { n: d + 1, count: 1 })?;
                self.emit(format!("{d0} = t{t}_0;"));
                self.emit(format!("{d1} = t{t}_1;"));
                self.tmps.push((t, 2));
                self.ntmp += 1;
                Ok(())
            }
            _ => refuse(format!("instruction '{inst}'")),
        }
    }

    /// `v_fma_mix_f32`, `v_fma_mixlo_f16`, `v_fma_mixhi_f16` (RDNA 2 ISA, VOP3P opcodes 32-34):
    /// one multiply-add of sources each selected by {op_sel_hi, op_sel}: 0 or 1 is the 32-bit
    /// value, 2 its f16 low half, 3 its f16 high half. NEG negates a source and NEG_HI acts as
    /// absolute value. `dest`: `None` writes the f32 result; `Some(hi)` converts it to f16 and
    /// writes the high (`true`) or low half, keeping the other half.
    fn fma_mix(&mut self, inst: &Inst, dest: Option<bool>) -> Result<(), Unsupported> {
        let mut srcs = Vec::new();
        for i in 0..3 {
            let half = inst.mods.op_sel_hi & (1 << i) != 0;
            let op = &inst.ops[inst.first_src + i];
            // An inline constant or literal read as f16: which value it has is not specified.
            if half
                && matches!(
                    op,
                    Operand::Float(..) | Operand::Literal(_) | Operand::Int(_)
                )
                && *op != Operand::Int(0)
            {
                return refuse(format!("an f16 constant in '{inst}'"));
            }
            let e = self.src(&op.clone(), false, false)?;
            let mut f = if half {
                if inst.mods.op_sel & (1 << i) != 0 {
                    format!("f16tof32(({e} >> 16) & 0xffffu)")
                } else {
                    format!("f16tof32({e} & 0xffffu)")
                }
            } else {
                format!("asfloat({e})")
            };
            if inst.mods.neg_hi & (1 << i) != 0 {
                f = format!("abs({f})");
            }
            if inst.mods.neg & (1 << i) != 0 {
                f = format!("(-{f})");
            }
            srcs.push(f);
        }
        let d = self.dst(&inst.ops[0])?;
        // clamp saturates the f32 product-sum, before any f16 conversion.
        let mad = format!("mad({}, {}, {})", srcs[0], srcs[1], srcs[2]);
        let mad = if inst.mods.clamp {
            format!("saturate({mad})")
        } else {
            mad
        };
        match dest {
            None => self.emit(format!("{d} = asuint({mad});")),
            Some(true) => self.emit(format!("{d} = ({d} & 0xffffu) | (f32tof16({mad}) << 16);")),
            Some(false) => self.emit(format!("{d} = ({d} & 0xffff0000u) | f32tof16({mad});")),
        }
        Ok(())
    }

    /// Packed 2xf16 VOP3P instructions (`v_pk_{add,mul,min,max,fma}_f16`): `op_sel` picks the
    /// low/high half for the low output lane, `op_sel_hi` for the high output lane; `neg`/`neg_hi`
    /// negate the respective lanes; `clamp` saturates both lanes before packing.
    fn pk_f16(&mut self, inst: &Inst, name: &str) -> Result<(), Unsupported> {
        let arity = if name == "v_pk_fma_f16" { 3 } else { 2 };
        let mut lo_srcs = Vec::with_capacity(arity);
        let mut hi_srcs = Vec::with_capacity(arity);
        for i in 0..arity {
            let op = &inst.ops[inst.first_src + i];
            let e = self.src(&op.clone(), false, false)?;
            let pick = |high: bool, neg: bool| -> String {
                let mut f = if high {
                    format!("f16tof32(({e} >> 16) & 0xffffu)")
                } else {
                    format!("f16tof32({e} & 0xffffu)")
                };
                if neg {
                    f = format!("(-{f})");
                }
                f
            };
            lo_srcs.push(pick(
                inst.mods.op_sel & (1 << i) != 0,
                inst.mods.neg & (1 << i) != 0,
            ));
            hi_srcs.push(pick(
                inst.mods.op_sel_hi & (1 << i) != 0,
                inst.mods.neg_hi & (1 << i) != 0,
            ));
        }
        let combine = |s: &[String]| -> String {
            let expr = match name {
                "v_pk_add_f16" => format!("({} + {})", s[0], s[1]),
                "v_pk_mul_f16" => format!("({} * {})", s[0], s[1]),
                "v_pk_min_f16" => format!("min({}, {})", s[0], s[1]),
                "v_pk_max_f16" => format!("max({}, {})", s[0], s[1]),
                "v_pk_fma_f16" => format!("mad({}, {}, {})", s[0], s[1], s[2]),
                _ => unreachable!(),
            };
            if inst.mods.clamp {
                format!("saturate({expr})")
            } else {
                expr
            }
        };
        let lo = combine(&lo_srcs);
        let hi = combine(&hi_srcs);
        let d = self.dst(&inst.ops[0])?;
        self.emit(format!("{d} = f32tof16({lo}) | (f32tof16({hi}) << 16);"));
        Ok(())
    }

    /// The VGPR at address position `pos` of an image instruction (contiguous, or listed by the
    /// NSA encoding), marked as read.
    fn areg(&mut self, inst: &Inst, pos: u16) -> Result<u16, Unsupported> {
        let r = inst
            .address(usize::from(pos))
            .ok_or_else(|| Unsupported(format!("'{inst}'")))?;
        self.used_v.insert(r);
        Ok(r)
    }

    /// `len` float address components from position `pos` (see `areg`).
    fn float_addr(&mut self, inst: &Inst, pos: u16, len: u16) -> Result<String, Unsupported> {
        let mut regs = Vec::new();
        for k in 0..len {
            regs.push(format!("asfloat(v{})", self.areg(inst, pos + k)?));
        }
        Ok(match len {
            1 => regs.remove(0),
            n => format!("float{n}({})", regs.join(", ")),
        })
    }

    fn image_offset(&self, inst: &Inst, reg: u16, dim: u8) -> Result<String, Unsupported> {
        let Some(&imm) = self.vconst.get(&reg) else {
            return refuse(format!("non-constant offset in '{inst}'"));
        };
        let sext6 = |shift: u32| -> i32 { ((((imm >> shift) & 0x3f) as i32) << 26) >> 26 };
        let ox = sext6(0);
        let oy = sext6(8);
        let oz = sext6(16);
        Ok(match dim {
            0 | 4 => format!("{ox}"),
            1 | 5 => format!("int2({ox}, {oy})"),
            2 => format!("int3({ox}, {oy}, {oz})"),
            _ => return refuse(format!("'{inst}'")),
        })
    }

    fn image_zero_offset(dim: u8) -> &'static str {
        match dim {
            0 | 4 => "0",
            2 => "int3(0, 0, 0)",
            _ => "int2(0, 0)",
        }
    }

    /// The value of a scalar source known at translation time: an inline or literal constant,
    /// or an SGPR last set from one.
    fn const_operand(&self, op: &Operand) -> Option<u32> {
        match *op {
            Operand::Int(v) => Some(v as u32),
            Operand::Literal(v) => Some(v),
            Operand::Sgpr { n, count: 1 } => match self.sprov.get(&n) {
                Some(&Prov::Imm(v)) => Some(v),
                _ => None,
            },
            _ => None,
        }
    }

    fn image_sampler(&mut self, inst: &Inst, locals: &mut String) -> Result<String, Unsupported> {
        if let Some((n, _)) = inst.ops.get(3).and_then(Operand::sgpr)
            && let Some(&Prov::HeapDescriptor(HeapKind::Sampler, slot)) = self.sprov.get(&n)
        {
            locals.push_str(&format!(
                "SamplerState bx_sampler = SamplerDescriptorHeap[NonUniformResourceIndex(bx_heap_index{slot})]; "
            ));
            self.heap_reads
                .push(format!("bx_heap_index{slot} < bx_heap_count.y"));
            return Ok("bx_sampler".into());
        }
        if self.root.is_some()
            && let Some((n, _)) = inst.ops.get(3).and_then(Operand::sgpr)
            && let Some(&Prov::TableDescriptor(table, off)) = self.sprov.get(&n)
        {
            if off % 16 != 0 {
                return refuse(format!("unaligned sampler descriptor in '{inst}'"));
            }
            let entry = off / 16;
            self.samplers.insert((table, entry));
            Ok(format!("smp_table{table}_{entry}"))
        } else if let Some(words) = self.const_sampler_words(inst) {
            // Sampler words built from constants (#750): the bank's static sampler of the same
            // state, or the fallback with the reason in a `SMP0` layout line.
            match decode_sampler(words).and_then(|s| bank_register(&s)) {
                Ok(reg) => {
                    self.inline_samplers.insert(reg);
                    Ok(format!("smp_inline{reg}"))
                }
                Err(why) => {
                    self.smp0_reasons
                        .insert(format!("constant sampler outside the bank: {why}"));
                    Ok("smp0".into())
                }
            }
        } else {
            // Words the shader builds itself, not all of them constants: logged once by d3d12_xs.
            // (Words loaded from memory of unmodelled origin are a different case.)
            if let Some((n, _)) = inst.ops.get(3).and_then(Operand::sgpr)
                && (0..4)
                    .any(|i| matches!(self.sprov.get(&(n + i)), Some(Prov::Imm(_) | Prov::Unknown)))
            {
                self.smp0_reasons
                    .insert("sampler words built from values not known at translation".into());
            }
            Ok("smp0".into())
        }
    }

    /// The four sampler words of an image instruction when each is a constant.
    fn const_sampler_words(&self, inst: &Inst) -> Option<[u32; 4]> {
        let (n, count) = inst.ops.get(3).and_then(Operand::sgpr)?;
        if count != 4 {
            return None;
        }
        let mut words = [0u32; 4];
        for (i, w) in words.iter_mut().enumerate() {
            match self.sprov.get(&(n + i as u16)) {
                Some(&Prov::Imm(v)) => *w = v,
                _ => return None,
            }
        }
        Some(words)
    }

    /// image_sample* on 1D, 2D, 3D, 1D-array and 2D-array textures (MIMG `dim` 0, 1, 2, 4, 5), with
    /// a table sampler or the existing fallback for unmodelled descriptors. Comparison (`_c`) forms stay refused until a comparison sampler
    /// slot is added to the root-signature ABI and `d3d12_xs` `widen()`.
    fn image_sample(&mut self, inst: &Inst) -> Result<(), Unsupported> {
        let (d, count) = inst.ops[0]
            .vgpr()
            .ok_or_else(|| Unsupported(format!("'{inst}'")))?;
        let comps: Vec<&str> = (0..4)
            .filter(|i| inst.mods.dmask & (1 << i) != 0)
            .map(|i| ["x", "y", "z", "w"][i])
            .collect();
        if comps.is_empty() || comps.len() != usize::from(count) {
            return refuse(format!("dmask and destination size differ: '{inst}'"));
        }
        let mut locals = String::new();
        let tex = self.image_texture(inst, &[0, 1, 2, 4, 5], &mut locals)?;
        let parts: Vec<&str> = inst
            .name
            .trim_start_matches("image_sample")
            .split('_')
            .filter(|s| !s.is_empty())
            .collect();
        if parts.contains(&"g16") {
            return refuse(format!("'{inst}'"));
        }
        let has_o = parts.contains(&"o");
        let has_b = parts.contains(&"b");
        let has_c = parts.contains(&"c");
        if has_c {
            return refuse(format!(
                "comparison sampler not in root signature: '{inst}'"
            ));
        }
        let has_d = parts.contains(&"d") || parts.contains(&"cd");
        let has_l = parts.contains(&"l");
        let has_lz = parts.contains(&"lz");
        let has_cl = parts.contains(&"cl");

        let mut idx: u16 = 0;
        let offset = if has_o {
            let r = self.areg(inst, idx)?;
            let o = self.image_offset(inst, r, inst.mods.dim)?;
            idx += 1;
            Some(o)
        } else {
            None
        };
        let bias = if has_b {
            let b = self.float_addr(inst, idx, 1)?;
            idx += 1;
            Some(b)
        } else {
            None
        };
        let grads = if has_d {
            let grad_axes: u16 = match inst.mods.dim {
                0 | 4 => 1,
                2 => 3,
                _ => 2,
            };
            let ddx = self.float_addr(inst, idx, grad_axes)?;
            let ddy = self.float_addr(inst, idx + grad_axes, grad_axes)?;
            idx += 2 * grad_axes;
            Some((ddx, ddy))
        } else {
            None
        };
        let coord_regs: u16 = match inst.mods.dim {
            0 => 1,
            1 | 4 => 2,
            _ => 3,
        };
        let coords = self.float_addr(inst, idx, coord_regs)?;
        idx += coord_regs;
        let lod = if has_l {
            let l = self.float_addr(inst, idx, 1)?;
            idx += 1;
            Some(l)
        } else {
            None
        };
        let clamp = if has_cl {
            let cl = self.float_addr(inst, idx, 1)?;
            Some(cl)
        } else {
            None
        };

        let tail = |args: &mut Vec<String>| {
            if let Some(ref o) = offset {
                args.push(o.clone());
            } else if clamp.is_some() {
                args.push(Self::image_zero_offset(inst.mods.dim).to_string());
            }
            if let Some(ref cl) = clamp {
                args.push(cl.clone());
            }
        };

        let sampler = self.image_sampler(inst, &mut locals)?;
        let call = if has_lz {
            if has_b || has_l || has_d || has_cl {
                return refuse(format!("'{inst}'"));
            }
            let mut args = vec![sampler, coords, "0".to_string()];
            if let Some(ref o) = offset {
                args.push(o.clone());
            }
            format!("SampleLevel({})", args.join(", "))
        } else if let Some(lod_val) = lod {
            if has_b || has_d || has_cl {
                return refuse(format!("'{inst}'"));
            }
            let mut args = vec![sampler, coords, lod_val];
            if let Some(ref o) = offset {
                args.push(o.clone());
            }
            format!("SampleLevel({})", args.join(", "))
        } else if let Some(bias_val) = bias {
            if has_d {
                return refuse(format!("'{inst}'"));
            }
            let mut args = vec![sampler, coords, bias_val];
            tail(&mut args);
            format!("SampleBias({})", args.join(", "))
        } else if let Some((ddx, ddy)) = grads {
            let mut args = vec![sampler, coords, ddx, ddy];
            tail(&mut args);
            format!("SampleGrad({})", args.join(", "))
        } else {
            let mut args = vec![sampler, coords];
            tail(&mut args);
            format!("Sample({})", args.join(", "))
        };

        let value = if has_c {
            format!("float4({tex}.{call}, 0.0f, 0.0f, 0.0f)")
        } else {
            format!("{tex}.{call}")
        };
        let read = self.image_read(&locals, &value);
        self.emit(read);
        for (i, comp) in comps.iter().enumerate() {
            let reg = d + i as u16;
            self.emit(format!("  v{reg} = asuint(r.{comp});"));
            self.write_v(reg);
        }
        self.emit("}");
        Ok(())
    }

    /// One unsigned-integer address coordinate, unpacking 16-bit halves when `a16` is set.
    fn uint_addr_elem(&mut self, inst: &Inst, idx: u16) -> Result<String, Unsupported> {
        if inst.mods.a16 {
            let r = self.areg(inst, idx / 2)?;
            if idx % 2 == 0 {
                Ok(format!("(v{r} & 0xffffu)"))
            } else {
                Ok(format!("(v{r} >> 16)"))
            }
        } else {
            let r = self.areg(inst, idx)?;
            Ok(format!("v{r}"))
        }
    }

    /// One signed-integer address coordinate for `Texture*.Load`, unpacking 16-bit unsigned halves
    /// when `a16` is set (RDNA 2 ISA: `a16` integer image coordinates are packed u16 pairs).
    fn int_addr_elem(&mut self, inst: &Inst, idx: u16) -> Result<String, Unsupported> {
        if inst.mods.a16 {
            let r = self.areg(inst, idx / 2)?;
            if idx % 2 == 0 {
                Ok(format!("int(v{r} & 0xffffu)"))
            } else {
                Ok(format!("int(v{r} >> 16)"))
            }
        } else {
            let r = self.areg(inst, idx)?;
            Ok(format!("asint(v{r})"))
        }
    }

    /// The opening of an image read into `float4 r`. A read through a directly indexed heap
    /// (`locals` declares its descriptors) runs only when its indices are below the bound heaps'
    /// counts and, in structured code, a lane of the quad has `exec` set: a console wave with no
    /// active lane touches no descriptor, and the index of such a wave need not be valid. A quad
    /// takes one path, so implicit derivatives stay defined. Otherwise `r` is zero.
    fn image_read(&mut self, locals: &str, value: &str) -> String {
        let reads = std::mem::take(&mut self.heap_reads);
        if locals.is_empty() {
            return format!("{{ float4 r = {value};");
        }
        let mut guard = Vec::new();
        if self.structured {
            guard.push("bx_quad_any(exec)".to_string());
        }
        guard.extend(reads);
        format!(
            "{{ float4 r = 0.0f; if ({}) {{ {locals}r = {value}; }}",
            guard.join(" && ")
        )
    }

    /// The texture an image instruction reads, recorded with its dimension. A texture read with
    /// two different dimensions, and unsupported 16-bit addresses/data, are refused.
    fn image_texture_opts(
        &mut self,
        inst: &Inst,
        dims: &[u8],
        allow_a16: bool,
        locals: &mut String,
    ) -> Result<String, Unsupported> {
        if (!allow_a16 && inst.mods.a16)
            || inst.mods.d16
            || inst.mods.tfe
            || !dims.contains(&inst.mods.dim)
        {
            return refuse(format!(
                "image modifiers (a16={} d16={} tfe={} dim={}) in '{inst}'",
                inst.mods.a16, inst.mods.d16, inst.mods.tfe, inst.mods.dim
            ));
        }
        let rsrc = inst.ops[2].sgpr().map(|(n, _)| n).unwrap_or(u16::MAX);
        let tex = match self.sprov.get(&rsrc) {
            Some(Prov::Texture(table, t)) => (*table, *t),
            Some(&Prov::TextureAt(table, index)) => {
                let Some((_, tag, _)) = texture_array_kind(inst.mods.dim) else {
                    return refuse(format!(
                        "a texture of dimension {} at a computed table entry in '{inst}'",
                        inst.mods.dim
                    ));
                };
                self.texture_arrays.insert((table, inst.mods.dim));
                self.used_s.insert(index);
                return Ok(format!(
                    "texarr{table}_{tag}[bx_arre{table}(s{index}) * {ARRAY_DESCRIPTOR_STRIDE}u]"
                ));
            }
            Some(Prov::HeapDescriptor(HeapKind::Resource, slot)) => {
                let kind = texture_kind(inst.mods.dim);
                locals.push_str(&format!(
                    "{kind}<float4> bx_texture = ResourceDescriptorHeap[NonUniformResourceIndex(bx_heap_index{slot})]; "
                ));
                self.heap_reads
                    .push(format!("bx_heap_index{slot} < bx_heap_count.x"));
                return Ok("bx_texture".into());
            }
            other => return refuse(format!("image read through {other:?} in '{inst}'")),
        };
        if *self.texture_dims.entry(tex).or_insert(inst.mods.dim) != inst.mods.dim {
            return refuse(format!("texture read with two dimensions: '{inst}'"));
        }
        self.textures.insert(tex);
        Ok(format!("tex{}", res_suffix(tex.0, tex.1)))
    }

    fn image_texture(
        &mut self,
        inst: &Inst,
        dims: &[u8],
        locals: &mut String,
    ) -> Result<String, Unsupported> {
        self.image_texture_opts(inst, dims, false, locals)
    }

    /// image_load and image_load_mip: texels at integer coordinates (`Load`).
    /// 1D: x; 2D / 1D array: x, y; 3D / 2D array: x, y, z/slice.
    fn image_load(&mut self, inst: &Inst) -> Result<(), Unsupported> {
        let mut locals = String::new();
        let tex = self.image_texture_opts(inst, &[0, 1, 2, 4, 5], true, &mut locals)?;
        let (d, count) = inst.ops[0]
            .vgpr()
            .ok_or_else(|| Unsupported(format!("'{inst}'")))?;
        let comps: Vec<&str> = (0..4)
            .filter(|i| inst.mods.dmask & (1 << i) != 0)
            .map(|i| ["x", "y", "z", "w"][i])
            .collect();
        if comps.is_empty() || comps.len() != usize::from(count) {
            return refuse(format!("dmask and destination size differ: '{inst}'"));
        }
        let n_coords: u16 = match inst.mods.dim {
            0 => 1,
            1 | 4 => 2,
            _ => 3,
        };
        let mut a = Vec::new();
        for k in 0..n_coords {
            a.push(self.int_addr_elem(inst, k)?);
        }
        let mip = if inst.name == "image_load_mip" {
            self.int_addr_elem(inst, n_coords)?
        } else {
            "0".to_string()
        };
        let coords = match inst.mods.dim {
            0 => format!("int2({}, {mip})", a[0]),
            1 | 4 => format!("int3({}, {}, {mip})", a[0], a[1]),
            _ => format!("int4({}, {}, {}, {mip})", a[0], a[1], a[2]),
        };
        let read = self.image_read(&locals, &format!("{tex}.Load({coords})"));
        self.emit(read);
        for (i, comp) in comps.iter().enumerate() {
            let reg = d + i as u16;
            self.emit(format!("  v{reg} = asuint(r.{comp});"));
            self.write_v(reg);
        }
        self.emit("}");
        Ok(())
    }

    /// image_gather4* on 2D and 2D-array textures: the four texels around the coordinates, one
    /// component (the single dmask bit) each, in Direct3D's Gather order.
    fn image_gather(&mut self, inst: &Inst) -> Result<(), Unsupported> {
        let mut locals = String::new();
        let tex = self.image_texture(inst, &[1, 5], &mut locals)?;
        let (d, count) = inst.ops[0]
            .vgpr()
            .ok_or_else(|| Unsupported(format!("'{inst}'")))?;
        let parts: Vec<&str> = inst
            .name
            .trim_start_matches("image_gather4")
            .split('_')
            .filter(|s| !s.is_empty())
            .collect();
        if inst.name == "image_gather4h"
            || parts.contains(&"b")
            || parts.contains(&"l")
            || parts.contains(&"cl")
        {
            return refuse(format!("'{inst}'"));
        }
        let has_o = parts.contains(&"o");
        let has_c = parts.contains(&"c");
        let comp = match inst.mods.dmask {
            1 => "Red",
            2 => "Green",
            4 => "Blue",
            8 => "Alpha",
            _ => return refuse(format!("'{inst}'")),
        };
        if count != 4 {
            return refuse(format!("'{inst}'"));
        }
        if has_c {
            return refuse(format!(
                "comparison sampler not in root signature: '{inst}'"
            ));
        }
        let mut idx: u16 = 0;
        let offset = if has_o {
            let r = self.areg(inst, idx)?;
            let o = self.image_offset(inst, r, inst.mods.dim)?;
            idx += 1;
            Some(o)
        } else {
            None
        };
        let coord_regs = if inst.mods.dim == 5 { 3 } else { 2 };
        let coords = self.float_addr(inst, idx, coord_regs)?;

        let sampler = self.image_sampler(inst, &mut locals)?;
        let mut args = vec![sampler, coords];
        if let Some(o) = offset {
            args.push(o);
        }
        let call = format!("Gather{comp}({})", args.join(", "));
        let read = self.image_read(&locals, &format!("{tex}.{call}"));
        self.emit(read);
        for (i, comp) in ["x", "y", "z", "w"].iter().enumerate() {
            let reg = d + i as u16;
            self.emit(format!("  v{reg} = asuint(r.{comp});"));
            self.write_v(reg);
        }
        self.emit("}");
        Ok(())
    }

    /// `image_get_lod` in a pixel shader: channel 0 is clamped LOD (`CalculateLevelOfDetail`),
    /// channel 1 is unclamped LOD (`CalculateLevelOfDetailUnclamped`).
    fn image_get_lod(&mut self, inst: &Inst) -> Result<(), Unsupported> {
        if self.stage != Stage::Pixel {
            return refuse(format!("'{inst}': image_get_lod outside a pixel shader"));
        }
        let mut locals = String::new();
        let tex = self.image_texture(inst, &[0, 1, 2, 3, 4, 5], &mut locals)?;
        let (d, count) = inst.ops[0]
            .vgpr()
            .ok_or_else(|| Unsupported(format!("'{inst}'")))?;
        if inst.mods.dmask == 0 || (inst.mods.dmask & !0x3) != 0 {
            return refuse(format!("'{inst}'"));
        }
        let coord_regs: u16 = match inst.mods.dim {
            0 | 4 => 1,
            1 | 5 => 2,
            2 | 3 => 3,
            _ => return refuse(format!("'{inst}'")),
        };
        let coords = self.float_addr(inst, 0, coord_regs)?;
        let sampler = self.image_sampler(inst, &mut locals)?;
        let clamped = if (inst.mods.dmask & 1) != 0 {
            format!("{tex}.CalculateLevelOfDetail({sampler}, {coords})")
        } else {
            "0.0f".to_string()
        };
        let unclamped = if (inst.mods.dmask & 2) != 0 {
            format!("{tex}.CalculateLevelOfDetailUnclamped({sampler}, {coords})")
        } else {
            "0.0f".to_string()
        };
        let read = self.image_read(
            &locals,
            &format!("float4({clamped}, {unclamped}, 0.0f, 0.0f)"),
        );
        self.emit(read);
        let mut out = 0u16;
        for bit in 0..2u8 {
            if (inst.mods.dmask & (1 << bit)) != 0 {
                if out >= u16::from(count) {
                    return refuse(format!("'{inst}'"));
                }
                let comp = if bit == 0 { "x" } else { "y" };
                let reg = d + out;
                self.emit(format!("  v{reg} = asuint(r.{comp});"));
                self.write_v(reg);
                out += 1;
            }
        }
        self.emit("}");
        Ok(())
    }

    fn export(&mut self, inst: &Inst) -> Result<(), Unsupported> {
        if self.stage == Stage::Mesh {
            return self.mesh_export(inst);
        }
        let target = inst.ops[0].to_string();
        let vals: Vec<Operand> = inst.ops[1..5].to_vec();
        // `mrtz` carries depth in x, then stencil, sample mask and alpha (for alpha to coverage):
        // only depth is translated.
        if target == "mrtz"
            && (inst.mods.compr
                || vals[0] == Operand::Off
                || vals[1..].iter().any(|v| *v != Operand::Off))
        {
            return refuse(format!(
                "'{inst}': only a depth export to mrtz is translated"
            ));
        }
        if let Some(n) = target.strip_prefix("mrt")
            && n.parse::<u32>().is_ok_and(|n| n >= 8)
        {
            return refuse(format!("'{inst}': render target beyond 7"));
        }
        let ex: Vec<String> = if inst.mods.compr {
            // Each enabled half exports two 16-bit values; a disabled half exports zeros.
            let mut ex = Vec::new();
            for half in [&vals[0], &vals[2]] {
                if *half == Operand::Off {
                    ex.extend(["0.0f".to_string(), "0.0f".to_string()]);
                } else {
                    let h = self.src(half, false, false)?;
                    ex.push(format!("f16tof32({h} & 0xffffu)"));
                    ex.push(format!("f16tof32({h} >> 16)"));
                }
            }
            ex
        } else {
            let mut ex = Vec::new();
            for v in &vals {
                ex.push(if *v == Operand::Off {
                    "0.0f".to_string()
                } else {
                    self.src(v, false, true)?
                });
            }
            ex
        };
        // Registers are reused after an export: take the values now. In structured mode each
        // target has one variable, assigned by whichever block exports it.
        let name = if self.structured {
            format!("exp_{target}")
        } else {
            format!("exp{}_{target}", self.nexp)
        };
        self.nexp += 1;
        if self.structured {
            // The pixel shader's final export with the valid-mask bit: lanes no longer in exec
            // were killed.
            if self.stage == Stage::Pixel && inst.mods.vm {
                self.emit("if (!exec) discard;");
            }
            if !self.hoisted.contains(&name) {
                self.hoisted.push(name.clone());
            }
            self.emit(format!("{name} = float4({});", ex.join(", ")));
        } else {
            self.emit(format!("float4 {name} = float4({});", ex.join(", ")));
        }
        self.exports.insert(
            target,
            ["x", "y", "z", "w"]
                .iter()
                .map(|c| format!("{name}.{c}"))
                .collect(),
        );
        Ok(())
    }

    /// A mesh shader export: thread i's vertex (`pos0`, `paramN`) or primitive (`prim`). The
    /// values are kept per thread (`exp_<target>`, `bx_ms_prim`) and written to the outputs
    /// after the group has run, once `SetMeshOutputCounts` has been called (`build_ms`). Only
    /// lanes in exec export.
    fn mesh_export(&mut self, inst: &Inst) -> Result<(), Unsupported> {
        let target = inst.ops[0].to_string();
        if inst.mods.compr {
            return refuse(format!("compressed mesh export '{inst}'"));
        }
        let guard = if self.structured { "if (exec) " } else { "" };
        if target == "prim" {
            // One dword: the vertex indices and the null flag. The other three are unused.
            let v = match &inst.ops[1] {
                Operand::Off => "0x80000000u".to_string(),
                op => self.src(op, false, false)?,
            };
            self.emit(format!(
                "{guard}{{ bx_ms_prim = {v}; bx_ms_has_prim = true; }}"
            ));
            self.exports.insert(target, vec!["bx_ms_prim".into()]);
            return Ok(());
        }
        let clip_export = target == "pos1"
            && self.ms_clip_distances.is_some_and(|count| {
                inst.ops[1..=count as usize]
                    .iter()
                    .all(|op| *op != Operand::Off)
            });
        if target != "pos0" && !target.starts_with("param") && !clip_export {
            return refuse(format!("mesh export to {target} in '{inst}'"));
        }
        let mut ex = Vec::new();
        for v in &inst.ops[1..5] {
            ex.push(if *v == Operand::Off {
                "0.0f".to_string()
            } else {
                self.src(v, false, true)?
            });
        }
        let name = format!("exp_{target}");
        if !self.hoisted.contains(&name) {
            self.hoisted.push(name.clone());
        }
        self.emit(format!("{guard}{{ {name} = float4({}); }}", ex.join(", ")));
        self.exports.insert(
            target,
            ["x", "y", "z", "w"]
                .iter()
                .map(|c| format!("{name}.{c}"))
                .collect(),
        );
        Ok(())
    }

    /// Constants parameters whose values the shader reads from their registers on entry
    /// (register form): (register, parameter, value index).
    fn register_constants(&self) -> Vec<(u16, usize, u32)> {
        let Some(layout) = self.root.as_ref().filter(|l| !l.memory_based) else {
            return Vec::new();
        };
        let first = self.first_root_sgpr();
        self.used_s
            .iter()
            .filter(|&&n| n >= first)
            .filter_map(|&n| {
                let (param, word) = layout.locate(u32::from(n - first))?;
                (layout.parameters[param].kind == RootKind::Constants).then_some((n, param, word))
            })
            .collect()
    }

    /// Root parameters the shader reads other than through a table.
    pub fn root_uses(&self) -> BTreeSet<usize> {
        let mut uses: BTreeSet<usize> = self
            .root_buffers
            .union(&self.root_constants)
            .copied()
            .collect();
        uses.extend(self.register_constants().iter().map(|&(_, param, _)| param));
        uses
    }

    fn resources(&self) -> Vec<String> {
        let mut out = Vec::new();
        if !self.shader_code.loads.is_empty() {
            let words = self
                .shader_code
                .data
                .iter()
                .map(|w| format!("0x{w:08x}u"))
                .collect::<Vec<_>>()
                .join(", ");
            let start = self.shader_code.start * 4;
            let len = self.shader_code.data.len();
            out.push(format!(
                "static const uint bx_code_data[{len}] = {{ {words} }};"
            ));
            out.push(format!(
                "uint bx_code_word(uint at) {{ uint index = (at - {start}u) >> 2; if (index >= {len}u || (at & 3u) != 0u) return 0u; return bx_code_data[index]; }}"
            ));
        }
        if let Some(layout) = &self.root {
            let mut constants = self.root_constants.clone();
            constants.extend(self.register_constants().iter().map(|&(_, param, _)| param));
            for &param in &constants {
                let p = &layout.parameters[param];
                let members: Vec<String> = (0..p.values)
                    .map(|w| format!("uint rootc{param}_{w};"))
                    .collect();
                out.push(format!(
                    "cbuffer ROOTC{param} : register(b{}, space{}) {{ {} }};",
                    p.register,
                    p.space,
                    members.join(" ")
                ));
            }
            for &param in &self.root_buffers {
                let p = &layout.parameters[param];
                match p.kind {
                    RootKind::Cbv => {
                        out.push(format!(
                            "cbuffer ROOTCB{param} : register(b{}, space{}) {{ uint4 rootcb{param}[4096]; }};",
                            p.register, p.space
                        ));
                        out.push(format!(
                            "uint rootcb{param}_word(uint w) {{ return rootcb{param}[w >> 2][w & 3]; }}"
                        ));
                    }
                    RootKind::Uav => out.push(format!(
                        "RWByteAddressBuffer rootbuf{param} : register(u{}, space{});",
                        p.register, p.space
                    )),
                    _ => out.push(format!(
                        "ByteAddressBuffer rootbuf{param} : register(t{}, space{});",
                        p.register, p.space
                    )),
                }
            }
        }
        for &(table, entry) in &self.cbs {
            let n = res_suffix(table, entry);
            let space = 100 + table;
            out.push(format!(
                "cbuffer CB{n} : register(b{entry}, space{space}) {{ uint4 cb{n}[4096]; }};"
            ));
            out.push(format!(
                "uint cb{n}_word(uint w) {{ return cb{n}[w >> 2][w & 3]; }}"
            ));
        }
        let slots = self.format_slots();
        if !self.typed_buffers.is_empty() {
            out.push(format!(
                "cbuffer BXFMT : register(b0, space{FORMAT_SPACE}) {{ uint4 bx_fmt[{}]; }};",
                FORMAT_SLOTS / 4
            ));
        }
        for &(table, entry) in &self.typed_load_buffers {
            let n = res_suffix(table, entry);
            let k = slots.iter().position(|&s| s == (table, entry)).unwrap_or(0);
            out.extend(typed_load_helpers(&n, k));
        }
        for &(table, entry) in &self.textures {
            let n = res_suffix(table, entry);
            let space = 100 + table;
            let kind = texture_kind(*self.texture_dims.get(&(table, entry)).unwrap_or(&1));
            out.push(format!(
                "{kind}<float4> tex{n} : register(t{entry}, space{space});"
            ));
        }
        for &(table, dim) in &self.texture_arrays {
            let (kind, tag, base_space) =
                texture_array_kind(dim).expect("texture array dimension validated at the read");
            let space = base_space + table;
            out.push(format!(
                "{kind}<float4> texarr{table}_{tag}[] : register(t0, space{space});"
            ));
        }
        let mut sliced: BTreeSet<u32> = self.texture_arrays.iter().map(|&(t, _)| t).collect();
        sliced.extend(self.buffer_arrays.iter().copied());
        for t in sliced {
            out.extend(array_helpers(t, self.buffer_arrays.contains(&t)));
        }
        for &(table, entry) in &self.uav_buffers {
            let n = res_suffix(table, entry);
            let space = 100 + table;
            out.push(format!(
                "RWByteAddressBuffer uavbuf{n} : register(u{entry}, space{space});"
            ));
        }
        for &(table, entry) in &self.typed_store_buffers {
            let n = res_suffix(table, entry);
            let k = slots.iter().position(|&s| s == (table, entry)).unwrap_or(0);
            out.extend(typed_store_helpers(&n, k));
        }
        for &(table, entry) in &self.uav_textures {
            let n = res_suffix(table, entry);
            let space = 100 + table;
            let kind = match self.uav_texture_dims.get(&(table, entry)) {
                Some(0) => "RWTexture1D",
                Some(2) => "RWTexture3D",
                Some(4) => "RWTexture1DArray",
                Some(5) => "RWTexture2DArray",
                _ => "RWTexture2D",
            };
            out.push(format!(
                "{kind}<float4> uavtex{n} : register(u{entry}, space{space});"
            ));
        }
        if self.uses_bfe {
            // Bit-field extract: offset = s[4:0], width = s[22:16]; a width of 0 gives 0, and
            // one reaching past bit 31 takes what is there.
            out.push(
                "uint bx_bfe_u(uint v, uint s) { uint o = s & 31u; uint w = (s >> 16) & 127u; \
if (w == 0u) return 0u; uint r = v >> o; return (w >= 32u - o) ? r : (r & ((1u << w) - 1u)); }"
                    .into(),
            );
            out.push(
                "uint bx_bfe_i(uint v, uint s) { uint o = s & 31u; uint w = (s >> 16) & 127u; \
if (w == 0u) return 0u; if (w >= 32u - o) return (uint)((int)v >> o); \
uint k = 32u - w; return (uint)((int)((v >> o) << k) >> k); }"
                    .into(),
            );
        }
        if self.uses_perm {
            // v_perm_b32 (RDNA 2 ISA): each byte of S2 selects a byte of {S0, S1} (S1 is bytes
            // 0-3, S0 bytes 4-7); 8-11 replicate the top bit of bytes 1, 3, 5 or 7; 12 gives 0x00
            // and 13 and up 0xff.
            out.push(
                "uint bx_perm_byte(uint s0, uint s1, uint b) { if (b < 4u) return (s1 >> (b * 8u)) & 0xffu; \
if (b < 8u) return (s0 >> ((b - 4u) * 8u)) & 0xffu; \
if (b < 12u) return (((b < 10u ? s1 : s0) >> (((b - 8u) & 1u) * 16u + 15u)) & 1u) * 0xffu; \
return (b == 12u) ? 0u : 0xffu; }"
                    .into(),
            );
            out.push(
                "uint bx_perm(uint s0, uint s1, uint sel) { return bx_perm_byte(s0, s1, sel & 0xffu) \
| (bx_perm_byte(s0, s1, (sel >> 8) & 0xffu) << 8) | (bx_perm_byte(s0, s1, (sel >> 16) & 0xffu) << 16) \
| (bx_perm_byte(s0, s1, sel >> 24) << 24); }"
                    .into(),
            );
        }
        if self.uses_lds {
            // 28 KiB LDS leaves headroom under Apple Silicon's 32 KiB threadgroup memory limit
            // when paired with wave64 scratchpad memory.
            // A mesh shader's groupshared memory is limited to 28 KiB with everything else it
            // declares, so it gets 16 KiB.
            let words = if self.stage == Stage::Mesh {
                4096
            } else {
                7168
            };
            out.push(format!("groupshared uint bx_lds[{words}];"));
        }
        if self.uses_wave64 {
            let threads = self.group_threads();
            let waves = threads.div_ceil(64);
            let mask_words = 2 * waves;
            out.push(format!("groupshared uint bx_w64_data[{threads}];"));
            out.push(format!("groupshared uint bx_w64_m[{mask_words}];"));
            out.push(
                "uint2 bx_ballot64(bool m, uint gi) { uint w = gi >> 6; uint l = gi & 63u; \
if (l == 0u) { bx_w64_m[w * 2u] = 0u; bx_w64_m[w * 2u + 1u] = 0u; } \
GroupMemoryBarrierWithGroupSync(); \
if (m) InterlockedOr(bx_w64_m[w * 2u + (l >> 5)], 1u << (l & 31u)); \
GroupMemoryBarrierWithGroupSync(); \
return uint2(bx_w64_m[w * 2u], bx_w64_m[w * 2u + 1u]); }"
                    .into(),
            );
            out.push(
                "bool bx_any64(bool m, uint gi) { uint2 b = bx_ballot64(m, gi); return (b.x | b.y) != 0u; }"
                    .into(),
            );
            out.push(format!(
                "uint bx_readlane64(uint val, uint lane_idx, uint gi) {{ bx_w64_data[gi] = val; \
GroupMemoryBarrierWithGroupSync(); \
uint dst = (gi & ~63u) | (lane_idx & 63u); \
uint r = (dst < {threads}u) ? bx_w64_data[dst] : 0u; \
GroupMemoryBarrierWithGroupSync(); return r; }}"
            ));
            out.push(
                "uint bx_readfirstlane64(uint val, bool active, uint gi) { uint2 b = bx_ballot64(active, gi); \
uint fl = (b.x != 0u) ? firstbitlow(b.x) : ((b.y != 0u) ? (32u + firstbitlow(b.y)) : 0u); \
return bx_readlane64(val, fl, gi); }"
                    .into(),
            );
        }
        if self.structured && self.multi_wave() {
            out.push("groupshared uint bx_blk_min;".into());
            out.push(
                "uint bx_group_min(uint v, uint gi) { if (gi == 0u) bx_blk_min = 0xffffffffu; \
GroupMemoryBarrierWithGroupSync(); InterlockedMin(bx_blk_min, v); \
GroupMemoryBarrierWithGroupSync(); return bx_blk_min; }"
                    .into(),
            );
        }
        if self.uses_class {
            // v_cmp_class_f32: bit c of the mask tests class c of the value (0 signaling NaN,
            // 1 quiet NaN, 2 -inf, 3 -normal, 4 -denormal, 5 -0, 6 +0, 7 +denormal, 8 +normal,
            // 9 +inf).
            out.push(
                "bool bx_class(float x, uint m) { uint u = asuint(x); bool n = (u >> 31) != 0u; uint e = (u >> 23) & 0xffu; \
uint f = u & 0x7fffffu; uint c = e == 0xffu ? (f != 0u ? ((f & 0x400000u) != 0u ? 1u : 0u) : (n ? 2u : 9u)) \
: (e == 0u ? (f == 0u ? (n ? 5u : 6u) : (n ? 4u : 7u)) : (n ? 3u : 8u)); return ((m >> c) & 1u) != 0u; }"
                    .into(),
            );
        }
        for &(table, entry) in &self.samplers {
            let space = 200 + table;
            out.push(format!(
                "SamplerState smp_table{table}_{entry} : register(s{entry}, space{space});"
            ));
        }
        for &reg in &self.inline_samplers {
            out.push(format!(
                "SamplerState smp_inline{reg} : register(s{reg}, space{INLINE_SAMPLER_SPACE});"
            ));
        }
        if self.uses_class_f16 {
            out.push(
                "bool bx_class_f16(uint u, uint m) { uint h = u & 0xffffu; bool n = (h >> 15) != 0u; uint e = (h >> 10) & 0x1fu; \
uint f = h & 0x3ffu; uint c = e == 0x1fu ? (f != 0u ? ((f & 0x200u) != 0u ? 1u : 0u) : (n ? 2u : 9u)) \
: (e == 0u ? (f == 0u ? (n ? 5u : 6u) : (n ? 4u : 7u)) : (n ? 3u : 8u)); return ((m >> c) & 1u) != 0u; }"
                    .into(),
            );
        }
        if self.heap_loads != 0 {
            out.push(format!(
                "cbuffer BXHEAP : register(b0, space{HEAP_COUNT_SPACE}) {{ uint2 bx_heap_count; }};"
            ));
            out.push(
                "bool bx_quad_any(bool e) { uint a = e ? 1u : 0u; \
return (a | QuadReadAcrossX(a) | QuadReadAcrossY(a) | QuadReadAcrossDiagonal(a)) != 0u; }"
                    .into(),
            );
        }
        if !self.textures.is_empty() || !self.texture_arrays.is_empty() || self.heap_loads != 0 {
            // `d3d12_xs` widen() only binds one static sampler at s0, space100. Comparison
            // samplers (`_c`) are refused above until an [ABI] update adds a comparison sampler
            // slot (its comparison function is unmeasured and would otherwise be a guess).
            out.push("SamplerState smp0 : register(s0, space100);".into());
        }
        out
    }

    fn regs(&self) -> Vec<String> {
        let mut decl = Vec::new();
        for &n in &self.used_v {
            if n == 0 && self.reads_vertex_id {
                decl.push("uint v0 = vertex_id;".to_string());
            } else if n == 5 && self.reads_entry_v5 {
                decl.push("uint v5 = (bx_gid.x << 7) | (bx_gi & 127u);".to_string());
            } else if self.stage == Stage::Compute && n < 3 && self.reads_gtid[usize::from(n)] {
                let comp = ["x", "y", "z"][usize::from(n)];
                decl.push(format!("uint v{n} = bx_gtid.{comp};"));
            } else if self.fetch_call && n >= 4 && self.fetch_attrs.contains(&((n - 4) / 4)) {
                decl.push(format!(
                    "uint v{n} = asuint(a{}.{});",
                    (n - 4) / 4,
                    ["x", "y", "z", "w"][usize::from((n - 4) % 4)]
                ));
            } else {
                decl.push(format!("uint v{n} = 0;"));
            }
        }
        decl.extend((0..self.heap_loads).map(|slot| format!("uint bx_heap_index{slot} = 0;")));
        let constants = self.register_constants();
        let gid_base = self.group_id_base();
        decl.extend(self.used_s.iter().map(|n| {
            if *n == 3 && self.reads_entry_s3 {
                "uint s3 = (bx_gi >> 6) << 24;".to_string()
            } else if let Some(base) = gid_base
                && (*n >= base && *n < base + 3)
                && self.reads_gid[usize::from(*n - base)]
            {
                let comp = ["x", "y", "z"][usize::from(*n - base)];
                format!("uint s{n} = bx_gid.{comp};")
            } else if let Some((_, param, word)) = constants.iter().find(|(reg, _, _)| reg == n) {
                format!("uint s{n} = rootc{param}_{word};")
            } else {
                format!("uint s{n} = 0;")
            }
        }));
        for &(n, count) in &self.tmps {
            decl.extend((0..count).map(|i| format!("uint t{n}_{i} = 0;")));
        }
        if self.structured {
            decl.push("bool exec = true;".into());
            decl.push("bool vcc = false;".into());
            decl.push("bool scc = false;".into());
            decl.extend(
                self.mask_decls
                    .iter()
                    .map(|n| format!("bool m{n} = false;")),
            );
        }
        if self.structured || self.stage == Stage::Mesh {
            decl.extend(
                self.hoisted
                    .iter()
                    .map(|n| format!("float4 {n} = float4(0.0f, 0.0f, 0.0f, 0.0f);")),
            );
        }
        if self.stage == Stage::Mesh {
            decl.push("uint bx_m0 = 0u;".into());
            decl.push("uint bx_ms_prim = 0x80000000u;".into());
            decl.push("bool bx_ms_has_prim = false;".into());
        }
        decl.into_iter().map(|d| format!("    {d}")).collect()
    }
}

fn texture_kind(dim: u8) -> &'static str {
    match dim {
        0 => "Texture1D",
        2 => "Texture3D",
        4 => "Texture1DArray",
        5 => "Texture2DArray",
        _ => "Texture2D",
    }
}

/// HLSL for a translated pair, and the host pipeline description the shim needs.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Translation {
    pub vs_hlsl: String,
    pub ps_hlsl: String,
    /// The `.il` text: FETCH, ATTR, USE CB and USE TEX lines.
    pub layout: String,
}

pub fn build_vs(t: &Translator) -> Result<(String, Vec<String>), Unsupported> {
    let mut ins: Vec<String> = t
        .fetch_attrs
        .iter()
        .map(|k| format!("float4 a{k} : ATTR{k}"))
        .collect();
    for e in &t.inputs {
        let ty = match (e.float, e.components) {
            (true, 1) => "float".to_string(),
            (false, 1) => "uint".to_string(),
            (true, n) => format!("float{n}"),
            (false, n) => format!("uint{n}"),
        };
        ins.push(format!("{ty} in{} : ATTR{}", e.semantic, e.semantic));
    }
    if t.reads_vertex_id {
        ins.push("uint vertex_id : SV_VertexID".to_string());
    }
    let params: Vec<String> = t
        .exports
        .keys()
        .filter(|k| k.starts_with("param"))
        .cloned()
        .collect();
    let mut params = params;
    params.sort();
    let mut outs = vec!["float4 pos : SV_Position".to_string()];
    outs.extend(
        params
            .iter()
            .map(|p| format!("float4 {p} : PARAM{}", &p[5..])),
    );
    let mut src = t.resources();
    src.push(format!("struct VSOut {{ {}; }};", outs.join("; ")));
    src.push(format!("VSOut main({}) {{", ins.join(", ")));
    src.extend(t.regs());
    src.extend(t.lines.iter().cloned());
    src.push("    VSOut o;".into());
    let Some(pos) = t.exports.get("pos0") else {
        return refuse("VS exports no position");
    };
    src.push(format!("    o.pos = float4({});", pos.join(", ")));
    for p in &params {
        src.push(format!("    o.{p} = float4({});", t.exports[p].join(", ")));
    }
    src.push("    return o;\n}".into());
    Ok((src.join("\n") + "\n", params))
}

pub fn build_ps(t: &Translator, vs_params: &[String]) -> Result<String, Unsupported> {
    for a in &t.attrs {
        if !vs_params.contains(&format!("param{a}")) {
            return refuse(format!("PS reads attr{a} that the VS does not export"));
        }
    }
    let mut ins = vec!["float4 pos : SV_Position".to_string()];
    ins.extend(
        vs_params
            .iter()
            .map(|p| format!("float4 attr{} : PARAM{}", &p[5..], &p[5..])),
    );
    // Color export `mrtN` writes SV_TargetN; `mrtz` x writes SV_Depth; `null` writes nothing.
    let targets: Vec<(u32, &Vec<String>)> = (0..8u32)
        .filter_map(|n| t.exports.get(&format!("mrt{n}")).map(|e| (n, e)))
        .collect();
    let depth = t.exports.get("mrtz");
    let mut src = t.resources();
    if depth.is_none() && targets.len() == 1 && targets[0].0 == 0 {
        src.push(format!("float4 main({}) : SV_Target0 {{", ins.join(", ")));
        src.extend(t.regs());
        src.extend(t.lines.iter().cloned());
        src.push(format!(
            "    return float4({});\n}}",
            targets[0].1.join(", ")
        ));
        return Ok(src.join("\n") + "\n");
    }
    for (n, _) in &targets {
        ins.push(format!("out float4 bx_o{n} : SV_Target{n}"));
    }
    if depth.is_some() {
        ins.push("out float bx_depth : SV_Depth".to_string());
    }
    src.push(format!("void main({}) {{", ins.join(", ")));
    src.extend(t.regs());
    src.extend(t.lines.iter().cloned());
    for (n, e) in &targets {
        src.push(format!("    bx_o{n} = float4({});", e.join(", ")));
    }
    if let Some(z) = depth {
        src.push(format!("    bx_depth = {};", z[0]));
    }
    src.push("}".into());
    Ok(src.join("\n") + "\n")
}

fn share_graphics_format_slots(
    first: &mut Translator,
    pixel: &mut Translator,
) -> Result<(), Unsupported> {
    // The two stages share the pipeline's format codes: one slot per typed buffer of either.
    let slots: Vec<(u32, u32)> = first
        .typed_buffers
        .union(&pixel.typed_buffers)
        .copied()
        .collect();
    if slots.len() > FORMAT_SLOTS {
        return refuse(format!(
            "more than {FORMAT_SLOTS} typed buffers in one pipeline"
        ));
    }
    first.format_slots = slots.clone();
    pixel.format_slots = slots;
    Ok(())
}

fn write_format_uses(layout: &mut String, slots: &[(u32, u32)]) {
    // Format-code slot k is the k-th USE FMT line.
    for &(table, entry) in slots {
        layout.push_str(&format!("USE FMT {table} {entry}\n"));
    }
}

/// Translates a VS/PS pair of decoded instructions.
pub fn translate_pair(vs: &[Inst], ps: &[Inst]) -> Result<Translation, Unsupported> {
    translate_pair_rooted(vs, ps, None)
}

/// Translates a VS/PS pair of decoded instructions, given the layout of the pipeline's root
/// signature when the caller knows it. Without one, every root parameter is taken for a table.
pub fn translate_pair_rooted(
    vs: &[Inst],
    ps: &[Inst],
    root: Option<&RootLayout>,
) -> Result<Translation, Unsupported> {
    translate_pair_with_code(
        vs,
        ps,
        root,
        crate::shader_code::ShaderCode::default(),
        crate::shader_code::ShaderCode::default(),
    )
}

pub(crate) fn translate_pair_with_code(
    vs: &[Inst],
    ps: &[Inst],
    root: Option<&RootLayout>,
    vs_code: crate::shader_code::ShaderCode,
    ps_code: crate::shader_code::ShaderCode,
) -> Result<Translation, Unsupported> {
    let translator = |stage| match root {
        Some(layout) => Translator::with_root(stage, layout.clone()),
        None => Translator::new(stage),
    };
    let mut vt = translator(Stage::Vertex);
    let mut pt = translator(Stage::Pixel);
    vt.shader_code = vs_code;
    pt.shader_code = ps_code;
    vt.run(vs)?;
    pt.run(ps)?;
    share_graphics_format_slots(&mut vt, &mut pt)?;
    let (vs_hlsl, params) = build_vs(&vt)?;
    let ps_hlsl = build_ps(&pt, &params)?;
    let mut layout = String::new();
    if vt.fetch_call {
        let count = vt.fetch_attrs.iter().max().map_or(0, |m| m + 1);
        layout.push_str(&format!("FETCH {count}\n"));
    }
    for e in &vt.inputs {
        layout.push_str(&format!(
            "ATTR {} {} {} {}\n",
            e.semantic,
            dxgi(e.format),
            e.slot,
            e.offset
        ));
    }
    // `USE CB <entry>` / `USE TEX <entry>` for root parameter 0 (the prototype's lines); other
    // root parameters add the parameter first: `USE CB <root parameter> <entry>`.
    let use_line = |kind: &str, (table, entry): (u32, u32)| {
        if table == 0 {
            format!("USE {kind} {entry}\n")
        } else {
            format!("USE {kind} {table} {entry}\n")
        }
    };
    for &cb in vt.cbs.union(&pt.cbs) {
        layout.push_str(&use_line("CB", cb));
    }
    for &tex in vt.textures.union(&pt.textures) {
        layout.push_str(&use_line("TEX", tex));
    }
    for &(table, entry) in vt.samplers.union(&pt.samplers) {
        layout.push_str(&format!("USE SMP {table} {entry}\n"));
    }
    layout.push_str(&inline_sampler_lines(&[&vt, &pt]));
    for &(table, dim) in vt.texture_arrays.union(&pt.texture_arrays) {
        layout.push_str(&format!("USE TEXARR {table} {dim}\n"));
    }
    for table in vt.buffer_arrays.union(&pt.buffer_arrays) {
        layout.push_str(&format!("USE BUFARR {table}\n"));
    }
    write_format_uses(&mut layout, &vt.format_slots);
    // Root descriptors and constants a stage reads, declared at the title's own registers.
    for param in vt.root_uses().union(&pt.root_uses()) {
        layout.push_str(&format!("USE ROOT {param}\n"));
    }
    if vt.heap_loads != 0 || pt.heap_loads != 0 {
        layout.push_str("USE HEAPS\n");
    }
    Ok(Translation {
        vs_hlsl,
        ps_hlsl,
        layout,
    })
}

/// HLSL for a translated mesh + pixel pipeline, and the host layout description the shim needs.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct MeshTranslation {
    pub ms_hlsl: String,
    pub ps_hlsl: String,
    /// `USE CB`, `USE TEX`, `USE SMP`, `USE UAVBUF`, `USE UAVTEX` and `USE ROOT` lines.
    pub layout: String,
}

/// The most output bytes of one D3D12 mesh shader group (vertex and primitive outputs).
const MESH_OUTPUT_BYTES: u32 = 32 * 1024;

/// The HLSL mesh shader for a translated console mesh shader, and the `paramN` outputs it
/// passes to the pixel shader (as `build_vs`).
///
/// The console code runs as before; each thread keeps the vertex and primitive it exported.
/// After the group has run, the counts the code sent (`bx_ms_alloc`) go to
/// `SetMeshOutputCounts`, in uniform control flow, and thread i writes vertex i and primitive
/// i. A null primitive, or one with an index past the vertex count, becomes a degenerate
/// triangle.
pub fn build_ms(t: &Translator) -> Result<(String, Vec<String>), Unsupported> {
    build_ms_for_attrs(t, None)
}

fn build_ms_for_attrs(
    t: &Translator,
    attrs: Option<&BTreeSet<u32>>,
) -> Result<(String, Vec<String>), Unsupported> {
    let [nx, ny, nz] = t.numthreads;
    if nx == 0 || ny == 0 || nz == 0 {
        return refuse("mesh shader [numthreads] has a zero dimension");
    }
    let threads = t.group_threads();
    if threads > 128 {
        return refuse(format!(
            "mesh shader group of {threads} threads (D3D12 allows 128)"
        ));
    }
    let (mv, mp) = (t.ms_max_vertices, t.ms_max_primitives);
    if mv == 0 || mp == 0 || mv > 256 || mp > 256 {
        return refuse(format!(
            "mesh shader output of {mv} vertices and {mp} primitives"
        ));
    }
    if mv > threads || mp > threads {
        // Thread i exports vertex i and primitive i: more outputs than threads cannot be
        // written by this model.
        return refuse(format!(
            "mesh shader outputs {mv} vertices and {mp} primitives from {threads} threads"
        ));
    }
    if !t.sends_alloc {
        return refuse("mesh shader sends no output allocation (s_sendmsg 9)");
    }
    let Some(pos) = t.exports.get("pos0") else {
        return refuse("MS exports no position");
    };
    if !t.exports.contains_key("prim") {
        return refuse("MS exports no primitive");
    }
    let mut params: Vec<String> = t
        .exports
        .keys()
        .filter(|k| k.starts_with("param"))
        .cloned()
        .collect();
    if let Some(attrs) = attrs {
        params.retain(|p| p[5..].parse::<u32>().is_ok_and(|n| attrs.contains(&n)));
    }
    params.sort();
    let bytes =
        mv * 16 * (1 + params.len() as u32 + u32::from(t.exports.contains_key("pos1"))) + mp * 12;
    if bytes > MESH_OUTPUT_BYTES {
        return refuse(format!(
            "mesh shader outputs {bytes} bytes (D3D12 allows {MESH_OUTPUT_BYTES})"
        ));
    }
    let mut outs = vec!["float4 pos : SV_Position".to_string()];
    let clip = t.exports.get("pos1").zip(t.ms_clip_distances);
    if let Some((_, count)) = clip {
        let ty = ["float", "float2", "float3", "float4"][(count - 1) as usize];
        outs.push(format!("{ty} clip : SV_ClipDistance0"));
    }
    outs.extend(
        params
            .iter()
            .map(|p| format!("float4 {p} : PARAM{}", &p[5..])),
    );
    let mut src = t.resources();
    src.push("groupshared uint bx_ms_alloc;".into());
    src.push(format!("struct MSOut {{ {}; }};", outs.join("; ")));
    src.push("[outputtopology(\"triangle\")]".into());
    src.push(format!("[numthreads({nx}, {ny}, {nz})]"));
    src.push(format!(
        "void main(uint bx_gi : SV_GroupIndex, uint3 bx_gid : SV_GroupID, out vertices MSOut bx_verts[{mv}], out indices uint3 bx_tris[{mp}]) {{"
    ));
    src.extend(t.regs());
    src.push("    if (bx_gi == 0u) { bx_ms_alloc = 0u; }".into());
    src.push("    GroupMemoryBarrierWithGroupSync();".into());
    src.extend(t.lines.iter().cloned());
    src.push("    GroupMemoryBarrierWithGroupSync();".into());
    // GS_ALLOC_REQ: vertices in m0 bits 11:0, primitives from bit 12.
    src.push(format!(
        "    uint bx_nv = min(bx_ms_alloc & 0xfffu, {mv}u);"
    ));
    src.push(format!(
        "    uint bx_np = min((bx_ms_alloc >> 12) & 0xfffu, {mp}u);"
    ));
    src.push("    SetMeshOutputCounts(bx_nv, bx_np);".into());
    src.push("    if (bx_gi < bx_nv) {".into());
    src.push(format!(
        "        bx_verts[bx_gi].pos = float4({});",
        pos.join(", ")
    ));
    if let Some((values, count)) = clip {
        let ty = ["float", "float2", "float3", "float4"][(count - 1) as usize];
        src.push(format!(
            "        bx_verts[bx_gi].clip = {ty}({});",
            values[..count as usize].join(", ")
        ));
    }
    for p in &params {
        src.push(format!(
            "        bx_verts[bx_gi].{p} = float4({});",
            t.exports[p].join(", ")
        ));
    }
    src.push("    }".into());
    src.push("    if (bx_gi < bx_np) {".into());
    src.push(
        "        uint3 bx_idx = uint3(bx_ms_prim & 0x1ffu, (bx_ms_prim >> 10) & 0x1ffu, (bx_ms_prim >> 20) & 0x1ffu);"
            .into(),
    );
    src.push(
        "        bool bx_null = !bx_ms_has_prim || (bx_ms_prim >> 31) != 0u || any(bx_idx >= bx_nv);"
            .into(),
    );
    src.push("        bx_tris[bx_gi] = bx_null ? uint3(0u, 0u, 0u) : bx_idx;".into());
    src.push("    }".into());
    src.push("}".into());
    Ok((src.join("\n") + "\n", params))
}

/// `USE ISMP <register>` for each inline-sampler bank entry the stages sample through, and
/// `SMP0 <reason>` for each reason a sample used the fallback sampler instead (#750).
fn inline_sampler_lines(stages: &[&Translator]) -> String {
    let regs: BTreeSet<u32> = stages
        .iter()
        .flat_map(|t| t.inline_samplers.iter().copied())
        .collect();
    let reasons: BTreeSet<&String> = stages.iter().flat_map(|t| t.smp0_reasons.iter()).collect();
    let mut lines = String::new();
    for reg in regs {
        lines.push_str(&format!("USE ISMP {reg}\n"));
    }
    for why in reasons {
        lines.push_str(&format!("SMP0 {why}\n"));
    }
    lines
}

/// The host layout lines of a translation's stages: `USE CB`, `USE TEX`, `USE SMP`, `USE TEXARR`,
/// `USE UAVBUF`, `USE UAVTEX`, `USE ROOT`.
fn use_lines(stages: &[&Translator]) -> String {
    let use_line = |kind: &str, (table, entry): (u32, u32)| {
        if table == 0 {
            format!("USE {kind} {entry}\n")
        } else {
            format!("USE {kind} {table} {entry}\n")
        }
    };
    let union = |f: fn(&Translator) -> &BTreeSet<(u32, u32)>| -> BTreeSet<(u32, u32)> {
        stages.iter().flat_map(|t| f(t).iter().copied()).collect()
    };
    let mut layout = String::new();
    for cb in union(|t| &t.cbs) {
        layout.push_str(&use_line("CB", cb));
    }
    for tex in union(|t| &t.textures) {
        layout.push_str(&use_line("TEX", tex));
    }
    for (table, entry) in union(|t| &t.samplers) {
        layout.push_str(&format!("USE SMP {table} {entry}\n"));
    }
    layout.push_str(&inline_sampler_lines(stages));
    let arrays: BTreeSet<(u32, u8)> = stages
        .iter()
        .flat_map(|t| t.texture_arrays.iter().copied())
        .collect();
    for (table, dim) in arrays {
        layout.push_str(&format!("USE TEXARR {table} {dim}\n"));
    }
    let buffer_arrays: BTreeSet<u32> = stages
        .iter()
        .flat_map(|t| t.buffer_arrays.iter().copied())
        .collect();
    for table in buffer_arrays {
        layout.push_str(&format!("USE BUFARR {table}\n"));
    }
    for ub in union(|t| &t.uav_buffers) {
        layout.push_str(&use_line("UAVBUF", ub));
    }
    for ut in union(|t| &t.uav_textures) {
        layout.push_str(&use_line("UAVTEX", ut));
    }
    let roots: BTreeSet<usize> = stages.iter().flat_map(|t| t.root_uses()).collect();
    for param in roots {
        layout.push_str(&format!("USE ROOT {param}\n"));
    }
    if stages.iter().any(|t| t.heap_loads != 0) {
        layout.push_str("USE HEAPS\n");
    }
    layout
}

/// Translates a console mesh shader and pixel shader of decoded instructions. `numthreads`,
/// `max_vertices` and `max_primitives` come from the mesh shader's `PSV0` part.
/// `ps` None: a pipeline with no pixel shader (a depth-only pass); `ps_hlsl` is then empty.
pub fn translate_mesh_pair_rooted(
    ms: &[Inst],
    ps: Option<&[Inst]>,
    numthreads: [u32; 3],
    max_vertices: u32,
    max_primitives: u32,
    root: Option<&RootLayout>,
) -> Result<MeshTranslation, Unsupported> {
    let mut mt = Translator::with_mesh(numthreads, max_vertices, max_primitives, root.cloned());
    mt.run(ms)?;
    finish_mesh_pair(&mut mt, ps, crate::shader_code::ShaderCode::default(), root)
}

pub(crate) fn finish_mesh_pair(
    mt: &mut Translator,
    ps: Option<&[Inst]>,
    ps_code: crate::shader_code::ShaderCode,
    root: Option<&RootLayout>,
) -> Result<MeshTranslation, Unsupported> {
    let Some(ps) = ps else {
        let (ms_hlsl, _) = build_ms_for_attrs(mt, Some(&BTreeSet::new()))?;
        let mut layout = use_lines(&[mt]);
        write_format_uses(&mut layout, &mt.format_slots());
        return Ok(MeshTranslation {
            ms_hlsl,
            ps_hlsl: String::new(),
            layout,
        });
    };
    let mut pt = match root {
        Some(layout) => Translator::with_root(Stage::Pixel, layout.clone()),
        None => Translator::new(Stage::Pixel),
    };
    pt.shader_code = ps_code;
    pt.run(ps)?;
    share_graphics_format_slots(mt, &mut pt)?;
    let (ms_hlsl, params) = build_ms_for_attrs(mt, Some(&pt.attrs))?;
    let ps_hlsl = build_ps(&pt, &params)?;
    let mut layout = use_lines(&[mt, &pt]);
    write_format_uses(&mut layout, &mt.format_slots);
    Ok(MeshTranslation {
        ms_hlsl,
        ps_hlsl,
        layout,
    })
}

/// HLSL for a translated compute shader, and the host layout description the shim needs.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ComputeTranslation {
    pub cs_hlsl: String,
    /// `USE CB`, `USE TEX`, `USE UAVBUF`, `USE UAVTEX`, `USE ROOT` lines.
    pub layout: String,
    pub numthreads: [u32; 3],
}

pub fn build_cs(t: &Translator) -> Result<String, Unsupported> {
    let [nx, ny, nz] = t.numthreads;
    if nx == 0 || ny == 0 || nz == 0 {
        return refuse("compute shader [numthreads] has a zero dimension");
    }
    let mut ins = Vec::new();
    if t.reads_gid.iter().any(|&b| b) {
        ins.push("uint3 bx_gid : SV_GroupID".to_string());
    }
    if t.reads_gtid.iter().any(|&b| b) {
        ins.push("uint3 bx_gtid : SV_GroupThreadID".to_string());
    }
    if t.uses_gi {
        ins.push("uint bx_gi : SV_GroupIndex".to_string());
    }
    let mut src = t.resources();
    src.push(format!("[numthreads({nx}, {ny}, {nz})]"));
    src.push(format!("void main({}) {{", ins.join(", ")));
    src.extend(t.regs());
    src.extend(t.lines.iter().cloned());
    src.push("}".into());
    Ok(src.join("\n") + "\n")
}

/// Translates decoded compute instructions, given `[numthreads]` and an optional root layout.
pub fn translate_compute_rooted(
    cs: &[Inst],
    numthreads: [u32; 3],
    root: Option<&RootLayout>,
) -> Result<ComputeTranslation, Unsupported> {
    translate_compute_with_code(
        cs,
        numthreads,
        root,
        crate::shader_code::ShaderCode::default(),
    )
}

pub(crate) fn translate_compute_with_code(
    cs: &[Inst],
    numthreads: [u32; 3],
    root: Option<&RootLayout>,
    code: crate::shader_code::ShaderCode,
) -> Result<ComputeTranslation, Unsupported> {
    let mut ct = Translator::with_compute(numthreads, root.cloned());
    ct.shader_code = code;
    ct.run(cs)?;
    let cs_hlsl = build_cs(&ct)?;
    let use_line = |kind: &str, (table, entry): (u32, u32)| {
        if table == 0 {
            format!("USE {kind} {entry}\n")
        } else {
            format!("USE {kind} {table} {entry}\n")
        }
    };
    let mut layout = String::new();
    for &cb in &ct.cbs {
        layout.push_str(&use_line("CB", cb));
    }
    for &tex in &ct.textures {
        layout.push_str(&use_line("TEX", tex));
    }
    for &ub in &ct.uav_buffers {
        layout.push_str(&use_line("UAVBUF", ub));
    }
    for &ut in &ct.uav_textures {
        layout.push_str(&use_line("UAVTEX", ut));
    }
    for &(table, dim) in &ct.texture_arrays {
        layout.push_str(&format!("USE TEXARR {table} {dim}\n"));
    }
    for &table in &ct.buffer_arrays {
        layout.push_str(&format!("USE BUFARR {table}\n"));
    }
    for &(table, entry) in &ct.typed_buffers {
        layout.push_str(&format!("USE FMT {table} {entry}\n"));
    }
    layout.push_str(&inline_sampler_lines(&[&ct]));
    for param in ct.root_uses() {
        layout.push_str(&format!("USE ROOT {param}\n"));
    }
    if ct.heap_loads != 0 {
        layout.push_str("USE HEAPS\n");
    }
    Ok(ComputeTranslation {
        cs_hlsl,
        layout,
        numthreads,
    })
}

/// FNV-1a of a blob, as 16 hex digits: the cache key of a shader.
pub fn fnv1a(data: &[u8]) -> String {
    const OFFSET: u64 = 0xcbf2_9ce4_8422_2325;
    const PRIME: u64 = 0x0000_0100_0000_01b3;
    let h = data
        .iter()
        .fold(OFFSET, |h, b| (h ^ u64::from(*b)).wrapping_mul(PRIME));
    format!("{h:016x}")
}

#[cfg(test)]
mod tests {
    #[test]
    fn fnv1a_matches_the_published_test_vectors() {
        // FNV-1a 64-bit reference values (the FNV authors' test suite).
        assert_eq!(super::fnv1a(b""), "cbf29ce484222325");
        assert_eq!(super::fnv1a(b"a"), "af63dc4c8601ec8c");
        assert_eq!(super::fnv1a(b"foobar"), "85944171f73967e8");
    }

    /// Evaluates the unsigned integer HLSL an emitted index expression is made of: literals
    /// (`5u`, `0x55u`), `~`, `*`, `+`, `-`, `<<`, `>>`, `&`, `^`, `|`, `==`, `!=`, `? :` and
    /// parentheses, with HLSL precedence. Comparisons give 1 or 0.
    fn eval_u32(expr: &str) -> u32 {
        fn tokens(e: &str) -> Vec<String> {
            let c: Vec<char> = e.chars().collect();
            let (mut out, mut i) = (Vec::new(), 0);
            while i < c.len() {
                if c[i].is_whitespace() {
                    i += 1;
                } else if c[i].is_ascii_alphanumeric() {
                    let start = i;
                    while i < c.len() && c[i].is_ascii_alphanumeric() {
                        i += 1;
                    }
                    out.push(c[start..i].iter().collect());
                } else if i + 1 < c.len()
                    && ["<<", ">>", "==", "!="]
                        .contains(&c[i..i + 2].iter().collect::<String>().as_str())
                {
                    out.push(c[i..i + 2].iter().collect());
                    i += 2;
                } else {
                    out.push(c[i].to_string());
                    i += 1;
                }
            }
            out
        }
        const OPS: &[&[&str]] = &[
            &["|"],
            &["^"],
            &["&"],
            &["==", "!="],
            &["<<", ">>"],
            &["+", "-"],
            &["*"],
        ];
        fn ternary(t: &[String], i: &mut usize) -> u32 {
            let c = level(t, i, OPS);
            if *i < t.len() && t[*i] == "?" {
                *i += 1;
                let a = ternary(t, i);
                assert_eq!(t[*i], ":");
                *i += 1;
                let b = ternary(t, i);
                return if c != 0 { a } else { b };
            }
            c
        }
        fn level(t: &[String], i: &mut usize, ops: &[&[&str]]) -> u32 {
            let Some((these, tighter)) = ops.split_first() else {
                return unary(t, i);
            };
            let mut v = level(t, i, tighter);
            while *i < t.len() && these.contains(&t[*i].as_str()) {
                let op = t[*i].clone();
                *i += 1;
                let r = level(t, i, tighter);
                v = match op.as_str() {
                    "|" => v | r,
                    "^" => v ^ r,
                    "&" => v & r,
                    "==" => u32::from(v == r),
                    "!=" => u32::from(v != r),
                    "<<" => v << (r & 31),
                    ">>" => v >> (r & 31),
                    "+" => v.wrapping_add(r),
                    "-" => v.wrapping_sub(r),
                    "*" => v.wrapping_mul(r),
                    _ => unreachable!(),
                };
            }
            v
        }
        fn unary(t: &[String], i: &mut usize) -> u32 {
            let tok = t[*i].clone();
            *i += 1;
            match tok.as_str() {
                "~" => !unary(t, i),
                "(" => {
                    let v = ternary(t, i);
                    assert_eq!(t[*i], ")");
                    *i += 1;
                    v
                }
                n => {
                    let n = n.trim_end_matches('u');
                    match n.strip_prefix("0x") {
                        Some(h) => u32::from_str_radix(h, 16).unwrap(),
                        None => n.parse().unwrap(),
                    }
                }
            }
        }
        let t = tokens(expr);
        let mut i = 0;
        let v = ternary(&t, &mut i);
        assert_eq!(i, t.len(), "unparsed tail in {expr}");
        v
    }

    /// The RDNA 2 ISA guide's examples for V_PERMLANE16_B32 and V_PERMLANEX16_B32 (VOP3 887,
    /// 888): with S1 = 0x87654321 and S2 = 0x0fedcba9, permlane16 rotates each row of 16 by one
    /// ("v1.lane[15] <-- v0.lane[0]", "v1.lane[31] <-- v0.lane[16]"), and permlanex16 reads the
    /// same position of the other row of the pair ("lane 15 gets data from lane 16, lane 31 gets
    /// data from lane 0").
    #[test]
    fn permlane_sources_follow_the_isa_examples() {
        let read = |lane: u32, x16: bool| {
            eval_u32(&super::permlane_source(
                &format!("{lane}u"),
                "0x87654321u",
                "0x0fedcba9u",
                x16,
            ))
        };
        for lane in 0..64u32 {
            let rotated = (lane & !15) | ((lane + 1) & 15);
            assert_eq!(read(lane, false), rotated, "permlane16 lane {lane}");
        }
        assert_eq!(read(15, true), 16);
        assert_eq!(read(31, true), 0);
        assert_eq!(read(0, true), 17);
        // Rows 2 and 3 pair the same way: altrow = {row[1], ~row[0]}.
        assert_eq!(read(47, true), 48);
        assert_eq!(read(63, true), 32);
    }

    /// Evaluates the unsigned integer HLSL a lane expression is made of: literals (`5u`,
    /// `0x55u`), `~`, `<<`, `>>`, `&`, `^`, `|` and parentheses, with HLSL precedence.
    fn eval(expr: &str) -> u32 {
        fn tokens(e: &str) -> Vec<String> {
            let mut out = Vec::new();
            let c: Vec<char> = e.chars().collect();
            let mut i = 0;
            while i < c.len() {
                if c[i].is_whitespace() {
                    i += 1;
                } else if c[i].is_ascii_alphanumeric() {
                    let start = i;
                    while i < c.len() && c[i].is_ascii_alphanumeric() {
                        i += 1;
                    }
                    out.push(c[start..i].iter().collect());
                } else if (c[i] == '<' || c[i] == '>') && c.get(i + 1) == Some(&c[i]) {
                    out.push(c[i..i + 2].iter().collect());
                    i += 2;
                } else {
                    out.push(c[i].to_string());
                    i += 1;
                }
            }
            out
        }
        fn level(t: &[String], i: &mut usize, ops: &[&[&str]]) -> u32 {
            let Some((these, tighter)) = ops.split_first() else {
                return unary(t, i);
            };
            let mut v = level(t, i, tighter);
            while *i < t.len() && these.contains(&t[*i].as_str()) {
                let op = t[*i].clone();
                *i += 1;
                let r = level(t, i, tighter);
                v = match op.as_str() {
                    "|" => v | r,
                    "^" => v ^ r,
                    "&" => v & r,
                    "<<" => v << r,
                    ">>" => v >> r,
                    _ => unreachable!(),
                };
            }
            v
        }
        fn unary(t: &[String], i: &mut usize) -> u32 {
            let tok = t[*i].clone();
            *i += 1;
            match tok.as_str() {
                "~" => !unary(t, i),
                "(" => {
                    let v = level(t, i, OPS);
                    assert_eq!(t[*i], ")");
                    *i += 1;
                    v
                }
                n => {
                    let n = n.trim_end_matches('u');
                    match n.strip_prefix("0x") {
                        Some(h) => u32::from_str_radix(h, 16).unwrap(),
                        None => n.parse().unwrap(),
                    }
                }
            }
        }
        const OPS: &[&[&str]] = &[&["|"], &["^"], &["&"], &["<<", ">>"]];
        let t = tokens(expr);
        let mut i = 0;
        let v = level(&t, &mut i, OPS);
        assert_eq!(i, t.len(), "unparsed tail in {expr}");
        v
    }

    /// The lane each of lanes 0..64 reads with swizzle offset `offset`.
    fn swizzle_map(offset: u32) -> Vec<u32> {
        let e = super::swizzle_lane(offset, "L").expect("basic mode");
        (0..64u32)
            .map(|l| eval(&e.replace('L', &format!("{l}u"))))
            .collect()
    }

    /// Expected maps from the RDNA 2 ISA guide, "DS_SWIZZLE_B32 Details": the quad mode's
    /// "if offset[1:0] == 1, then thread0 will grab thread1, thread4 will grab thread5", and the
    /// 32-lane examples SWAPX16, REVERSEX32, BCASTX4 written as (xor, or, and) masks.
    #[test]
    fn ds_swizzle_lanes_follow_the_isa() {
        let enc = |xor: u32, or: u32, and: u32| (xor << 10) | (or << 5) | and;
        // Quad mode, offset[15] = 1. 0x8055: every lane of a quad reads its lane 1.
        let m = swizzle_map(0x8055);
        assert_eq!(&m[0..8], &[1, 1, 1, 1, 5, 5, 5, 5]);
        assert_eq!(m[62], 61);
        // 0x801b: offset[1:0] = 3, [3:2] = 2, [5:4] = 1, [7:6] = 0, a reversal of each quad.
        assert_eq!(&swizzle_map(0x801b)[0..8], &[3, 2, 1, 0, 7, 6, 5, 4]);
        // SWAPX16: xor 0x10, or 0, and 0x1f. Groups of 32: lane 32 reads 48.
        let m = swizzle_map(enc(0x10, 0, 0x1f));
        assert_eq!(
            (m[0], m[15], m[16], m[31], m[32], m[48]),
            (16, 31, 0, 15, 48, 32)
        );
        // REVERSEX32: xor 0x1f.
        let m = swizzle_map(enc(0x1f, 0, 0x1f));
        assert_eq!((m[0], m[31], m[33], m[63]), (31, 0, 62, 32));
        // BCASTX4 of thread 2: xor 0, or 2, and 0x1c.
        let m = swizzle_map(enc(0, 2, 0x1c));
        assert_eq!(&m[0..9], &[2, 2, 2, 2, 6, 6, 6, 6, 10]);
        // FFT (>= 0xe000) and rotate (>= 0xc000) are not translated.
        assert_eq!(super::swizzle_lane(0xe000, "L"), None);
        assert_eq!(super::swizzle_lane(0xc020, "L"), None);
        assert_eq!(super::swizzle_quad_broadcast(0x80aa), Some(2));
        assert_eq!(super::swizzle_quad_broadcast(0x801b), None);
        assert_eq!(super::swizzle_quad_broadcast(0x001f), None);
    }
}
