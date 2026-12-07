//! GFX10 sampler descriptors (four dwords, `SQ_IMG_SAMP_WORD0..3`) decoded into a D3D12 static
//! sampler, for samplers a shader builds from compile-time constants (#750).
//!
//! Field positions and enumerations are from Mesa's public register descriptions
//! (`src/amd/registers/gfx10-rsrc.json`, `SQ_IMG_SAMP_WORD0..3`, and the `V_008F30_*`,
//! `V_008F38_*`, `V_008F3C_*` values of `src/amd/common/sid.h`):
//!
//! | word | bits | field |
//! | --- | --- | --- |
//! | 0 | 0-2, 3-5, 6-8 | `CLAMP_X`, `CLAMP_Y`, `CLAMP_Z` (`SQ_TEX_WRAP` 0 .. `SQ_TEX_MIRROR_ONCE_BORDER` 7) |
//! | 0 | 9-11 | `MAX_ANISO_RATIO` (1x, 2x, 4x, 8x, 16x) |
//! | 0 | 12-14 | `DEPTH_COMPARE_FUNC` (`NEVER` 0 .. `ALWAYS` 7, D3D12 order minus one) |
//! | 0 | 15 | `FORCE_UNNORMALIZED` |
//! | 0 | 20 | `FORCE_DEGAMMA` |
//! | 0 | 29-30 | `FILTER_MODE` (blend, min, max) |
//! | 1 | 0-11, 12-23 | `MIN_LOD`, `MAX_LOD` (unsigned 4.8 fixed point) |
//! | 2 | 0-13 | `LOD_BIAS` (signed, 8 fraction bits) |
//! | 2 | 20-21, 22-23 | `XY_MAG_FILTER`, `XY_MIN_FILTER` (point, bilinear, aniso point, aniso bilinear) |
//! | 2 | 26-27 | `MIP_FILTER` (none, point, linear) |
//! | 3 | 30-31 | `BORDER_COLOR_TYPE` (transparent black, opaque black, opaque white, register) |
//!
//! Fields not listed (anisotropy threshold and bias, coordinate truncation, cube wrap, the
//! performance hints `PERF_MIP`/`PERF_Z`, `LOD_BIAS_SEC`, the Z filter) have no D3D12 sampler
//! counterpart and are not represented.

/// D3D12 sampler state for one static sampler, in `D3D12_STATIC_SAMPLER_DESC` terms.
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct StaticSampler {
    /// `D3D12_FILTER`.
    pub filter: u32,
    /// `D3D12_TEXTURE_ADDRESS_MODE` for U, V and W.
    pub address: [u32; 3],
    pub mip_lod_bias: f32,
    pub max_anisotropy: u32,
    /// `D3D12_COMPARISON_FUNC` (1 `NEVER` .. 8 `ALWAYS`).
    pub comparison: u32,
    /// `D3D12_STATIC_BORDER_COLOR`.
    pub border: u32,
    pub min_lod: f32,
    pub max_lod: f32,
}

fn bits(w: u32, lo: u32, n: u32) -> u32 {
    (w >> lo) & ((1 << n) - 1)
}

/// `SQ_TEX_CLAMP` to `D3D12_TEXTURE_ADDRESS_MODE`. The half-border modes (GL's legacy
/// `GL_CLAMP`) and `MIRROR_ONCE_BORDER` have no D3D12 mode.
fn address(clamp: u32) -> Result<u32, String> {
    Ok(match clamp {
        0 => 1, // SQ_TEX_WRAP -> WRAP
        1 => 2, // SQ_TEX_MIRROR -> MIRROR
        2 => 3, // SQ_TEX_CLAMP_LAST_TEXEL -> CLAMP
        3 => 5, // SQ_TEX_MIRROR_ONCE_LAST_TEXEL -> MIRROR_ONCE
        6 => 4, // SQ_TEX_CLAMP_BORDER -> BORDER
        4 => return Err("address mode CLAMP_HALF_BORDER".into()),
        5 => return Err("address mode MIRROR_ONCE_HALF_BORDER".into()),
        _ => return Err("address mode MIRROR_ONCE_BORDER".into()),
    })
}

