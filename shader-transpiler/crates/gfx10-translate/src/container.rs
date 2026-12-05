//! The GPU code of one stage from a console shader container.
//!
//! A console container is a DXBC file whose DXIL part carries no bitcode (or carries an `XDAT`
//! section after the bitcode/`NOBC` placeholder). The console code is in an `XBCH` record:
//! - `+0..+4`: magic `b"XBCH"`
//! - `+4..+8`: version (`u32`, low byte checked: `2` = uncompressed `FSSM` payload of `csize`
//!   bytes at `+24`; `3` = zlib-compressed `FSSM` stream of `csize` bytes at `+24` inflating to
//!   `usize` bytes; synthetic conformance tests also use `1` for zlib-compressed)
//! - `+8..+16`: `csize` (`u64`), payload/compressed stream size in bytes
//! - `+16..+24`: `usize` (`u64`), uncompressed size in bytes (used for zlib-compressed records)
//! - `+24..+24+csize`: payload (`FSSM` block or zlib stream)
//!
//! It inflates (or decodes directly for version 2) to an `FSSM` block: a 16-byte header (magic,
//! version, size), then offsets relative to the end of that header. One of the per-stage slots
//! at 0x18..0x78 is not 0xDEADBEEF filler and locates the stage record, whose first two u64 fields
//! are the code offset and size. The code starts with 12-byte header records (a VOP3 word whose
//! top half is 0xD580, `v_nop` with a literal) before the first instruction.
//!
//! Because the 4-byte sequence `b"XBCH"` can also appear incidentally in earlier chunks (such as
//! `STAT` or `DXIL` bitcode) before the real `XBCH` record, [`container_code`] scans all `b"XBCH"`
//! occurrences and validates each candidate's header, bounds, version, and `FSSM` magic rather than
//! stopping at the first match.
//!
//! These are inferences from containers of the project-authorized target build and the GDK
//! compiler (`AGENTS.md` section 6), checked by the synthetic containers in the tests below.

use crate::inflate::zlib_inflate;
use std::fmt;

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ContainerError {
    NoXbch,
    BadXbch(&'static str),
    NoStageRecord,
    BadCode(&'static str),
}

impl fmt::Display for ContainerError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::NoXbch => write!(f, "container has no XBCH record"),
            Self::BadXbch(why) => write!(f, "XBCH record: {why}"),
            Self::NoStageRecord => write!(f, "FSSM block has no stage record"),
            Self::BadCode(why) => write!(f, "stage code: {why}"),
        }
    }
}

impl std::error::Error for ContainerError {}

const HEADER_RECORD_TOP: u32 = 0xD580;
const FILLER: u64 = 0xDEAD_BEEF_DEAD_BEEF;
const MAX_FSSM: usize = 64 << 20;

fn u32_at(b: &[u8], at: usize) -> Option<u32> {
    Some(u32::from_le_bytes(b.get(at..at + 4)?.try_into().ok()?))
}

fn u64_at(b: &[u8], at: usize) -> Option<u64> {
    Some(u64::from_le_bytes(b.get(at..at + 8)?.try_into().ok()?))
}

