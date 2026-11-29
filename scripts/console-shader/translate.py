#!/usr/bin/env python3
"""Experimental RDNA 2 (gfx1030) -> HLSL translator for straight-line console VS/PS pairs.

Input: the GPU instruction blobs of a deserialized console graphics pipeline (VS and PS).
Output, in --out: <vs>_<ps>.vs.hlsl / .ps.hlsl, compiled .vs.dxil / .ps.dxil (when --dxc is
given), and <vs>_<ps>.il, the input layout the shim creates the host pipeline with.

Model (inferences from the console compiler's listings and the target build's code; see the
first-frame notes):
  * Code starts after a header of 12-byte `v_nop` + literal records (VOP3 word top half 0xD580).
  * VS user data: s[0:1] = vertex-buffer descriptor table (16-byte V#s), s2 = base vertex.
    Both stages: s8 = 32-bit pointer to root parameter 0's descriptor table (32-byte entries).
  * A buffer V# loaded from the root table is a constant buffer; an 8-dword T# is a texture.
  * PS v0:v1 are barycentrics; `v_interp_p1/p2 ... attrN.c` is attribute N, component c.
  * VS `exp paramN` pairs with PS `attrN`; `exp pos0` is the position.
HLSL resources use register space 100 (+ root parameter index); the shim widens each title root
signature with overlapping ranges in that space so table entry k is register k.

Only straight-line code with the instructions below is accepted; anything else fails loudly.
"""
import argparse
import json
import os
import re
import struct
import subprocess
import sys

LLVM_MC = os.environ.get("LLVM_MC", "/opt/homebrew/opt/llvm/bin/llvm-mc")

DXGI = {"R32_UINT": 42, "R32G32_UINT": 17, "R32G32B32_UINT": 7, "R32G32B32A32_UINT": 3,
        "R8G8B8A8_UNORM": 28, "R16G16_FLOAT": 34, "R16G16B16A16_FLOAT": 10, "R32G32_FLOAT": 16}
TBUF_FMT = {"BUF_FMT_8_8_8_8_UNORM": ("R8G8B8A8_UNORM", 4, "float"),
            "BUF_FMT_16_16_FLOAT": ("R16G16_FLOAT", 2, "float"),
            "BUF_FMT_16_16_16_16_FLOAT": ("R16G16B16A16_FLOAT", 4, "float"),
            "BUF_FMT_32_32_FLOAT": ("R32G32_FLOAT", 2, "float")}


class Unsupported(Exception):
    pass


def code_words(blob):
    off = 0
    while off + 12 <= len(blob) and struct.unpack_from("<I", blob, off)[0] >> 16 == 0xD580:
        off += 12
    return blob[off:]


def disassemble(blob):
    body = code_words(blob)
    text = " ".join("0x%02x" % b for b in body)
    r = subprocess.run([LLVM_MC, "--disassemble", "-arch=amdgcn", "-mcpu=gfx1030"], input=text,
                       capture_output=True, text=True)
    out = []
    for line in r.stdout.splitlines():
        line = line.split(";")[0].strip()
        if not line or line.startswith("."):
            continue
        out.append(line)
        if line == "s_endpgm":
            break
    if "s_endpgm" not in out:
        raise Unsupported("no s_endpgm in decoded code")
    return out


def split_ops(rest):
    ops, depth, cur = [], 0, ""
    for ch in rest:
        if ch in "[(":
            depth += 1
        elif ch in "])":
            depth -= 1
        if ch == "," and depth == 0:
            ops.append(cur.strip())
            cur = ""
        else:
            cur += ch
    if cur.strip():
        ops.append(cur.strip())
    return ops


def reg_range(op):
    m = re.fullmatch(r"([sv])\[(\d+):(\d+)\]", op)
    if m:
        return m.group(1), int(m.group(2)), int(m.group(3))
    m = re.fullmatch(r"([sv])(\d+)", op)
    if m:
        return m.group(1), int(m.group(2)), int(m.group(2))
    return None