/// Decodes a constant sampler descriptor, or says which field has no D3D12 static-sampler form.
pub fn decode_sampler(w: [u32; 4]) -> Result<StaticSampler, String> {
    let clamps = [bits(w[0], 0, 3), bits(w[0], 3, 3), bits(w[0], 6, 3)];
    let address = [
        address(clamps[0])?,
        address(clamps[1])?,
        address(clamps[2])?,
    ];
    let aniso_ratio = bits(w[0], 9, 3);
    if aniso_ratio > 4 {
        return Err(format!("MAX_ANISO_RATIO {aniso_ratio}"));
    }
    let compare = bits(w[0], 12, 3);
    if bits(w[0], 15, 1) != 0 {
        // Texel coordinates: no D3D12 sampler takes them.
        return Err("FORCE_UNNORMALIZED".into());
    }
    if bits(w[0], 20, 1) != 0 {
        return Err("FORCE_DEGAMMA".into());
    }
    let reduction = match bits(w[0], 29, 2) {
        0 => 0, // blend: D3D12_FILTER_REDUCTION_TYPE_STANDARD
        1 => 2, // min: MINIMUM
        2 => 3, // max: MAXIMUM
        m => return Err(format!("FILTER_MODE {m}")),
    };
    let lod = |v: u32| v as f32 / 256.0;
    let min_lod = lod(bits(w[1], 0, 12));
    let max_lod = lod(bits(w[1], 12, 12));
    let bias = ((bits(w[2], 0, 14) << 18) as i32 >> 18) as f32 / 256.0;
    let mag = bits(w[2], 20, 2);
    let min = bits(w[2], 22, 2);
    let mip = bits(w[2], 26, 2);
    if mip == 3 {
        return Err("MIP_FILTER 3".into());
    }
    let border_type = bits(w[3], 30, 2);
    if border_type == 3 && address.contains(&4) {
        return Err("border color from the border color table".into());
    }
    // Anisotropic filtering takes effect only above 1x (MAX_ANISO_RATIO 0 filters as the
    // point or bilinear form of the same filter).
    let aniso = (mag >= 2 || min >= 2) && aniso_ratio > 0;
    let linear = |f: u32| f & 1;
    let filter = if aniso {
        0x55 | (reduction << 7)
    } else {
        // D3D12_ENCODE_BASIC_FILTER(min, mag, mip, reduction); no mip filter is the point form
        // with the LOD clamped to MIN_LOD below.
        (linear(min) << 4) | (linear(mag) << 2) | u32::from(mip == 2) | (reduction << 7)
    };
    Ok(StaticSampler {
        filter,
        address,
        mip_lod_bias: bias,
        max_anisotropy: if aniso { 1 << aniso_ratio } else { 1 },
        comparison: compare + 1,
        border: if border_type == 3 { 0 } else { border_type },
        min_lod,
        max_lod: if mip == 0 { min_lod } else { max_lod },
    })
}

/// Register space of the inline-sampler bank: static samplers `d3d12_xs` adds to every widened
/// root signature (`console_pipelines.cpp`, `kInlineSamplerSpace`). A root signature is created
/// before any pipeline that uses it is translated, so the static samplers cannot be chosen per
/// shader; the bank holds the common forms instead, and a constant sampler outside it keeps the
/// fallback sampler (reported in a `SMP0` layout line).
pub const INLINE_SAMPLER_SPACE: u32 = 800;

/// The bank's filters: (`D3D12_FILTER`, `MaxAnisotropy`). Register = filter index *
/// `BANK_ADDRESSES.len()` + address index. Kept in step with `console_pipelines.cpp`.
pub const BANK_FILTERS: [(u32, u32); 8] = [
    (0x00, 1), // MIN_MAG_MIP_POINT
    (0x01, 1), // MIN_MAG_POINT_MIP_LINEAR
    (0x14, 1), // MIN_MAG_LINEAR_MIP_POINT
    (0x15, 1), // MIN_MAG_MIP_LINEAR
    (0x55, 2), // ANISOTROPIC
    (0x55, 4),
    (0x55, 8),
    (0x55, 16),
];