fn try_xbch_at(blob: &[u8], at: usize) -> Result<Vec<u8>, ContainerError> {
    let ver = u32_at(blob, at + 4).ok_or(ContainerError::BadXbch("truncated header"))? & 0xff;
    let csize_u64 = u64_at(blob, at + 8).ok_or(ContainerError::BadXbch("truncated header"))?;
    let usize_u64 = u64_at(blob, at + 16).ok_or(ContainerError::BadXbch("truncated header"))?;
    let csize = usize::try_from(csize_u64)
        .map_err(|_| ContainerError::BadXbch("compressed size past the end"))?;
    let end = at
        .checked_add(24)
        .and_then(|start| start.checked_add(csize))
        .filter(|&end| end <= blob.len())
        .ok_or(ContainerError::BadXbch("compressed size past the end"))?;
    let payload = &blob[at + 24..end];
    match ver {
        2 => {
            if payload.get(..4) != Some(b"FSSM") {
                return Err(ContainerError::BadXbch("does not inflate to an FSSM block"));
            }
            Ok(payload.to_vec())
        }
        1 | 3 => {
            let usize_ = usize::try_from(usize_u64)
                .map_err(|_| ContainerError::BadXbch("does not inflate to an FSSM block"))?;
            let fssm = zlib_inflate(payload, usize_.min(MAX_FSSM))
                .map_err(|_| ContainerError::BadXbch("zlib stream"))?;
            if fssm.len() != usize_ || fssm.get(..4) != Some(b"FSSM") {
                return Err(ContainerError::BadXbch("does not inflate to an FSSM block"));
            }
            Ok(fssm)
        }
        _ => Err(ContainerError::BadXbch("unsupported version")),
    }
}

fn extract_fssm_code(fssm: &[u8]) -> Result<Vec<u8>, ContainerError> {
    const BASE: usize = 16;
    let record = (0x18..0x78)
        .step_by(8)
        .filter_map(|slot| u64_at(fssm, slot))
        .find(|&v| v != FILLER)
        .ok_or(ContainerError::NoStageRecord)? as usize
        + BASE;
    let offset = u64_at(fssm, record).ok_or(ContainerError::NoStageRecord)? as usize;
    let size = u64_at(fssm, record + 8).ok_or(ContainerError::NoStageRecord)? as usize;
    let code = fssm
        .get(BASE + offset..BASE + offset + size)
        .ok_or(ContainerError::BadCode("outside the FSSM block"))?;
    if code.len() < 12 || u32_at(code, 0).map(|w| w >> 16) != Some(HEADER_RECORD_TOP) {
        return Err(ContainerError::BadCode(
            "does not start with the expected header records",
        ));
    }
    Ok(code.to_vec())
}

/// Locate the payload of the first chunk with the given FourCC inside a `DXBC` container.
fn dxbc_chunk<'a>(blob: &'a [u8], fourcc: &[u8; 4]) -> Option<&'a [u8]> {
    if blob.len() < 32 || blob.get(..4) != Some(b"DXBC") {
        return None;
    }
    let count = u32_at(blob, 28)? as usize;
    if count > 64 || 32usize.checked_add(count.checked_mul(4)?)? > blob.len() {
        return None;
    }
    for i in 0..count {
        let at = u32_at(blob, 32 + 4 * i)? as usize;
        let hdr_end = at.checked_add(8)?;
        if hdr_end > blob.len() {
            continue;
        }
        if &blob[at..at + 4] != fourcc {
            continue;
        }
        let size = u32_at(blob, at + 4)? as usize;
        let end = hdr_end.checked_add(size)?;
        if end <= blob.len() {
            return Some(&blob[hdr_end..end]);
        }
    }
    None
}

/// `[numthreads(x, y, z)]` from a `DXBC` container's `PSV0` chunk (`PSVRuntimeInfo2`, three u32s
/// at byte 36 of the runtime info struct).
pub fn psv0_numthreads(blob: &[u8]) -> Option<[u32; 3]> {
    let payload = dxbc_chunk(blob, b"PSV0")?;
    let info_size = u32_at(payload, 0)? as usize;
    if info_size < 48 || payload.len() < 4 + 48 {
        return None;
    }
    let base = 4;
    let x = u32_at(payload, base + 36)?;
    let y = u32_at(payload, base + 40)?;
    let z = u32_at(payload, base + 44)?;
    if x == 0 || y == 0 || z == 0 {
        return None;
    }
    Some([x, y, z])
}

