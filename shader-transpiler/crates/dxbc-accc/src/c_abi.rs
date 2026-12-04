//! C ABI entry points from `abi/include/bx_shader_bridge.h`.
//!
//! `bx_shader_inspect` classifies a blob and fills `bx_shader_inspection_t`
//! without logging or retaining chunk lists. `bx_shader_prepare_for_host`
//! copies `container_size` bytes when the container has a `DXIL` program
//! header, even if an `FSPX` table in the same container is malformed. An
//! empty `DXIL` chunk is `BX_SHADER_ERR_INVALID_BLOB`. It returns
//! `BX_SHADER_ERR_UNSUPPORTED` for ACCC-only input and writes that inspection
//! record to stderr. Other statuses are not logged. RDNA 2 to DXIL translation
//! is not implemented. `bx_shader_free_buffer` releases a buffer returned by
//! prepare.
//!
//! The shim logger `bx_log_emit` (declared in `abi/include/bx_log.h`) is
//! provided by `bx_runtime_veh.dll`. This crate does not link that DLL. A
//! failed stderr write is ignored so it cannot abort the host.

use std::alloc::{Layout, alloc, dealloc};
#[cfg(test)]
use std::cell::RefCell;
use std::io::Write;
use std::panic::{AssertUnwindSafe, catch_unwind};
use std::ptr;

use super::{
    DxbcSummary, ShaderInspection, ShaderKind, ShaderStage, dxil_container_len, inspect_dxbc,
    summarize_dxbc,
};

pub const BX_SHADER_OK: i32 = 0;
pub const BX_SHADER_ERR_INVALID_BLOB: i32 = 1;
pub const BX_SHADER_ERR_UNSUPPORTED: i32 = 2;
pub const BX_SHADER_ERR_TRANSLATE: i32 = 3;
pub const BX_SHADER_ERR_OOM: i32 = 4;

const _: () = {
    assert!(BX_SHADER_OK == 0);
    assert!(BX_SHADER_ERR_INVALID_BLOB == 1);
    assert!(BX_SHADER_ERR_UNSUPPORTED == 2);
    assert!(BX_SHADER_ERR_TRANSLATE == 3);
    assert!(BX_SHADER_ERR_OOM == 4);
};

/// Rust layout of `bx_shader_inspection_t`.
///
/// The frozen header uses C enums, which are 4-byte `int` values on the
/// mingw-w64 and Apple targets this ABI is written for, then six `uint32_t`
/// fields and a 16-byte digest. The struct is 48 bytes with 4-byte alignment.
#[repr(C)]
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct BxShaderInspection {
    pub kind: i32,
    pub stage: i32,
    pub shader_model_major: u32,
    pub shader_model_minor: u32,
    pub container_size: u32,
    pub dxil_chunk_size: u32,
    pub accc_chunk_size: u32,
    pub has_root_signature: u32,
    pub digest_hash: [u8; 16],
}

const _: () = {
    assert!(std::mem::size_of::<BxShaderInspection>() == 48);
    assert!(std::mem::align_of::<BxShaderInspection>() == 4);
    assert!(std::mem::offset_of!(BxShaderInspection, kind) == 0);
    assert!(std::mem::offset_of!(BxShaderInspection, stage) == 4);
    assert!(std::mem::offset_of!(BxShaderInspection, shader_model_major) == 8);
    assert!(std::mem::offset_of!(BxShaderInspection, shader_model_minor) == 12);
    assert!(std::mem::offset_of!(BxShaderInspection, container_size) == 16);
    assert!(std::mem::offset_of!(BxShaderInspection, dxil_chunk_size) == 20);
    assert!(std::mem::offset_of!(BxShaderInspection, accc_chunk_size) == 24);
    assert!(std::mem::offset_of!(BxShaderInspection, has_root_signature) == 28);
    assert!(std::mem::offset_of!(BxShaderInspection, digest_hash) == 32);
};

#[cfg(test)]
thread_local! {
    static SHADER_LOG: RefCell<Vec<String>> = const { RefCell::new(Vec::new()) };
}

#[cfg(test)]
pub(crate) fn clear_shader_log() {
    SHADER_LOG.with(|log| log.borrow_mut().clear());
}

#[cfg(test)]
pub(crate) fn shader_log_lines() -> Vec<String> {
    SHADER_LOG.with(|log| log.borrow().clone())
}

