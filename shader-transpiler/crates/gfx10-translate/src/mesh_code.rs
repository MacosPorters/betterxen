//! Inline RDNA constant data addressed by the mesh shader's PC.
use crate::{Inst, Operand, Unsupported};
use std::collections::BTreeSet;

/// Keep code-relative pointers distinct from other addresses in the generated shader.
pub(crate) const CODE_SEGMENT: u32 = 0x4258_0000;

#[derive(Default)]
pub(crate) struct MeshCode {
    pub start: usize,
    pub data: Vec<u32>,
    pub relocations: BTreeSet<usize>,
    pub loads: BTreeSet<usize>,
}

fn immediate(op: &Operand) -> Option<u32> {
    match *op {
        Operand::Int(v) => Some(v as u32),
        Operand::Literal(v) => Some(v),
        _ => None,
    }
}

fn last_vector_write(insts: &[Inst], reg: u16) -> Option<(usize, &Inst)> {
    insts.iter().enumerate().rfind(|(_, inst)| {
        inst.ops
            .first()
            .and_then(Operand::vgpr)
            .is_some_and(|(base, count)| (base..base + u16::from(count)).contains(&reg))
    })
}

fn last_scalar_write(insts: &[Inst], reg: u16) -> Option<(usize, &Inst)> {
    insts.iter().enumerate().rfind(|(_, inst)| {
        inst.ops
            .first()
            .and_then(Operand::sgpr)
            .is_some_and(|(n, count)| (n..n + u16::from(count)).contains(&reg))
    })
}

impl MeshCode {
    pub fn inspect(words: &[u32], insts: &[Inst]) -> Result<Self, Unsupported> {
        let Some(end) = insts.last().map(|last| last.at + last.words.len()) else {
            return Ok(Self::default());
        };
        let mut code = Self {
            start: end,
            ..Self::default()
        };
        let mut scalar_adds = BTreeSet::new();
        for (index, pc) in insts
            .iter()
            .enumerate()
            .filter(|(_, i)| i.name == "s_getpc_b64")
        {
            let invalid = || Unsupported(format!("unrecognized code-relative address in '{pc}'"));
            let (reg, _) = pc.ops[0].sgpr().ok_or_else(invalid)?;
            let lo = Operand::Sgpr { n: reg, count: 1 };
            let hi = Operand::Sgpr {
                n: reg + 1,
                count: 1,
            };
            let add = insts.get(index + 1).ok_or_else(invalid)?;
            let carry = insts.get(index + 2).ok_or_else(invalid)?;
            if add.name != "s_add_u32"
                || add.ops[..2] != [lo.clone(), lo]
                || carry.name != "s_addc_u32"
                || carry.ops != [hi.clone(), hi, Operand::Int(0)]
            {
                return Err(invalid());
            }
            let base =
                u32::try_from(add.at.checked_mul(4).ok_or_else(invalid)?).map_err(|_| invalid())?;
            let delta = immediate(&add.ops[2]).ok_or_else(invalid)?;
            let addr = base.checked_add(delta).ok_or_else(invalid)?;
            if addr & 3 != 0 || !(end..words.len()).contains(&(addr as usize / 4)) {
                return Err(invalid());
            }
            code.relocations.insert(pc.at);
            scalar_adds.insert(add.at);
        }
        if code.relocations.is_empty() {
            return Ok(code);
        }
        code.data = words[end..].to_vec();
        for (index, load) in insts
            .iter()
            .enumerate()
            .filter(|(_, i)| i.name == "global_load_dword" && i.ops.last() == Some(&Operand::Off))
        {
            let invalid = || Unsupported(format!("unrecognized code-relative load in '{load}'"));
            let (reg, _) = load.ops[1].vgpr().ok_or_else(invalid)?;
            let (low_index, low) = last_vector_write(&insts[..index], reg).ok_or_else(invalid)?;
            let (high_index, high) =
                last_vector_write(&insts[..index], reg + 1).ok_or_else(invalid)?;
            if load.mods.offset != 0
                || low.name != "v_add_co_u32"
                || high.name != "v_add_co_ci_u32_e64"
                || low_index >= high_index
                || high.ops[2] != Operand::Int(0)
                || low.ops[1] != high.ops[4]
            {
                return Err(invalid());
            }
            let scalar = low.ops[2..]
                .iter()
                .find_map(Operand::sgpr)
                .ok_or_else(invalid)?
                .0;
            if high.ops[3].sgpr().map(|(n, _)| n) != Some(scalar + 1) {
                return Err(invalid());
            }
            let (_, last_scalar) =
                last_scalar_write(&insts[..low_index], scalar).ok_or_else(invalid)?;
            if !scalar_adds.contains(&last_scalar.at) {
                return Err(invalid());
            }
            code.loads.insert(load.at);
        }
        for (index, load) in insts
            .iter()
            .enumerate()
            .filter(|(_, i)| i.name == "s_load_dword")
        {
            let Some((reg, 2)) = load.ops[1].sgpr() else {
                continue;
            };
            let Some((low_index, low)) = last_scalar_write(&insts[..index], reg) else {
                continue;
            };
            let Some((high_index, high)) = last_scalar_write(&insts[..index], reg + 1) else {
                continue;
            };
            if low.name != "s_add_u32"
                || high.name != "s_addc_u32"
                || high_index != low_index + 1
                || high.ops[1] != Operand::Int(0)
                || load.ops[2] != Operand::Special("null")
            {
                continue;
            }
            let Some((base, 1)) = low.ops[2].sgpr() else {
                continue;
            };
            if high.ops[2].sgpr() != Some((base + 1, 1)) {
                continue;
            }
            let Some((_, origin)) = last_scalar_write(&insts[..low_index], base) else {
                continue;
            };
            if scalar_adds.contains(&origin.at) {
                code.loads.insert(load.at);
            }
        }
        if code.loads.is_empty() {
            return Err(Unsupported(
                "unused code-relative address in mesh shader".into(),
            ));
        }
        Ok(code)
    }
}