/// The program kind in the version word of a container's `DXIL` part (DXIL's
/// `ProgramVersion`: kind in bits 31:16; 0 pixel, 1 vertex, 5 compute, 13 mesh,
/// 14 amplification).
pub fn dxil_program_kind(blob: &[u8]) -> Option<u32> {
    Some(u32_at(dxbc_chunk(blob, b"DXIL")?, 0)? >> 16)
}

/// A mesh shader's outputs from its `PSV0` part: the most vertices and primitives one group
/// writes, and whether they are triangles. The layout is the public DXC's `PSVRuntimeInfo0`
/// (`MSInfo`: `MaxOutputVertices` and `MaxOutputPrimitives` as `uint16` at bytes 12 and 14)
/// and `PSVRuntimeInfo1` (`ShaderStage` at byte 24, `MeshOutputTopology` at byte 27: 1 line,
/// 2 triangle).
pub fn psv0_mesh_outputs(blob: &[u8]) -> Option<(u32, u32, bool)> {
    let payload = dxbc_chunk(blob, b"PSV0")?;
    let info_size = u32_at(payload, 0)? as usize;
    if info_size < 36 || payload.len() < 4 + 36 {
        return None;
    }
    let info = &payload[4..];
    if info[24] != 13 {
        return None;
    }
    let half = |at: usize| u32::from(u16::from_le_bytes([info[at], info[at + 1]]));
    Some((half(12), half(14), info[27] == 2))
}

/// A single clip-distance vector at semantic index zero, with no other
/// position-related system outputs. The OSG1 element layout is defined by
/// DXC's DxilProgramSignatureElement (32 bytes).
pub(crate) fn mesh_clip_distances(blob: &[u8]) -> Option<u32> {
    let sig = dxbc_chunk(blob, b"OSG1")?;
    let count = u32_at(sig, 0)? as usize;
    let offset = u32_at(sig, 4)? as usize;
    if offset < 8 {
        return None;
    }
    let end = offset.checked_add(count.checked_mul(32)?)?;
    let mut clip = None;
    for entry in sig.get(offset..end)?.chunks_exact(32) {
        match u32_at(entry, 12)? {
            2 => {
                let mask = entry[24];
                if clip.is_some()
                    || u32_at(entry, 0)? != 0
                    || u32_at(entry, 8)? != 0
                    || u32_at(entry, 16)? != 3
                    || !matches!(mask, 1 | 3 | 7 | 15)
                {
                    return None;
                }
                clip = Some(mask.count_ones());
            }
            // Cull distance, render target/viewport array index, and shading rate
            // require additional information to place the hardware position exports.
            3..=5 | 24 => return None,
            _ => {}
        }
    }
    clip
}

/// Extract section 6 (RDNA 2 machine code) from an `ACCC` chunk carrying an `FSPX` v1 section
/// table (either 16-byte `{id, offset, size, 0}` entries or 12-byte `{id, offset, size}` entries).
fn extract_accc_fspx_code(blob: &[u8]) -> Option<Result<Vec<u8>, ContainerError>> {
    let payload = dxbc_chunk(blob, b"ACCC")?;
    if payload.len() < 16 || payload.get(..4) != Some(b"FSPX") {
        return None;
    }
    let version = u32_at(payload, 4)?;
    if version != 1 {
        return Some(Err(ContainerError::BadCode("unsupported FSPX version")));
    }
    let count = u32_at(payload, 8)? as usize;
    if count == 0 || count > 64 {
        return Some(Err(ContainerError::BadCode("invalid FSPX section count")));
    }
    let table16_end = 16usize.checked_add(count.checked_mul(16)?)?;
    let is_16byte = table16_end <= payload.len()
        && u32_at(payload, 16 + 4) == Some(table16_end as u32)
        && (0..count).all(|i| u32_at(payload, 16 + i * 16 + 12) == Some(0));
    let stride = if is_16byte { 16 } else { 12 };
    let table_end = 16usize.checked_add(count.checked_mul(stride)?)?;
    if table_end > payload.len() {
        return Some(Err(ContainerError::BadCode("truncated FSPX section table")));
    }
    for i in 0..count {
        let base = 16 + i * stride;
        let id = u32_at(payload, base)?;
        let offset = u32_at(payload, base + 4)? as usize;
        let size = u32_at(payload, base + 8)? as usize;
        if id != 6 {
            continue;
        }
        let end = match offset.checked_add(size) {
            Some(e) if offset >= table_end && e <= payload.len() => e,
            _ => return Some(Err(ContainerError::BadCode("FSPX section 6 out of bounds"))),
        };
        return Some(Ok(payload[offset..end].to_vec()));
    }
    None
}