fn emit(line: String) {
    let _ = writeln!(std::io::stderr().lock(), "{line}");
    #[cfg(test)]
    SHADER_LOG.with(|log| log.borrow_mut().push(line));
}

fn kind_name(kind: ShaderKind) -> &'static str {
    match kind {
        ShaderKind::Unknown => "unknown",
        ShaderKind::Dxil => "dxil",
        ShaderKind::LegacyDxbc => "legacy_dxbc",
        ShaderKind::AcccOnly => "accc_only",
        ShaderKind::DualDxilAndAccc => "dual",
    }
}

fn stage_name(stage: ShaderStage) -> &'static str {
    match stage {
        ShaderStage::Unknown => "unknown",
        ShaderStage::Pixel => "pixel",
        ShaderStage::Vertex => "vertex",
        ShaderStage::Geometry => "geometry",
        ShaderStage::Hull => "hull",
        ShaderStage::Domain => "domain",
        ShaderStage::Compute => "compute",
        ShaderStage::Library => "library",
        ShaderStage::Mesh => "mesh",
        ShaderStage::Amplification => "amplification",
    }
}

fn abi_kind(kind: ShaderKind) -> i32 {
    match kind {
        ShaderKind::Unknown => 0,
        ShaderKind::Dxil => 1,
        ShaderKind::LegacyDxbc => 2,
        ShaderKind::AcccOnly => 3,
        ShaderKind::DualDxilAndAccc => 4,
    }
}

fn abi_stage(stage: ShaderStage) -> i32 {
    match stage {
        ShaderStage::Unknown => 0,
        ShaderStage::Pixel => 1,
        ShaderStage::Vertex => 2,
        ShaderStage::Geometry => 3,
        ShaderStage::Hull => 4,
        ShaderStage::Domain => 5,
        ShaderStage::Compute => 6,
        ShaderStage::Library => 7,
        ShaderStage::Mesh => 8,
        ShaderStage::Amplification => 9,
    }
}

fn hex_digest(bytes: &[u8; 16]) -> String {
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut out = String::with_capacity(32);
    for byte in bytes {
        out.push(HEX[usize::from(byte >> 4)] as char);
        out.push(HEX[usize::from(byte & 0x0f)] as char);
    }
    out
}

fn format_inspection(event: &str, status: &str, detail: &str, info: &ShaderInspection) -> String {
    let (fspx, version, sections, rdna_off, rdna_size) = if let Some(fspx) = &info.fspx {
        let sections = if fspx.sections.is_empty() {
            "none".to_string()
        } else {
            fspx.sections
                .iter()
                .map(|section| format!("{}@{}+{}", section.id, section.offset, section.size))
                .collect::<Vec<_>>()
                .join(",")
        };
        let (rdna_off, rdna_size) = match fspx.rdna_code {
            Some(code) => (code.offset.to_string(), code.size.to_string()),
            None => ("none".to_string(), "none".to_string()),
        };
        ("1", fspx.version.to_string(), sections, rdna_off, rdna_size)
    } else {
        (
            "0",
            "none".to_string(),
            "none".to_string(),
            "none".to_string(),
            "none".to_string(),
        )
    };
    format!(
        "bx-shader event={event} status={status} detail={detail} kind={}({}) stage={}({}) sm_major={} sm_minor={} container_size={} dxil_chunk_size={} accc_chunk_size={} has_root_signature={} digest={} fspx={fspx} fspx_version={version} sections={sections} rdna_off={rdna_off} rdna_size={rdna_size}",
        kind_name(info.kind),
        abi_kind(info.kind),
        stage_name(info.stage),
        abi_stage(info.stage),
        info.shader_model_major,
        info.shader_model_minor,
        info.container_size,
        info.dxil_size,
        info.accc_size,
        u32::from(info.has_root_signature),
        hex_digest(&info.digest),
    )
}

fn log_accc_unsupported(info: &ShaderInspection) {
    emit(format_inspection(
        "prepare",
        "unsupported",
        "no_dxil_passthrough",
        info,
    ));
}

fn to_c_inspection(info: &DxbcSummary) -> BxShaderInspection {
    BxShaderInspection {
        kind: abi_kind(info.kind),
        stage: abi_stage(info.stage),
        shader_model_major: u32::from(info.shader_model_major),
        shader_model_minor: u32::from(info.shader_model_minor),
        container_size: info.container_size,
        dxil_chunk_size: info.dxil_size,
        accc_chunk_size: info.accc_size,
        has_root_signature: u32::from(info.has_root_signature),
        digest_hash: info.digest,
    }
}