class Translator:
    def __init__(self, stage):
        self.stage = stage
        self.lines = []
        self.sprov = {}        # sgpr -> provenance tuple
        self.cbs = set()       # table indices used as constant buffers
        self.textures = set()
        self.inputs = []       # VS: (semantic index, fmt, slot, offset, ncomp, kind)
        self.attrs = set()     # PS attribute indices read
        self.exports = {}      # name -> list of 4 expressions
        self.used_v = set()
        self.used_s = set()

    # ---- operands -------------------------------------------------------------
    def src(self, op, as_float=False):
        """HLSL expression (uint) for a 32-bit source operand."""
        neg = False
        if op.startswith("-"):
            neg, op = True, op[1:]
        m = re.fullmatch(r"neg\((.+)\)", op)
        if m:
            neg, op = True, m.group(1)
        r = reg_range(op)
        if r and r[1] == r[2]:
            kind, n, _ = r
            (self.used_v if kind == "v" else self.used_s).add(n)
            e = "%s%d" % (kind, n)
        elif re.fullmatch(r"-?\d+\.\d+", op):
            e = "asuint(%sf)" % op
        elif re.fullmatch(r"0x[0-9a-fA-F]+", op):
            e = "0x%xu" % int(op, 16)
        elif re.fullmatch(r"-?\d+", op):
            v = int(op)
            e = "%du" % (v & 0xFFFFFFFF)
        else:
            raise Unsupported("operand %r" % op)
        if neg:
            e = "(asuint(-asfloat(%s)))" % e
        return "asfloat(%s)" % e if as_float else e

    def dst(self, op):
        r = reg_range(op)
        if not r or r[1] != r[2]:
            raise Unsupported("destination %r" % op)
        (self.used_v if r[0] == "v" else self.used_s).add(r[1])
        return "%s%d" % (r[0], r[1])

    def emit(self, s):
        self.lines.append("    " + s)

    # ---- instructions -----------------------------------------------------------
    def run(self, insts):
        ignore = re.compile(r"^(s_waitcnt|s_clause|s_inst_prefetch|s_setprio|s_nop|s_wqm_b64|s_endpgm|v_nop)\b")
        for line in insts:
            if ignore.match(line):
                continue
            parts = line.split(None, 1)
            op, rest = parts[0], parts[1] if len(parts) > 1 else ""
            mods = ""
            ops = split_ops(rest)
            # modifiers after operands (e.g. "0 idxen offset:12", "dmask:0xf dim:...")
            handler = getattr(self, "i_" + op, None)
            if handler is None:
                raise Unsupported("instruction %r" % line)
            handler(ops, line)

    def exec_write(self, ops):
        return ops and ops[0].startswith("exec")

    def i_s_mov_b32(self, ops, line):
        if ops[0] == "m0":
            return
        r = reg_range(ops[0])
        s = reg_range(ops[1])
        if s and s[0] == "s":
            self.sprov[r[1]] = self.sprov.get(s[1], ("sgpr", s[1]))
        else:
            self.sprov[r[1]] = ("imm", int(self.src(ops[1]).rstrip("u"), 0))
        self.emit("%s = %s;" % (self.dst(ops[0]), self.src(ops[1])))

    def i_s_mov_b64(self, ops, line):
        if ops[0] == "exec" or ops[1] == "exec":
            return
        d = reg_range(ops[0])
        s = reg_range(ops[1])
        if s:
            self.sprov[d[1]] = self.sprov.get(s[1], ("sgpr", s[1]))
            self.sprov[d[1] + 1] = self.sprov.get(s[1] + 1, ("sgpr", s[1] + 1))
        else:
            v = int(ops[1], 0)
            self.sprov[d[1]] = ("imm", v & 0xFFFFFFFF)
            self.sprov[d[1] + 1] = ("imm", (v >> 32) & 0xFFFFFFFF)

    def i_s_bfe_u32(self, ops, line):
        pass   # masks the high half of a copied table pointer; provenance is unchanged

    def table_of(self, base):
        b = reg_range(base)
        p = self.sprov.get(b[1], ("sgpr", b[1]))
        if p == ("sgpr", 0) and self.stage == "vs":
            return "vbtable"
        if p == ("sgpr", 8):
            return "root0"
        raise Unsupported("descriptor load from %r (provenance %r)" % (base, p))

    def smem_load(self, ops, line, ndw):
        d = reg_range(ops[0])
        table = self.table_of(ops[1])
        off = 0 if ops[2] == "null" else int(ops[2], 0)
        if table == "vbtable":
            prov = ("vb", off // 16)
        elif ndw == 4:
            prov = ("cb", off // 32)
        elif ndw == 8:
            prov = ("tex", off // 32)
        else:
            raise Unsupported(line)
        for i in range(ndw):
            self.sprov[d[1] + i] = prov

    def i_s_load_dwordx4(self, ops, line):
        self.smem_load(ops, line, 4)

    def i_s_load_dwordx8(self, ops, line):
        self.smem_load(ops, line, 8)

    def s_buffer_load(self, ops, line, ndw):
        d = reg_range(ops[0])
        desc = reg_range(ops[1])
        p = self.sprov.get(desc[1])
        if not p or p[0] != "cb":
            raise Unsupported("s_buffer_load from %r" % (p,))
        cb = p[1]
        self.cbs.add(cb)
        off = 0 if ops[2] == "null" else int(ops[2], 0)
        for i in range(ndw):
            word = off // 4 + i
            self.sprov[d[1] + i] = ("cbword", cb, word)
            self.emit("s%d = cb%d_word(%d);" % (d[1] + i, cb, word))
            self.used_s.add(d[1] + i)

    def i_s_buffer_load_dword(self, ops, line):
        self.s_buffer_load(ops, line, 1)

    def i_s_buffer_load_dwordx2(self, ops, line):
        self.s_buffer_load(ops, line, 2)

    def i_s_buffer_load_dwordx4(self, ops, line):
        self.s_buffer_load(ops, line, 4)

    def i_s_buffer_load_dwordx8(self, ops, line):
        self.s_buffer_load(ops, line, 8)

    def i_s_buffer_load_dwordx16(self, ops, line):
        self.s_buffer_load(ops, line, 16)

    # vertex fetch -> input layout element
    def vb_slot(self, op):
        p = self.sprov.get(reg_range(op)[1])
        if not p or p[0] != "vb":
            raise Unsupported("vertex fetch through %r" % (p,))
        return p[1]

    def fetch(self, ops, line, ncomp, fmt, kind):
        if "idxen" not in line or "offen" in line:
            raise Unsupported(line)
        d = reg_range(ops[0])
        slot = self.vb_slot(ops[2])
        m = re.search(r"offset:(\d+)", line)
        off = int(m.group(1)) if m else 0
        sem = len(self.inputs)
        self.inputs.append((sem, fmt, slot, off, ncomp, kind))
        comps = "xyzw"
        for i in range(d[2] - d[1] + 1):
            src = "in%d.%s" % (sem, comps[i])
            self.emit("v%d = %s;" % (d[1] + i, "asuint(%s)" % src if kind == "float" else src))
            self.used_v.add(d[1] + i)

    def i_buffer_load_dword(self, ops, line):
        self.fetch(ops, line, 1, "R32_UINT", "uint")

    def i_buffer_load_dwordx2(self, ops, line):
        self.fetch(ops, line, 2, "R32G32_UINT", "uint")

    def i_buffer_load_dwordx3(self, ops, line):
        self.fetch(ops, line, 3, "R32G32B32_UINT", "uint")

    def i_buffer_load_dwordx4(self, ops, line):
        self.fetch(ops, line, 4, "R32G32B32A32_UINT", "uint")

    def i_tbuffer_load_format_xyzw(self, ops, line):
        m = re.search(r"format:\[(\w+)\]", line)
        if not m or m.group(1) not in TBUF_FMT:
            raise Unsupported(line)
        fmt, n, kind = TBUF_FMT[m.group(1)]
        self.fetch(ops, line, 4, fmt, kind)

    # ALU
    def vop2f(self, ops, expr):
        a, b = self.src(ops[1], True), self.src(ops[2], True)
        self.emit("%s = asuint(%s);" % (self.dst(ops[0]), expr % (a, b)))

    def i_v_mul_f32_e32(self, ops, line):
        self.vop2f(ops, "%s * %s")

    i_v_mul_f32_e64 = i_v_mul_f32_e32

    def i_v_add_f32_e32(self, ops, line):
        self.vop2f(ops, "%s + %s")

    i_v_add_f32_e64 = i_v_add_f32_e32

    def i_v_sub_f32_e32(self, ops, line):
        self.vop2f(ops, "%s - %s")

    def i_v_max_f32_e32(self, ops, line):
        self.vop2f(ops, "max(%s, %s)")

    def i_v_min_f32_e32(self, ops, line):
        self.vop2f(ops, "min(%s, %s)")

    def i_v_fmac_f32_e32(self, ops, line):
        d = self.dst(ops[0])
        self.emit("%s = asuint(mad(%s, %s, asfloat(%s)));" % (d, self.src(ops[1], True), self.src(ops[2], True), d))

    def i_v_fma_f32(self, ops, line):
        self.emit("%s = asuint(mad(%s, %s, %s));" % (self.dst(ops[0]), self.src(ops[1], True),
                                                      self.src(ops[2], True), self.src(ops[3], True)))

    def i_v_mov_b32_e32(self, ops, line):
        self.emit("%s = %s;" % (self.dst(ops[0]), self.src(ops[1])))

    def i_v_add_nc_u32_e32(self, ops, line):
        # only the vertex-index computation uses it here; the index itself is the IA's job
        if self.stage == "vs":
            return
        self.emit("%s = %s + %s;" % (self.dst(ops[0]), self.src(ops[1]), self.src(ops[2])))

    def fma_mix(self, ops, line, hi):
        m = re.search(r"op_sel_hi:\[(\d),(\d),(\d)\]", line)
        if "op_sel:" in line or not m:
            raise Unsupported(line)
        srcs = []
        for i, sel in enumerate(m.groups()):
            o = ops[1 + i].split()[0]
            neg = False
            mm = re.fullmatch(r"neg\((.+)\)", o)
            if mm:
                neg, o = True, mm.group(1)
            e = self.src(o)
            f = "f16tof32(%s & 0xffffu)" % e if sel == "1" else "asfloat(%s)" % e
            srcs.append("(-%s)" % f if neg else f)
        d = self.dst(ops[0])
        val = "f32tof16(mad(%s, %s, %s))" % tuple(srcs)
        if hi:
            self.emit("%s = (%s & 0xffffu) | (%s << 16);" % (d, d, val))
        else:
            self.emit("%s = (%s & 0xffff0000u) | %s;" % (d, d, val))

    def i_v_fma_mixlo_f16(self, ops, line):
        self.fma_mix(ops, line, False)

    def i_v_fma_mixhi_f16(self, ops, line):
        self.fma_mix(ops, line, True)

    # PS interpolation
    def i_v_interp_p1_f32_e32(self, ops, line):
        pass

    def i_v_interp_p2_f32_e32(self, ops, line):
        m = re.fullmatch(r"attr(\d+)\.([xyzw])", ops[2])
        if not m:
            raise Unsupported(line)
        n = int(m.group(1))
        self.attrs.add(n)
        self.emit("%s = asuint(attr%d.%s);" % (self.dst(ops[0]), n, m.group(2)))

    def i_image_sample(self, ops, line):
        d = reg_range(ops[0])
        c = reg_range(ops[1])
        t = self.sprov.get(reg_range(ops[2])[1])
        if not t or t[0] != "tex" or "dim:SQ_RSRC_IMG_2D" not in line or "dmask:0xf" not in line:
            raise Unsupported(line)
        self.textures.add(t[1])
        self.used_v.update([c[1], c[1] + 1])
        self.emit("{ float4 r = tex%d.Sample(smp0, float2(asfloat(v%d), asfloat(v%d)));" % (t[1], c[1], c[1] + 1))
        for i in range(4):
            self.emit("  v%d = asuint(r.%s);" % (d[1] + i, "xyzw"[i]))
            self.used_v.add(d[1] + i)
        self.emit("}")

    def i_exp(self, ops, line):
        target = ops[0]
        vals = [o.split()[0] for o in ops[1:5]]
        compr = " compr" in line
        if compr:
            a, b = self.src(vals[0]), self.src(vals[2])
            ex = ["f16tof32(%s & 0xffffu)" % a, "f16tof32(%s >> 16)" % a,
                  "f16tof32(%s & 0xffffu)" % b, "f16tof32(%s >> 16)" % b]
        else:
            ex = ["0.0f" if v == "off" else self.src(v, True) for v in vals]
        self.exports[target] = ex

    # ---- output -----------------------------------------------------------------
    def resources(self):
        out = []
        for cb in sorted(self.cbs):
            out.append("cbuffer CB%d : register(b%d, space100) { uint4 cb%d[256]; };" % (cb, cb, cb))
            out.append("uint cb%d_word(uint w) { return cb%d[w >> 2][w & 3]; }" % (cb, cb))
        for t in sorted(self.textures):
            out.append("Texture2D<float4> tex%d : register(t%d, space100);" % (t, t))
        if self.textures:
            out.append("SamplerState smp0 : register(s0, space100);")
        return out

    def regs(self):
        decl = ["uint v%d = 0;" % n for n in sorted(self.used_v)]
        decl += ["uint s%d = 0;" % n for n in sorted(self.used_s)]
        return ["    " + d for d in decl]


def build_vs(t):
    ins = []
    for sem, fmt, slot, off, n, kind in t.inputs:
        ty = ("float%d" if kind == "float" else "uint%d") % n if n > 1 else ("float" if kind == "float" else "uint")
        ins.append("%s in%d : ATTR%d" % (ty, sem, sem))
    params = sorted(k for k in t.exports if k.startswith("param"))
    outs = ["float4 pos : SV_Position"] + ["float4 %s : PARAM%s" % (p, p[5:]) for p in params]
    src = t.resources()
    src.append("struct VSOut { %s; };" % "; ".join(outs))
    src.append("VSOut main(%s) {" % ", ".join(ins))
    src += t.regs() + t.lines
    src.append("    VSOut o;")
    pos = t.exports.get("pos0")
    if not pos:
        raise Unsupported("VS exports no position")
    src.append("    o.pos = float4(%s);" % ", ".join(pos))
    for p in params:
        src.append("    o.%s = float4(%s);" % (p, ", ".join(t.exports[p])))
    src.append("    return o;\n}")
    return "\n".join(src) + "\n", params


def build_ps(t, vs_params):
    for a in t.attrs:
        if "param%d" % a not in vs_params:
            raise Unsupported("PS reads attr%d that the VS does not export" % a)
    ins = ["float4 pos : SV_Position"] + ["float4 attr%s : PARAM%s" % (p[5:], p[5:]) for p in vs_params]
    if "mrt0" not in t.exports:
        raise Unsupported("PS exports no mrt0")
    src = t.resources()
    src.append("float4 main(%s) : SV_Target0 {" % ", ".join(ins))
    src += t.regs() + t.lines
    src.append("    return float4(%s);\n}" % ", ".join(t.exports["mrt0"]))
    return "\n".join(src) + "\n"


def fnv1a(data):
    h = 1469598103934665603
    for b in data:
        h = ((h ^ b) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return "%016x" % h


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("vs")
    ap.add_argument("ps")
    ap.add_argument("--out", required=True)
    ap.add_argument("--dxc", help="command prefix that runs a Windows dxc.exe (e.g. a wine wrapper)")
    a = ap.parse_args()
    vsb, psb = open(a.vs, "rb").read(), open(a.ps, "rb").read()
    key = "%s_%s" % (fnv1a(vsb), fnv1a(psb))
    vt, pt = Translator("vs"), Translator("ps")
    vt.run(disassemble(vsb))
    pt.run(disassemble(psb))
    vs_src, params = build_vs(vt)
    ps_src = build_ps(pt, params)
    os.makedirs(a.out, exist_ok=True)
    base = os.path.join(a.out, key)
    open(base + ".vs.hlsl", "w").write(vs_src)
    open(base + ".ps.hlsl", "w").write(ps_src)
    with open(base + ".il", "w") as f:
        for sem, fmt, slot, off, n, kind in vt.inputs:
            f.write("ATTR %d %d %d %d\n" % (sem, DXGI[fmt], slot, off))
        for cb in sorted(vt.cbs | pt.cbs):
            f.write("USE CB %d\n" % cb)
        for tex in sorted(vt.textures | pt.textures):
            f.write("USE TEX %d\n" % tex)
    if a.dxc:
        for st, prof in (("vs", "vs_6_0"), ("ps", "ps_6_0")):
            cmd = a.dxc.split() + ["-T", prof, "-E", "main", "-Fo", base + ".%s.dxil" % st, base + ".%s.hlsl" % st]
            r = subprocess.run(cmd, capture_output=True, text=True)
            err = "\n".join(l for l in (r.stdout + r.stderr).splitlines() if "fixme" not in l)
            if r.returncode or not os.path.exists(base + ".%s.dxil" % st):
                sys.exit("dxc failed for %s:\n%s" % (st, err))
    print(key)


if __name__ == "__main__":
    try:
        main()
    except Unsupported as e:
        sys.exit("unsupported: %s" % e)