/// The bank's address modes, the same for U, V and W: (`D3D12_TEXTURE_ADDRESS_MODE`,
/// `D3D12_STATIC_BORDER_COLOR`).
pub const BANK_ADDRESSES: [(u32, u32); 7] = [
    (1, 0), // WRAP
    (2, 0), // MIRROR
    (3, 0), // CLAMP
    (5, 0), // MIRROR_ONCE
    (4, 0), // BORDER, transparent black
    (4, 1), // BORDER, opaque black
    (4, 2), // BORDER, opaque white
];

/// Bank entries have MinLOD 0, MaxLOD `D3D12_FLOAT32_MAX` and no LOD bias. A console MAX_LOD of
/// 12 or more is taken as unclamped: it covers every level of a 4096-texel texture.
pub const BANK_MIN_FULL_LOD: f32 = 12.0;

/// The bank register holding `s`, or why `s` is not in the bank.
pub fn bank_register(s: &StaticSampler) -> Result<u32, String> {
    let filter = BANK_FILTERS
        .iter()
        .position(|&(f, a)| f == s.filter && a == s.max_anisotropy)
        .ok_or_else(|| format!("filter 0x{:x} (anisotropy {})", s.filter, s.max_anisotropy))?;
    if s.address[1] != s.address[0] || s.address[2] != s.address[0] {
        return Err(format!("address modes {:?} differ", s.address));
    }
    let border = if s.address[0] == 4 { s.border } else { 0 };
    let address = BANK_ADDRESSES
        .iter()
        .position(|&a| a == (s.address[0], border))
        .ok_or_else(|| format!("address mode {}", s.address[0]))?;
    if s.mip_lod_bias != 0.0 {
        return Err(format!("LOD bias {}", s.mip_lod_bias));
    }
    if s.min_lod != 0.0 || s.max_lod < BANK_MIN_FULL_LOD {
        return Err(format!("LOD range {}..{}", s.min_lod, s.max_lod));
    }
    Ok((filter * BANK_ADDRESSES.len() + address) as u32)
}

#[cfg(test)]
mod tests {
    use super::*;

    // Words assembled from the field table above (Mesa gfx10-rsrc.json), not from this decoder.
    fn word0(cx: u32, cy: u32, cz: u32) -> u32 {
        cx | (cy << 3) | (cz << 6)
    }
    fn word2(mag: u32, min: u32, mip: u32) -> u32 {
        (mag << 20) | (min << 22) | (mip << 26)
    }
    const MAX_LOD_15: u32 = 0xf00 << 12;

    #[test]
    fn linear_wrap() {
        let s = decode_sampler([word0(0, 0, 0), MAX_LOD_15, word2(1, 1, 2), 0]).unwrap();
        assert_eq!(s.filter, 0x15); // D3D12_FILTER_MIN_MAG_MIP_LINEAR
        assert_eq!(s.address, [1, 1, 1]);
        assert_eq!(s.max_lod, 15.0);
        assert_eq!(s.comparison, 1);
    }

    #[test]
    fn point_clamp_no_mips() {
        let s = decode_sampler([word0(2, 2, 2), 0x100 | MAX_LOD_15, word2(0, 0, 0), 0]).unwrap();
        assert_eq!(s.filter, 0); // D3D12_FILTER_MIN_MAG_MIP_POINT
        assert_eq!(s.address, [3, 3, 3]);
        assert_eq!((s.min_lod, s.max_lod), (1.0, 1.0)); // no mip filter: MIN_LOD only
    }