fn input_bytes<'a>(bytes: *const u8, len: usize) -> Option<&'a [u8]> {
    if len == 0 {
        return Some(&[]);
    }
    if bytes.is_null() {
        return None;
    }
    // SAFETY: The caller of the unsafe entry point guarantees `bytes` is
    // readable for `len` bytes when it is non-null. `len` is non-zero here.
    Some(unsafe { std::slice::from_raw_parts(bytes, len) })
}

fn alloc_copy(src: &[u8]) -> Result<*mut u8, ()> {
    if src.is_empty() {
        return Err(());
    }
    let layout = Layout::from_size_align(src.len(), 1).map_err(|_| ())?;
    // SAFETY: `layout` has a non-zero size and alignment 1.
    let ptr = unsafe { alloc(layout) };
    if ptr.is_null() {
        return Err(());
    }
    // SAFETY: `alloc` returned a writable block of `src.len()` bytes, and
    // `src` is a valid readable region of that length. The regions do not
    // overlap.
    unsafe {
        ptr::copy_nonoverlapping(src.as_ptr(), ptr, src.len());
    }
    Ok(ptr)
}

fn guard(body: impl FnOnce() -> i32 + std::panic::UnwindSafe) -> i32 {
    match catch_unwind(body) {
        Ok(status) => status,
        Err(_) => BX_SHADER_ERR_INVALID_BLOB,
    }
}

fn inspect_status(bytes: *const u8, len: usize, out_info: *mut BxShaderInspection) -> i32 {
    if out_info.is_null() {
        return BX_SHADER_ERR_INVALID_BLOB;
    }
    let Some(bytes) = input_bytes(bytes, len) else {
        // SAFETY: `out_info` was checked non-null and the caller guarantees it
        // is writable for one `BxShaderInspection`.
        unsafe { out_info.write(BxShaderInspection::default()) };
        return BX_SHADER_ERR_INVALID_BLOB;
    };
    match summarize_dxbc(bytes) {
        Ok(info) => {
            let c_info = to_c_inspection(&info);
            // SAFETY: `out_info` is non-null and writable for one inspection.
            unsafe { out_info.write(c_info) };
            BX_SHADER_OK
        }
        Err(_) => {
            // SAFETY: `out_info` is non-null and writable for one inspection.
            unsafe { out_info.write(BxShaderInspection::default()) };
            BX_SHADER_ERR_INVALID_BLOB
        }
    }
}

fn prepare_status(
    in_bytes: *const u8,
    in_len: usize,
    out_bytes: *mut *mut u8,
    out_len: *mut usize,
) -> i32 {
    if out_bytes.is_null() || out_len.is_null() {
        return BX_SHADER_ERR_INVALID_BLOB;
    }
    // SAFETY: both pointers were checked non-null and the caller guarantees
    // they are writable.
    unsafe {
        *out_bytes = ptr::null_mut();
        *out_len = 0;
    }
    let Some(bytes) = input_bytes(in_bytes, in_len) else {
        return BX_SHADER_ERR_INVALID_BLOB;
    };
    let container_size = match dxil_container_len(bytes) {
        Ok(Some(size)) => size,
        Ok(None) => {
            return match inspect_dxbc(bytes) {
                Ok(info) if info.kind == ShaderKind::AcccOnly => {
                    log_accc_unsupported(&info);
                    BX_SHADER_ERR_UNSUPPORTED
                }
                Ok(_) => BX_SHADER_ERR_UNSUPPORTED,
                Err(_) => BX_SHADER_ERR_INVALID_BLOB,
            };
        }
        Err(_) => return BX_SHADER_ERR_INVALID_BLOB,
    };
    let Some(len) = usize::try_from(container_size).ok() else {
        return BX_SHADER_ERR_INVALID_BLOB;
    };
    if len == 0 || len > bytes.len() {
        return BX_SHADER_ERR_INVALID_BLOB;
    }
    let ptr = match alloc_copy(&bytes[..len]) {
        Ok(ptr) => ptr,
        Err(()) => return BX_SHADER_ERR_OOM,
    };
    // SAFETY: `out_bytes` and `out_len` are non-null and writable. `len` is
    // the container size, which is not larger than `bytes`.
    unsafe {
        *out_bytes = ptr;
        *out_len = len;
    }
    BX_SHADER_OK
}