/// The stage code inside a console container, header records included.
pub fn container_code(blob: &[u8]) -> Result<Vec<u8>, ContainerError> {
    if let Some(res) = extract_accc_fspx_code(blob) {
        return res;
    }
    let mut last_err = None;
    for (at, w) in blob.windows(4).enumerate() {
        if w != b"XBCH" {
            continue;
        }
        match try_xbch_at(blob, at) {
            Ok(fssm) => return extract_fssm_code(&fssm),
            Err(e) => last_err = Some(e),
        }
    }
    Err(last_err.unwrap_or(ContainerError::NoXbch))
}

/// The instruction words of a stage: from a console container (`DXBC` magic) or a raw code blob,
/// with the leading 12-byte header records skipped.
pub fn code_words(blob: &[u8]) -> Result<Vec<u32>, ContainerError> {
    let code = if blob.get(..4) == Some(b"DXBC") {
        container_code(blob)?
    } else {
        blob.to_vec()
    };
    let mut at = 0;
    while at + 12 <= code.len() && u32_at(&code, at).map(|w| w >> 16) == Some(HEADER_RECORD_TOP) {
        at += 12;
    }
    Ok(code[at..]
        .chunks_exact(4)
        .map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]]))
        .collect())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn adler32(data: &[u8]) -> u32 {
        let (mut a, mut b) = (1u32, 0u32);
        for &byte in data {
            a = (a + u32::from(byte)) % 65521;
            b = (b + a) % 65521;
        }
        (b << 16) | a
    }

    /// zlib stream with one stored block (no compression), built by hand.
    fn stored(data: &[u8]) -> Vec<u8> {
        let len = data.len() as u16;
        let mut s = vec![0x78, 0x01, 0x01];
        s.extend_from_slice(&len.to_le_bytes());
        s.extend_from_slice(&(!len).to_le_bytes());
        s.extend_from_slice(data);
        s.extend_from_slice(&adler32(data).to_be_bytes());
        s
    }

    fn build_fssm(code_words_after_header: &[u32]) -> Vec<u8> {
        let mut code = Vec::new();
        code.extend_from_slice(&0xD580_0000u32.to_le_bytes());
        code.extend_from_slice(&[0u8; 8]);
        for w in code_words_after_header {
            code.extend_from_slice(&w.to_le_bytes());
        }
        let mut fssm = vec![0u8; 0x100];
        fssm[..4].copy_from_slice(b"FSSM");
        for slot in (0x18..0x78).step_by(8) {
            fssm[slot..slot + 8].copy_from_slice(&FILLER.to_le_bytes());
        }
        let record = 0x80usize; // relative to byte 16
        fssm[0x30..0x38].copy_from_slice(&(record as u64).to_le_bytes());
        let code_offset = 0xA0u64;
        fssm[16 + record..16 + record + 8].copy_from_slice(&code_offset.to_le_bytes());
        fssm[16 + record + 8..16 + record + 16].copy_from_slice(&(code.len() as u64).to_le_bytes());
        fssm.resize(16 + code_offset as usize, 0);
        fssm.extend_from_slice(&code);
        fssm
    }

    fn container_with_version(code_words_after_header: &[u32], version: u32) -> Vec<u8> {
        let fssm = build_fssm(code_words_after_header);
        let (payload, usize_) = if (version & 0xff) == 2 {
            (fssm, 0u64)
        } else {
            let usize_ = fssm.len() as u64;
            (stored(&fssm), usize_)
        };
        let mut blob = b"DXBC".to_vec();
        blob.extend_from_slice(&[0u8; 28]);
        blob.extend_from_slice(b"XBCH");
        blob.extend_from_slice(&version.to_le_bytes());
        blob.extend_from_slice(&(payload.len() as u64).to_le_bytes());
        blob.extend_from_slice(&usize_.to_le_bytes());
        blob.extend_from_slice(&payload);
        blob
    }

    /// A container laid out as the module comment describes: one header record, then two
    /// instruction words, the stage record in slot 0x30.
    fn container(code_words_after_header: &[u32]) -> Vec<u8> {
        container_with_version(code_words_after_header, 1)
    }

    #[test]
    fn finds_the_stage_code_and_skips_header_records() {
        let blob = container(&[0xBF81_0000, 0x1234_5678]);
        assert_eq!(code_words(&blob).unwrap(), vec![0xBF81_0000, 0x1234_5678]);
    }

    #[test]
    fn raw_code_blobs_pass_through() {
        let mut raw = 0xD580_0000u32.to_le_bytes().to_vec();
        raw.extend_from_slice(&[0u8; 8]);
        raw.extend_from_slice(&0xBF81_0000u32.to_le_bytes());
        assert_eq!(code_words(&raw).unwrap(), vec![0xBF81_0000]);
    }

    #[test]
    fn skips_incidental_xbch_bytes_before_the_record() {
        let mut blob = container_with_version(&[0xBF81_0000, 0x1234_5678], 3);
        // Simulate an incidental "XBCH" sequence in an earlier chunk (e.g. STAT or DXIL bitcode)
        // whose +8 bytes look like a compressed size past the end of the container.
        blob[8..12].copy_from_slice(b"XBCH");
        blob[16..24].copy_from_slice(&u64::MAX.to_le_bytes());
        assert_eq!(code_words(&blob).unwrap(), vec![0xBF81_0000, 0x1234_5678]);
    }

    #[test]
    fn supports_uncompressed_version_2_and_compressed_version_3() {
        let v2 = container_with_version(&[0xBF81_0000], 2);
        assert_eq!(code_words(&v2).unwrap(), vec![0xBF81_0000]);
        let v3 = container_with_version(&[0xBF81_0000], 3);
        assert_eq!(code_words(&v3).unwrap(), vec![0xBF81_0000]);
    }

    #[test]
    fn reports_what_is_missing() {
        assert_eq!(
            code_words(b"DXBC without a record"),
            Err(ContainerError::NoXbch)
        );
        let mut blob = container(&[0xBF81_0000]);
        let at = blob.windows(4).position(|w| w == b"XBCH").unwrap();
        blob[at + 24] = 0; // break the zlib header
        assert!(matches!(code_words(&blob), Err(ContainerError::BadXbch(_))));

        let v4 = container_with_version(&[0xBF81_0000], 4);
        assert_eq!(
            code_words(&v4),
            Err(ContainerError::BadXbch("unsupported version"))
        );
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
    fn extracts_sixteen_byte_fspx_code_and_psv0_numthreads() {
        let mut sec6 = Vec::new();
        sec6.extend_from_slice(&0xD580_0000u32.to_le_bytes());
        sec6.extend_from_slice(&[0u8; 8]);
        sec6.extend_from_slice(&0xBF81_0000u32.to_le_bytes());

        // FSPX v1 with two 16-byte section descriptors: section 0 (4 bytes) and section 6 (sec6).
        let table_end = 16 + 2 * 16;
        let sec6_off = table_end + 4;
        let total_fspx = sec6_off + sec6.len();
        let mut fspx = Vec::new();
        fspx.extend_from_slice(b"FSPX");
        fspx.extend_from_slice(&1u32.to_le_bytes());
        fspx.extend_from_slice(&2u32.to_le_bytes());
        fspx.extend_from_slice(&(total_fspx as u32).to_le_bytes());
        // section 0
        fspx.extend_from_slice(&0u32.to_le_bytes());
        fspx.extend_from_slice(&(table_end as u32).to_le_bytes());
        fspx.extend_from_slice(&4u32.to_le_bytes());
        fspx.extend_from_slice(&0u32.to_le_bytes());
        // section 6
        fspx.extend_from_slice(&6u32.to_le_bytes());
        fspx.extend_from_slice(&(sec6_off as u32).to_le_bytes());
        fspx.extend_from_slice(&(sec6.len() as u32).to_le_bytes());
        fspx.extend_from_slice(&0u32.to_le_bytes());
        fspx.extend_from_slice(&[0u8; 4]);
        fspx.extend_from_slice(&sec6);

        // PSV0 with PSVRuntimeInfo2 (48 bytes) carrying [numthreads(8, 8, 1)] at +36.
        let mut psv0 = vec![0u8; 4 + 48];
        psv0[0..4].copy_from_slice(&48u32.to_le_bytes());
        psv0[4 + 36..4 + 40].copy_from_slice(&8u32.to_le_bytes());
        psv0[4 + 40..4 + 44].copy_from_slice(&8u32.to_le_bytes());
        psv0[4 + 44..4 + 48].copy_from_slice(&1u32.to_le_bytes());

        let blob = build_dxbc(&[(b"PSV0", &psv0), (b"ACCC", &fspx)]);
        assert_eq!(psv0_numthreads(&blob), Some([8, 8, 1]));
        assert_eq!(code_words(&blob).unwrap(), vec![0xBF81_0000]);
    }

    #[test]
    fn reads_the_dxil_program_kind_and_mesh_outputs() {
        // DXIL part: ProgramVersion 0x000D0065 (mesh, SM 6.5), then the rest of its header.
        let mut dxil = 0x000D_0065u32.to_le_bytes().to_vec();
        dxil.extend_from_slice(&[0u8; 20]);
        // PSV0 (52-byte runtime info): MSInfo with 64 vertices and 126 primitives, stage 13,
        // triangle topology, [numthreads(128, 1, 1)].
        let mut psv0 = vec![0u8; 4 + 52];
        psv0[0..4].copy_from_slice(&52u32.to_le_bytes());
        psv0[4 + 12..4 + 14].copy_from_slice(&64u16.to_le_bytes());
        psv0[4 + 14..4 + 16].copy_from_slice(&126u16.to_le_bytes());
        psv0[4 + 24] = 13;
        psv0[4 + 27] = 2;
        psv0[4 + 36..4 + 40].copy_from_slice(&128u32.to_le_bytes());
        psv0[4 + 40..4 + 44].copy_from_slice(&1u32.to_le_bytes());
        psv0[4 + 44..4 + 48].copy_from_slice(&1u32.to_le_bytes());
        let blob = build_dxbc(&[(b"PSV0", &psv0), (b"DXIL", &dxil)]);
        assert_eq!(dxil_program_kind(&blob), Some(13));
        assert_eq!(psv0_mesh_outputs(&blob), Some((64, 126, true)));
        assert_eq!(psv0_numthreads(&blob), Some([128, 1, 1]));
        // Line topology, and a stage other than mesh.
        psv0[4 + 27] = 1;
        let lines = build_dxbc(&[(b"PSV0", &psv0)]);
        assert_eq!(psv0_mesh_outputs(&lines), Some((64, 126, false)));
        psv0[4 + 24] = 5;
        let compute = build_dxbc(&[(b"PSV0", &psv0)]);
        assert_eq!(psv0_mesh_outputs(&compute), None);
        assert_eq!(dxil_program_kind(&compute), None);
    }
}