    #[test]
    fn mixed_modes_bias_border() {
        // CLAMP_X mirror, CLAMP_Y border, CLAMP_Z mirror-once; bias -1.5; opaque white border.
        let s = decode_sampler([
            word0(1, 6, 3),
            MAX_LOD_15,
            word2(1, 0, 1) | (0x3e80 & 0x3fff),
            2 << 30,
        ])
        .unwrap();
        assert_eq!(s.address, [2, 4, 5]);
        assert_eq!(s.filter, 0x04); // MIN_POINT_MAG_LINEAR_MIP_POINT
        assert_eq!(s.mip_lod_bias, -1.5);
        assert_eq!(s.border, 2);
    }

    #[test]
    fn anisotropic_and_reduction() {
        let s = decode_sampler([
            word0(0, 0, 0) | (4 << 9) | (2 << 29),
            MAX_LOD_15,
            word2(3, 3, 2),
            0,
        ])
        .unwrap();
        assert_eq!(s.filter, 0x55 | (3 << 7)); // MAXIMUM_ANISOTROPIC
        assert_eq!(s.max_anisotropy, 16);
        // aniso filter at 1x is bilinear
        let s = decode_sampler([word0(0, 0, 0), MAX_LOD_15, word2(3, 3, 2), 0]).unwrap();
        assert_eq!(s.filter, 0x15);
        assert_eq!(s.max_anisotropy, 1);
    }

    #[test]
    fn comparison_function() {
        let s =
            decode_sampler([word0(2, 2, 2) | (3 << 12), MAX_LOD_15, word2(1, 1, 1), 0]).unwrap();
        assert_eq!(s.comparison, 4); // D3D12_COMPARISON_FUNC_LESS_EQUAL
    }

    #[test]
    fn unnormalized() {
        assert!(decode_sampler([word0(2, 2, 2) | (1 << 15), 0, word2(0, 0, 0), 0]).is_err());
    }

    #[test]
    fn refused_fields() {
        assert!(decode_sampler([word0(4, 0, 0), 0, 0, 0]).is_err()); // half border
        assert!(decode_sampler([word0(7, 0, 0), 0, 0, 0]).is_err()); // mirror once border
        assert!(decode_sampler([1 << 20, 0, 0, 0]).is_err()); // degamma
        assert!(decode_sampler([word0(6, 6, 6), 0, 0, 3 << 30]).is_err()); // register border
        // a register border color is harmless without a border address mode
        assert!(decode_sampler([word0(0, 0, 0), 0, 0, 3 << 30]).is_ok());
    }

    #[test]
    fn bank() {
        let linear_wrap = decode_sampler([word0(0, 0, 0), MAX_LOD_15, word2(1, 1, 2), 0]).unwrap();
        assert_eq!(bank_register(&linear_wrap), Ok(3 * 7));
        let point_clamp = decode_sampler([word0(2, 2, 2), 0xc00 << 12, word2(0, 0, 1), 0]).unwrap();
        assert_eq!(bank_register(&point_clamp), Ok(2));
        let white_border =
            decode_sampler([word0(6, 6, 6), MAX_LOD_15, word2(1, 1, 1), 2 << 30]).unwrap();
        assert_eq!(bank_register(&white_border), Ok(2 * 7 + 6));
        let aniso16 =
            decode_sampler([word0(1, 1, 1) | (4 << 9), MAX_LOD_15, word2(3, 3, 2), 0]).unwrap();
        assert_eq!(bank_register(&aniso16), Ok(7 * 7 + 1));
        // outside the bank
        let mixed = decode_sampler([word0(6, 6, 0), MAX_LOD_15, word2(1, 1, 2), 0]).unwrap();
        assert!(bank_register(&mixed).is_err());
        let biased =
            decode_sampler([0, MAX_LOD_15, word2(1, 1, 2) | (0x3f80 & 0x3fff), 0]).unwrap();
        assert!(bank_register(&biased).is_err());
        let no_mips = decode_sampler([0, MAX_LOD_15, word2(1, 1, 0), 0]).unwrap();
        assert!(bank_register(&no_mips).is_err());
    }
}