/// Inspect `bytes` without allocating.
///
/// # Safety
///
/// When `bytes` is non-null it must be readable for `len` bytes. A null
/// `bytes` pointer is not dereferenced. `out_info` must be non-null and
/// writable; a null `out_info` returns [`BX_SHADER_ERR_INVALID_BLOB`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bx_shader_inspect(
    bytes: *const u8,
    len: usize,
    out_info: *mut BxShaderInspection,
) -> i32 {
    let status = guard(AssertUnwindSafe(|| inspect_status(bytes, len, out_info)));
    if status == BX_SHADER_ERR_INVALID_BLOB && !out_info.is_null() {
        // SAFETY: a non-null `out_info` is writable for one inspection. This
        // also covers a panic after a partial write.
        unsafe { out_info.write(BxShaderInspection::default()) };
    }
    status
}

/// Copy a DXIL container, or report that an ACCC-only container cannot be
/// prepared for the host.
///
/// On [`BX_SHADER_OK`], `*out_bytes` is a copy of the first `container_size`
/// bytes and `*out_len` is that size. Bytes past `container_size` are not
/// copied. A `DXIL` chunk is copied even when an `FSPX` table in the same
/// container is malformed. The caller frees the pointer with
/// [`bx_shader_free_buffer`]. On every other status, `*out_bytes` is null and
/// `*out_len` is 0 when the output pointers are non-null.
///
/// # Safety
///
/// When `in_bytes` is non-null it must be readable for `in_len` bytes.
/// `out_bytes` and `out_len` must both be non-null and writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bx_shader_prepare_for_host(
    in_bytes: *const u8,
    in_len: usize,
    out_bytes: *mut *mut u8,
    out_len: *mut usize,
) -> i32 {
    let status = guard(AssertUnwindSafe(|| {
        prepare_status(in_bytes, in_len, out_bytes, out_len)
    }));
    if status != BX_SHADER_OK && !out_bytes.is_null() && !out_len.is_null() {
        // SAFETY: the caller guarantees both pointers are writable. A panic
        // after publication drops the copy instead of returning it.
        unsafe {
            let ptr = *out_bytes;
            let len = *out_len;
            *out_bytes = ptr::null_mut();
            *out_len = 0;
            if !ptr.is_null() && len > 0 {
                free_buffer(ptr, len);
            }
        }
    }
    status
}

fn free_buffer(ptr: *mut u8, len: usize) {
    if ptr.is_null() || len == 0 {
        return;
    }
    let Ok(layout) = Layout::from_size_align(len, 1) else {
        return;
    };
    // SAFETY: The caller guarantees `ptr` was allocated by `alloc_copy` with
    // this layout (size `len`, alignment 1) and has not been freed.
    unsafe { dealloc(ptr, layout) };
}

/// Free a buffer allocated by [`bx_shader_prepare_for_host`].
///
/// A null `ptr` or a `len` of 0 is a no-op. `len` must be the length returned
/// in `out_len` for that pointer. The allocation uses alignment 1.
///
/// # Safety
///
/// When `ptr` is non-null and `len` is non-zero, `ptr` must have been returned
/// by [`bx_shader_prepare_for_host`] and `len` must be the matching length.
/// The pointer must not be freed twice.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bx_shader_free_buffer(ptr: *mut u8, len: usize) {
    let _ = catch_unwind(AssertUnwindSafe(|| free_buffer(ptr, len)));
}

/// Mirror of `bx_shader_pair_translation_t` (abi/include/bx_shader_bridge.h).
#[repr(C)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct BxShaderPairTranslation {
    pub vs_key: u64,
    pub ps_key: u64,
    pub vs_hlsl: *mut u8,
    pub vs_hlsl_len: usize,
    pub ps_hlsl: *mut u8,
    pub ps_hlsl_len: usize,
    pub layout: *mut u8,
    pub layout_len: usize,
    pub reason: *mut u8,
    pub reason_len: usize,
}

impl BxShaderPairTranslation {
    const EMPTY: Self = Self {
        vs_key: 0,
        ps_key: 0,
        vs_hlsl: ptr::null_mut(),
        vs_hlsl_len: 0,
        ps_hlsl: ptr::null_mut(),
        ps_hlsl_len: 0,
        layout: ptr::null_mut(),
        layout_len: 0,
        reason: ptr::null_mut(),
        reason_len: 0,
    };

