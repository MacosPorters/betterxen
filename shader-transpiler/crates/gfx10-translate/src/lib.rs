//! Track D: BetterXen's own GFX10.3 (RDNA 2) shader translator (roadmap, Picture stage).
//!
//! Console vertex and pixel shaders carry RDNA 2 machine code; the host layer needs DXIL. This crate
//! translates mechanically, one rule per instruction, with registers as variables:
//!
//! 1. [`container`]: the stage code inside a console container.
//! 2. [`decode`]: code words to instructions, with names from the generated [`opcodes`] tables.
//! 3. [`translate`]: instructions to HLSL, through family tables plus specific rules. The public
//!    DXC compiles that HLSL to DXIL.
//! 4. [`coverage`]: which instructions block the most shaders in a local folder.
//!
//! The Python prototype it ports, `scripts/console-shader/translate.py`, stays as the reference
//! for identical output. Next steps (handoff issues): more instruction families, control flow as
//! numbered blocks, texture and sampler forms, and translation inside `bx_shader_bridge.dll` at
//! first draw. See this crate's README.

pub mod container;
pub mod coverage;
pub mod decode;
pub mod inflate;
#[rustfmt::skip]
pub mod opcodes;
pub mod sampler;
mod shader_code;
pub mod translate;

pub use decode::{Format, Inst, Operand, decode};
pub use translate::{
    ComputeTranslation, MeshTranslation, RootKind, RootLayout, RootParameter, Stage, Translation,
    Unsupported, translate_compute_rooted, translate_mesh_pair_rooted, translate_pair,
    translate_pair_rooted,
};

/// The `[numthreads]` and outputs (most vertices, most primitives) of a console mesh shader
/// container, from its `PSV0` part. Refused unless it is a mesh shader writing triangles.
pub fn mesh_shape(ms: &[u8]) -> Result<([u32; 3], u32, u32), Unsupported> {
    let (vertices, primitives, triangles) = container::psv0_mesh_outputs(ms)
        .ok_or_else(|| Unsupported("MS: missing mesh outputs in PSV0".to_string()))?;
    if !triangles {
        return Err(Unsupported(
            "MS: output topology other than triangles".to_string(),
        ));
    }
    let numthreads = container::psv0_numthreads(ms)
        .ok_or_else(|| Unsupported("MS: missing [numthreads] in PSV0".to_string()))?;
    Ok((numthreads, vertices, primitives))
}

/// Decodes and translates a mesh shader + pixel shader pipeline given as console containers
/// (the mesh shader's `PSV0` part gives its group size and outputs), with the layout of the
/// pipeline's root signature when the caller knows it.
pub fn translate_mesh_blobs_rooted(
    ms: &[u8],
    ps: &[u8],
    root: Option<&RootLayout>,
) -> Result<MeshTranslation, Unsupported> {
    let (numthreads, vertices, primitives) = mesh_shape(ms)?;
    let words = |blob: &[u8], what: &str| {
        container::code_words(blob).map_err(|e| Unsupported(format!("{what}: {e}")))
    };
    let ms_words = words(ms, "MS")?;
    let msi = decode(&ms_words).map_err(|e| Unsupported(format!("MS decode: {e}")))?;
    let mut mt = translate::Translator::with_mesh(numthreads, vertices, primitives, root.cloned());
    mt.ms_clip_distances = container::mesh_clip_distances(ms);
    mt.shader_code = shader_code::ShaderCode::inspect(&ms_words, &msi)?;
    mt.run(&msi)?;
    let (psi, ps_code) = if ps.is_empty() {
        (None, shader_code::ShaderCode::default())
    } else {
        let ps_words = words(ps, "PS")?;
        let insts = decode(&ps_words).map_err(|e| Unsupported(format!("PS decode: {e}")))?;
        let code = shader_code::ShaderCode::inspect(&ps_words, &insts)?;
        (Some(insts), code)
    };
    translate::finish_mesh_pair(&mut mt, psi.as_deref(), ps_code, root)
}

/// Decodes and translates a compute shader blob (console `DXBC` container with `PSV0` and
/// `ACCC`/`XBCH`, or raw code with explicit `numthreads`).
pub fn translate_compute_blob_rooted(
    cs: &[u8],
    numthreads_override: Option<[u32; 3]>,
    root: Option<&RootLayout>,
) -> Result<ComputeTranslation, Unsupported> {
    let words = container::code_words(cs).map_err(|e| Unsupported(format!("CS: {e}")))?;
    let numthreads = numthreads_override
        .or_else(|| container::psv0_numthreads(cs))
        .ok_or_else(|| Unsupported("CS: missing [numthreads] in PSV0".to_string()))?;
    let insts = decode(&words).map_err(|e| Unsupported(format!("CS decode: {e}")))?;
    let code = shader_code::ShaderCode::inspect(&words, &insts)?;
    translate::translate_compute_with_code(&insts, numthreads, root, code)
}

/// Decodes and translates a VS/PS pair given as console containers or raw code blobs.
pub fn translate_blobs(vs: &[u8], ps: &[u8]) -> Result<Translation, Unsupported> {
    let words = |blob: &[u8], what: &str| {
        container::code_words(blob).map_err(|e| Unsupported(format!("{what}: {e}")))
    };
    let vs_words = words(vs, "VS")?;
    let ps_words = words(ps, "PS")?;
    let vs = decode(&vs_words).map_err(|e| Unsupported(format!("VS decode: {e}")))?;
    let ps = decode(&ps_words).map_err(|e| Unsupported(format!("PS decode: {e}")))?;
    let vs_code = shader_code::ShaderCode::inspect(&vs_words, &vs)?;
    let ps_code = shader_code::ShaderCode::inspect(&ps_words, &ps)?;
    translate::translate_pair_with_code(&vs, &ps, None, vs_code, ps_code)
}

/// As `translate_blobs`, given the layout of the pipeline's root signature.
pub fn translate_blobs_rooted(
    vs: &[u8],
    ps: &[u8],
    root: &RootLayout,
) -> Result<Translation, Unsupported> {
    let words = |blob: &[u8], what: &str| {
        container::code_words(blob).map_err(|e| Unsupported(format!("{what}: {e}")))
    };
    let vs_words = words(vs, "VS")?;
    let ps_words = words(ps, "PS")?;
    let vs = decode(&vs_words).map_err(|e| Unsupported(format!("VS decode: {e}")))?;
    let ps = decode(&ps_words).map_err(|e| Unsupported(format!("PS decode: {e}")))?;
    let vs_code = shader_code::ShaderCode::inspect(&vs_words, &vs)?;
    let ps_code = shader_code::ShaderCode::inspect(&ps_words, &ps)?;
    translate::translate_pair_with_code(&vs, &ps, Some(root), vs_code, ps_code)
}
