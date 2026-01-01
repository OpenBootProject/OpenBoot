# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""s2a: vertex-stage model of the host interpreter (a SIMDGROUP of up to 32 VERTICES runs one vertex program), docs/VERTEX.md.

As interp/frag.py: the ids below live in VOPS, a table of their own; only a VertMachine looks into it. The compute subset (its ALU ids: 3312 fmul, 1020 fadd, 2212 ffma, 10605, 13582 loads ...) is shared.

Model of what the captured vertex programs do (code/8fa00e6ba853a9fe .. code/4e5e44df53aa4cdc, black-box dis; `vs_main` of obcap_render.h reads `Vtx v[vertex_id]`, 0x30 bytes per vertex):
    14980 R, SR_VERTEXID                the vertex index of the lane
    11721 Rp(pair) = U0/8 + vid * #stride   (imadd32 form: `op11721 R0_R1, #0x1000000, R0, #0x10, #0x30, U0/8, #0x0`): the address of the vertex record; the vertex buffer base is the 64-bit uniform
    13588 / 13570  Rq = 16 / 8 bytes at (address pair) + #offset: the device load of an attribute (`lddev`); the byte offset is the 7th operand (#0x0, #0x10, #0x20 in the captures)
    612   U<k>/4 = R                    the copy of a result into a stage-output staging register (per lane; token in the flags word, which the black box cannot encode: E21.1)
    17766 uvst: output #index of the vertex := U<k>   (`op17766 #mask, #index, Uk/4, #wait`): recorded in m.outputs[lane][index] as the 32 float bits
The output index order is the one of the captured block (position = 0..3, varyings after it in the order of the block).
"""
from . import fp
from .errors import Unsupported
from .insn import Insn
from .machine import Group, LANES, M32, Machine, OPS, SimdGroup

VOPS = {}


def vop(*ids):
    def deco(fn):
        for i in ids:
            VOPS[i] = fn
        return fn
    return deco


def _imm(ins, i):
    k, v = ins.ops[i]
    if k != '#':
        raise Unsupported(ins.op, 'operand %d is not an immediate' % i)
    return v


class VertSimd(SimdGroup):
    def __init__(self, group, idx):
        SimdGroup.__init__(self, group, idx)
        self.ureg = {}                  # stage-output staging register n -> per-lane list of 32-bit values

    def sr(self, name, lane):
        if name == 'SR_VERTEXID':
            v = self.mach.vids
            return v[lane] if lane < len(v) else 0
        if name == 'SR_INSTID':                       # gaps: the instance index without the base instance (r3_baseinst)
            v = getattr(self.mach, 'iids', None) or []
            return v[lane] if lane < len(v) else 0
        return SimdGroup.sr(self, name, lane)

    def step(self):
        m = self.mach
        ins = m.at[self.pc]
        fn = VOPS.get(ins.op)
        if fn is None:
            return SimdGroup.step(self)
        self.pc_insn = self.pc
        self.cur = ins
        self.pc += ins.length
        self.steps += 1
        self.wlog = []
        fn(self, ins)
        self.finish_insn()


class VertMachine(Machine):
    def __init__(self, code, vids, vbuf_base, vbuf, strict=True):
        n = len(vids)
        if not 1 <= n <= LANES:
            raise ValueError('1..32 vertices per run')
        Machine.__init__(self, code, grid=(n, 1, 1), local=(n, 1, 1), strict=strict)
        self.vids = list(vids)
        self.vbuf_base = vbuf_base
        ba = self.mem.map(vbuf_base, len(vbuf))
        ba[:] = vbuf
        self.U[0] = vbuf_base & M32
        self.U[1] = vbuf_base >> 32
        self.outputs = [dict() for _ in range(n)]

    def run_group(self, gid):
        g = Group(self, gid)
        g.simds = [VertSimd(g, 0)]
        g.simds[0].run()
        self.simds_done.extend(g.simds)


@vop(11721)
def imadd_addr(sg, ins):
    """Rp = U/8 base + R * #stride (64-bit result in the pair)"""
    kd, nd = ins.ops[0]
    if kd != 'Rx2':
        raise Unsupported(11721, 'destination kind %s (a register pair)' % kd)
    vid, _ = sg.rs(ins, 2)
    stride = _imm(ins, 4)
    kb, nb = ins.ops[5]
    if kb != 'U/8':
        raise Unsupported(11721, 'base operand kind %s (the 64-bit uniform U0/8 of the vertex buffer)' % kb)
    base = sg.mach.uniform64(nb)
    addr = [(base + vid[l] * stride) & ((1 << 64) - 1) for l in range(LANES)]
    sg.wr(Insn(11721, [('R', nd)]), 0, [a & M32 for a in addr])
    sg.wr(Insn(11721, [('R', nd + 1)]), 0, [a >> 32 for a in addr])


def _load(sg, ins, nbytes):
    kd, nd = ins.ops[0]
    ka, na = ins.ops[3]
    if ka != 'Rx2':
        raise Unsupported(ins.op, 'address operand kind %s (a register pair)' % ka)
    mod = ins.ops[4][1]
    off = _imm(ins, 6)
    lo, hi = sg.rs(Insn(ins.op, [('R', na)]), 0, modpos=False)[0], sg.rs(Insn(ins.op, [('R', na + 1)]), 0, modpos=False)[0]
    if mod & 0x10:
        sg._drops += [('R', na), ('R', na + 1)]
    words = nbytes // 4
    out = [[0] * words for _ in range(LANES)]
    for l in range(LANES):
        if sg.mask >> l & 1 and l < len(sg.mach.vids):
            a = (lo[l] | hi[l] << 32) + off
            data = sg.mach.mem.read(a, nbytes)
            out[l] = [int.from_bytes(data[4 * k:4 * k + 4], 'little') for k in range(words)]
    for k in range(words):
        sg.wr(Insn(ins.op, [('R', nd + k)]), 0, [out[l][k] for l in range(LANES)])


@vop(13588)
def lddev128(sg, ins):
    if ins.ops[0][0] != 'Rx4':
        raise Unsupported(13588, 'destination kind %s (a register quad)' % ins.ops[0][0])
    _load(sg, ins, 16)


@vop(13570)
def lddev64(sg, ins):
    if ins.ops[0][0] != 'Rx2':
        raise Unsupported(13570, 'destination kind %s (a register pair)' % ins.ops[0][0])
    _load(sg, ins, 8)


@vop(612)
def copy_to_u(sg, ins):
    kd, nd = ins.ops[0]
    if not kd.startswith('U/'):
        raise Unsupported(612, 'destination kind %s (this model has the stage-output copy U <- R only)' % kd)
    v, _ = sg.rs(ins, 3)
    sg.ureg[nd] = list(v)


@vop(17766)
def uvst(sg, ins):
    idx = _imm(ins, 1)
    kd, nd = ins.ops[2]
    if not kd.startswith('U/') or nd not in sg.ureg:
        raise Unsupported(17766, 'source U%s was not written by a copy before this uvst' % nd)
    for l in range(len(sg.mach.vids)):
        if sg.mask >> l & 1:
            sg.mach.outputs[l][idx] = sg.ureg[nd][l] & M32


def run(listing_lines, vids, vbuf_base, vbuf, strict=True):
    from . import textasm
    prog = textasm.load(list(listing_lines))
    m = VertMachine(prog, vids, vbuf_base, vbuf, strict)
    m.run()
    return m