    fn free_buffers(&mut self) {
        for (buffer, len) in [
            (&mut self.vs_hlsl, &mut self.vs_hlsl_len),
            (&mut self.ps_hlsl, &mut self.ps_hlsl_len),
            (&mut self.layout, &mut self.layout_len),
            (&mut self.reason, &mut self.reason_len),
        ] {
            free_buffer(*buffer, *len);
            *buffer = ptr::null_mut();
            *len = 0;
        }
    }
}

/// 64-bit FNV-1a, the cache key of a shader as the title passes it.
fn fnv1a64(data: &[u8]) -> u64 {
    data.iter().fold(0xcbf2_9ce4_8422_2325, |h, b| {
        (h ^ u64::from(*b)).wrapping_mul(0x0000_0100_0000_01b3)
    })
}

/// Copies `text` into a caller-owned buffer; an empty text stays (NULL, 0).
fn publish(text: &str, buffer: &mut *mut u8, len: &mut usize) -> Result<(), ()> {
    if text.is_empty() {
        return Ok(());
    }
    *buffer = alloc_copy(text.as_bytes())?;
    *len = text.len();
    Ok(())
}

/// Mirror of `bx_shader_root_parameter_t`.
#[repr(C)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct BxShaderRootParameter {
    pub r#type: u32,
    pub num_32bit_values: u32,
    pub shader_register: u32,
    pub register_space: u32,
}

/// Mirror of `bx_shader_root_layout_t`.
#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct BxShaderRootLayout {
    pub parameters: *const BxShaderRootParameter,
    pub parameter_count: u32,
    pub flags: u32,
}

/// D3D12XBOX_ROOT_SIGNATURE_FLAG_FORCE_MEMORY_BASED_ABI.
const ROOT_FLAG_MEMORY_BASED: u32 = 0x0100_0000;
/// More parameters than a root signature can have (its cost limit is 64 values).
const MAX_ROOT_PARAMETERS: u32 = 64;

/// The translator's layout for a C layout; None when it is inconsistent.
///
/// # Safety
///
/// `layout.parameters` must be readable for `parameter_count` entries when it is non-null.
unsafe fn root_layout(layout: &BxShaderRootLayout) -> Option<gfx10_translate::RootLayout> {
    use gfx10_translate::{RootKind, RootParameter};
    if layout.parameter_count > MAX_ROOT_PARAMETERS
        || (layout.parameters.is_null() && layout.parameter_count != 0)
    {
        return None;
    }
    let parameters: &[BxShaderRootParameter] = if layout.parameter_count == 0 {
        &[]
    } else {
        // SAFETY: non-null, and the caller guarantees `parameter_count` readable entries.
        unsafe { std::slice::from_raw_parts(layout.parameters, layout.parameter_count as usize) }
    };
    let mut out = gfx10_translate::RootLayout {
        parameters: Vec::with_capacity(parameters.len()),
        memory_based: layout.flags & ROOT_FLAG_MEMORY_BASED != 0,
        flags: layout.flags,
    };
    for p in parameters {
        let kind = match p.r#type {
            0 => RootKind::Table,
            1 => RootKind::Constants,
            2 => RootKind::Cbv,
            3 => RootKind::Srv,
            4 => RootKind::Uav,
            _ => return None,
        };
        out.parameters.push(RootParameter {
            kind,
            values: p.num_32bit_values,
            register: p.shader_register,
            space: p.register_space,
        });
    }
    Some(out)
}

fn translate_pair_status(
    vs: &[u8],
    ps: &[u8],
    root: Option<&gfx10_translate::RootLayout>,
    out: &mut BxShaderPairTranslation,
) -> i32 {
    if vs.is_empty() || ps.is_empty() {
        return BX_SHADER_ERR_INVALID_BLOB;
    }
    out.vs_key = fnv1a64(vs);
    out.ps_key = fnv1a64(ps);
    // An input that holds no console code is invalid; code the translator does not model is
    // unsupported and says why.
    if gfx10_translate::container::code_words(vs).is_err()
        || gfx10_translate::container::code_words(ps).is_err()
    {
        return BX_SHADER_ERR_INVALID_BLOB;
    }
    let translated = match root {
        Some(layout) => gfx10_translate::translate_blobs_rooted(vs, ps, layout),
        None => gfx10_translate::translate_blobs(vs, ps),
    };
    match translated {
        Ok(t) => {
            let published = publish(&t.vs_hlsl, &mut out.vs_hlsl, &mut out.vs_hlsl_len)
                .and_then(|()| publish(&t.ps_hlsl, &mut out.ps_hlsl, &mut out.ps_hlsl_len))
                .and_then(|()| publish(&t.layout, &mut out.layout, &mut out.layout_len));
            match published {
                Ok(()) => BX_SHADER_OK,
                Err(()) => BX_SHADER_ERR_OOM,
            }
        }
        Err(e) => match publish(&e.0, &mut out.reason, &mut out.reason_len) {
            Ok(()) => BX_SHADER_ERR_UNSUPPORTED,
            Err(()) => BX_SHADER_ERR_OOM,
        },
    }
}

/// Translate a console vertex/pixel shader pair to HLSL (see `bx_shader_translate_pair` in
/// abi/include/bx_shader_bridge.h for the contract).
///
/// # Safety
///
/// `vs_bytes` and `ps_bytes` must be readable for their lengths when non-null. `out` must be
/// null or point to a writable `bx_shader_pair_translation_t`; its previous contents are
/// overwritten without being freed.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bx_shader_translate_pair(
    vs_bytes: *const u8,
    vs_len: usize,
    ps_bytes: *const u8,
    ps_len: usize,
    out: *mut BxShaderPairTranslation,
) -> i32 {
    // SAFETY: the caller's guarantees are those of the rooted form with no layout.
    unsafe { bx_shader_translate_pair_rooted(vs_bytes, vs_len, ps_bytes, ps_len, ptr::null(), out) }
}

/// Translate a console vertex/pixel shader pair given the layout of the pipeline's root
/// signature (see `bx_shader_translate_pair_rooted` in abi/include/bx_shader_bridge.h). A null
/// `layout` gives `bx_shader_translate_pair`.
///
/// # Safety
///
/// As [`bx_shader_translate_pair`]. `layout` must be null or point to a readable
/// `bx_shader_root_layout_t` whose `parameters` is readable for `parameter_count` entries.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bx_shader_translate_pair_rooted(
    vs_bytes: *const u8,
    vs_len: usize,
    ps_bytes: *const u8,
    ps_len: usize,
    layout: *const BxShaderRootLayout,
    out: *mut BxShaderPairTranslation,
) -> i32 {
    if out.is_null() {
        return BX_SHADER_ERR_INVALID_BLOB;
    }
    // SAFETY: `out` is non-null and the caller guarantees it is writable.
    unsafe { out.write(BxShaderPairTranslation::EMPTY) };
    let mut result = BxShaderPairTranslation::EMPTY;
    let status = match catch_unwind(AssertUnwindSafe(|| {
        match (input_bytes(vs_bytes, vs_len), input_bytes(ps_bytes, ps_len)) {
            (Some(vs), Some(ps)) => {
                if layout.is_null() {
                    translate_pair_status(vs, ps, None, &mut result)
                } else {
                    // SAFETY: non-null, and the caller guarantees the layout is readable.
                    match unsafe { root_layout(&*layout) } {
                        Some(root) => translate_pair_status(vs, ps, Some(&root), &mut result),
                        None => BX_SHADER_ERR_INVALID_BLOB,
                    }
                }
            }
            _ => BX_SHADER_ERR_INVALID_BLOB,
        }
    })) {
        Ok(status) => status,
        Err(_) => BX_SHADER_ERR_TRANSLATE,
    };
    // Buffers that do not belong to the returned status are not handed out.
    if status != BX_SHADER_OK && status != BX_SHADER_ERR_UNSUPPORTED {
        result.free_buffers();
    }
    // SAFETY: as above.
    unsafe { out.write(result) };
    status
}

fn translate_mesh_pair_status(
    ms: &[u8],
    ps: &[u8],
    root: Option<&gfx10_translate::RootLayout>,
    out: &mut BxShaderPairTranslation,
) -> i32 {
    // An empty `ps` is a pipeline with no pixel shader (a depth-only pass): ps_key 0, no ps_hlsl.
    if ms.is_empty() {
        return BX_SHADER_ERR_INVALID_BLOB;
    }
    out.vs_key = fnv1a64(ms);
    out.ps_key = if ps.is_empty() { 0 } else { fnv1a64(ps) };
    if gfx10_translate::container::code_words(ms).is_err()
        || (!ps.is_empty() && gfx10_translate::container::code_words(ps).is_err())
    {
        return BX_SHADER_ERR_INVALID_BLOB;
    }
    match gfx10_translate::translate_mesh_blobs_rooted(ms, ps, root) {
        Ok(t) => {
            let published = publish(&t.ms_hlsl, &mut out.vs_hlsl, &mut out.vs_hlsl_len)
                .and_then(|()| publish(&t.ps_hlsl, &mut out.ps_hlsl, &mut out.ps_hlsl_len))
                .and_then(|()| publish(&t.layout, &mut out.layout, &mut out.layout_len));
            match published {
                Ok(()) => BX_SHADER_OK,
                Err(()) => BX_SHADER_ERR_OOM,
            }
        }
        Err(e) => match publish(&e.0, &mut out.reason, &mut out.reason_len) {
            Ok(()) => BX_SHADER_ERR_UNSUPPORTED,
            Err(()) => BX_SHADER_ERR_OOM,
        },
    }
}

/// Translate a console mesh shader and pixel shader to HLSL, the mesh shader in the vertex
/// shader's fields of the result (see `bx_shader_translate_mesh_pair_rooted` in
/// abi/include/bx_shader_bridge.h). A null `layout` takes every root parameter for a table.
///
/// # Safety
///
/// As [`bx_shader_translate_pair_rooted`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bx_shader_translate_mesh_pair_rooted(
    ms_bytes: *const u8,
    ms_len: usize,
    ps_bytes: *const u8,
    ps_len: usize,
    layout: *const BxShaderRootLayout,
    out: *mut BxShaderPairTranslation,
) -> i32 {
    if out.is_null() {
        return BX_SHADER_ERR_INVALID_BLOB;
    }
    // SAFETY: `out` is non-null and the caller guarantees it is writable.
    unsafe { out.write(BxShaderPairTranslation::EMPTY) };
    let mut result = BxShaderPairTranslation::EMPTY;
    let status = match catch_unwind(AssertUnwindSafe(|| {
        // a null or empty pixel shader: a depth-only pass
        let ps = if ps_bytes.is_null() || ps_len == 0 {
            Some(&[][..])
        } else {
            input_bytes(ps_bytes, ps_len)
        };
        match (input_bytes(ms_bytes, ms_len), ps) {
            (Some(ms), Some(ps)) => {
                if layout.is_null() {
                    translate_mesh_pair_status(ms, ps, None, &mut result)
                } else {
                    // SAFETY: non-null, and the caller guarantees the layout is readable.
                    match unsafe { root_layout(&*layout) } {
                        Some(root) => translate_mesh_pair_status(ms, ps, Some(&root), &mut result),
                        None => BX_SHADER_ERR_INVALID_BLOB,
                    }
                }
            }
            _ => BX_SHADER_ERR_INVALID_BLOB,
        }
    })) {
        Ok(status) => status,
        Err(_) => BX_SHADER_ERR_TRANSLATE,
    };
    if status != BX_SHADER_OK && status != BX_SHADER_ERR_UNSUPPORTED {
        result.free_buffers();
    }
    // SAFETY: as above.
    unsafe { out.write(result) };
    status
}

/// Free every buffer of a translation and clear it. A null pointer is a no-op.
///
/// # Safety
///
/// `translation` must be null or point to a structure filled by [`bx_shader_translate_pair`]
/// whose buffers have not been freed.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bx_shader_free_pair_translation(
    translation: *mut BxShaderPairTranslation,
) {
    if translation.is_null() {
        return;
    }
    let _ = catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: non-null, and the caller guarantees it is a filled structure.
        let t = unsafe { &mut *translation };
        t.free_buffers();
        *t = BxShaderPairTranslation::EMPTY;
    }));
}

/// Mirror of `bx_shader_compute_translation_t` (abi/include/bx_shader_bridge.h).
#[repr(C)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct BxShaderComputeTranslation {
    pub cs_key: u64,
    pub numthreads: [u32; 3],
    pub reserved: u32,
    pub cs_hlsl: *mut u8,
    pub cs_hlsl_len: usize,
    pub layout: *mut u8,
    pub layout_len: usize,
    pub reason: *mut u8,
    pub reason_len: usize,
}

impl BxShaderComputeTranslation {
    const EMPTY: Self = Self {
        cs_key: 0,
        numthreads: [0; 3],
        reserved: 0,
        cs_hlsl: ptr::null_mut(),
        cs_hlsl_len: 0,
        layout: ptr::null_mut(),
        layout_len: 0,
        reason: ptr::null_mut(),
        reason_len: 0,
    };

    fn free_buffers(&mut self) {
        for (buffer, len) in [
            (&mut self.cs_hlsl, &mut self.cs_hlsl_len),
            (&mut self.layout, &mut self.layout_len),
            (&mut self.reason, &mut self.reason_len),
        ] {
            free_buffer(*buffer, *len);
            *buffer = ptr::null_mut();
            *len = 0;
        }
    }
}

fn translate_compute_status(
    cs: &[u8],
    root: Option<&gfx10_translate::RootLayout>,
    out: &mut BxShaderComputeTranslation,
) -> i32 {
    if cs.is_empty() {
        return BX_SHADER_ERR_INVALID_BLOB;
    }
    out.cs_key = fnv1a64(cs);
    if gfx10_translate::container::code_words(cs).is_err() {
        return BX_SHADER_ERR_INVALID_BLOB;
    }
    match gfx10_translate::translate_compute_blob_rooted(cs, None, root) {
        Ok(t) => {
            out.numthreads = t.numthreads;
            let published = publish(&t.cs_hlsl, &mut out.cs_hlsl, &mut out.cs_hlsl_len)
                .and_then(|()| publish(&t.layout, &mut out.layout, &mut out.layout_len));
            match published {
                Ok(()) => BX_SHADER_OK,
                Err(()) => BX_SHADER_ERR_OOM,
            }
        }
        Err(e) => match publish(&e.0, &mut out.reason, &mut out.reason_len) {
            Ok(()) => BX_SHADER_ERR_UNSUPPORTED,
            Err(()) => BX_SHADER_ERR_OOM,
        },
    }
}

/// Translate a console compute shader to HLSL, given the pipeline's root signature layout
/// (see `bx_shader_translate_compute_rooted` in abi/include/bx_shader_bridge.h).
///
/// # Safety
///
/// `cs_bytes` must be readable for `cs_len` bytes when non-null. `layout` must be null or point
/// to a readable `bx_shader_root_layout_t` whose `parameters` is readable for `parameter_count`
/// entries. `out` must be null or point to a writable `bx_shader_compute_translation_t`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bx_shader_translate_compute_rooted(
    cs_bytes: *const u8,
    cs_len: usize,
    layout: *const BxShaderRootLayout,
    out: *mut BxShaderComputeTranslation,
) -> i32 {
    if out.is_null() {
        return BX_SHADER_ERR_INVALID_BLOB;
    }
    // SAFETY: `out` is non-null and the caller guarantees it is writable.
    unsafe { out.write(BxShaderComputeTranslation::EMPTY) };
    let mut result = BxShaderComputeTranslation::EMPTY;
    let status = match catch_unwind(AssertUnwindSafe(|| match input_bytes(cs_bytes, cs_len) {
        Some(cs) => {
            if layout.is_null() {
                translate_compute_status(cs, None, &mut result)
            } else {
                // SAFETY: non-null, and the caller guarantees the layout is readable.
                match unsafe { root_layout(&*layout) } {
                    Some(root) => translate_compute_status(cs, Some(&root), &mut result),
                    None => BX_SHADER_ERR_INVALID_BLOB,
                }
            }
        }
        None => BX_SHADER_ERR_INVALID_BLOB,
    })) {
        Ok(status) => status,
        Err(_) => BX_SHADER_ERR_TRANSLATE,
    };
    if status != BX_SHADER_OK && status != BX_SHADER_ERR_UNSUPPORTED {
        result.free_buffers();
    }
    // SAFETY: as above.
    unsafe { out.write(result) };
    status
}

/// Free every buffer of a compute translation and clear it. A null pointer is a no-op.
///
/// # Safety
///
/// `translation` must be null or point to a structure filled by
/// [`bx_shader_translate_compute_rooted`] whose buffers have not been freed.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn bx_shader_free_compute_translation(
    translation: *mut BxShaderComputeTranslation,
) {
    if translation.is_null() {
        return;
    }
    let _ = catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: non-null, and the caller guarantees it is a filled structure.
        let t = unsafe { &mut *translation };
        t.free_buffers();
        *t = BxShaderComputeTranslation::EMPTY;
    }));
}
