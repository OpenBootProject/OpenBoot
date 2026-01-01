# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""s1a: fragment-stage model of the host interpreter (a SIMDGROUP of up to 32 PIXELS runs one fragment program).

Not an addition to the compute subset: the instructions below are registered in FOPS, a table of their own, and only a FragMachine looks into it (the compute interpreter, its
SUBSET.md and the kernel-table oracle are untouched).

Inputs per pixel (what the rasterizer hands the program):
    px, py        integer pixel coordinates          -> SR_TP_IN_GRID_X / _Y (the captured fs_pos reads the pixel position through these, as a u32)
    iw            the interpolated 1/w of the pixel  -> what `itrcoords` (op2550) leaves in its register
    coef[n]       the interpolated value of (varying / w) of slot n (1-based) -> `f32interp` (op2559) #n
    backface      0 / 1                              -> SR_BACKFACE
Model of the perspective interpolation, from the captured fs_vary (ISA reference 7.8 and the DB names): itrcoords R0 = iw; f32rcp R2 = 1 / R0 = w; f32interp Rk = coef[n];
f32mul Rd = Rk * R2 with slot #n = the value of the varying. So the program computes (varying/w) * w; it equals the varying exactly when iw is a power of two, else within an ulp.
`f32rcp` is the correctly rounded reciprocal here (the hardware's precision is not documented: E22.3).

Outputs per pixel: `m.colour[lane]` = the packed 32-bit word `lstcol` stores (r in bits 0..7 for rgba8), `m.prepack[lane]` = the four float values that went into the packs (colour BEFORE
the pack: (r, g, b, a) as Python floats), `m.stores[lane]` = number of lstcol executed, `m.order` = the order of the pixel-order instructions executed (pixwait / lstcol / pixrel / end).
Semantics and sources of every id:
    10256  pack of two fp8 immediate codes: only the five proven codes (0 .25 .5 .75 1.0 -> 0x00 0x10 0x20 0x28 0x30); any other code is Unsupported (E21.2)
    10246  pack of two f32 registers, 10248 register + immediate code, mode #4 = unorm8: round-to-nearest-even of clamp(x, 0, 1) * 255, NaN -> 0 (Metal / Vulkan float -> unorm conversion)
    13971  lstcol: colour store of the packed word to render target 0 (mask #0xf0 = rgba)
    14764 / 14763  pixwait / pixrel: no data effect, recorded in m.order
    12416  16-bit compare of a half register with an immediate into a half (fs_front): `Rd.h = (Rs.h == #cmp) ? code_a : code_b` as fp16 values of the codes; only cc #0xc (equal, as the `isel` op12290
           form), only the five codes. BACKFACE reads 0 for a front face (the source of the capture: `ff ? green : red`)
    10251  pack of two half registers (fp16 values) to unorm8 into a half, mode #4
    1028   f32add with an immediate code (fs_pos: code 0x20 = 0.5, blending: 1 - x = code 0x30 with the negate modifier), 3320 with immediate #1 = x * 2^-6 (fs_pos: / 64; the only captured use, other immediates Unsupported)
    12999  lldcol (blending, r_bl_*): the tile colour of the pixel (m.tile[lane], the packed rgba8 word) into a register; 3184 = the saturating form of the slot-token multiply 3248
           (oracle 2026-11-24: `saturate(in.col)` compiles to op3184, D3D11-PATH D.7)
    926 / 3128  saturating move clamp(x, 0, 1) (oracle texsat: `saturate(t)`), saturating f32setexp (op3320 clamped; oracle texk_alpha)
    14433 / 14432  unpackflt mode #4: the two unorm8 bytes of a 16-bit half -> two f32 (a register pair), or the low byte only (14432: the single form that r_bl_alpha uses for b)
"""
from . import fp, ops  # noqa: F401  (ops registers the compute instructions in OPS)
from .errors import Unsupported
from .insn import Insn
from .machine import Group, LANES, M32, Machine, OPS, SimdGroup

CODES = {0x00: 0.0, 0x10: 0.25, 0x20: 0.5, 0x28: 0.75, 0x30: 1.0}      # E21.2: the five codes with a source value in a capture
FOPS = {}


def fop(*ids):
    def deco(fn):
        for i in ids:
            FOPS[i] = fn
        return fn
    return deco


def code_value(op, c):
    if c not in CODES:
        raise Unsupported(op, 'immediate code #%#x: only the five proven fp8 codes %s have a known value (E21.2)' % (c, ', '.join('%#x' % k for k in sorted(CODES))))
    return CODES[c]


def code_bits(op, c):
    return fp.f2b(code_value(op, c))


def unorm8(bits):
    """f32 bits -> 0..255, round to nearest even of clamp(x, 0, 1) * 255; NaN -> 0"""
    if fp.is_nan(bits):
        return 0
    x = fp.frac(bits) if not fp.is_inf(bits) else (1 if not bits >> 31 else -1)
    if x <= 0:
        return 0
    if x >= 1:
        return 255
    y = x * 255
    n = y.numerator // y.denominator
    r = y - n
    if r > fp.Fraction(1, 2) or (r == fp.Fraction(1, 2) and n & 1):
        n += 1
    return n


def _srgb_enc(x):
    return 12.92 * x if x <= 0.0031308 else 1.055 * x ** (1 / 2.4) - 0.055


def _srgb_dec(x):
    return x / 12.92 if x <= 0.04045 else ((x + 0.055) / 1.055) ** 2.4


def unorm8_srgb(bits):
    """BLENDSRGB: f32 linear bits -> 0..255 sRGB code (OETF, round to nearest; the hardware curve is not captured bit-exactly: host proof tolerance 1 LSB)"""
    if fp.is_nan(bits):
        return 0
    x = float(fp.frac(bits)) if not fp.is_inf(bits) else (1.0 if not bits >> 31 else -1.0)
    if x <= 0:
        return 0
    if x >= 1:
        return 255
    return int(_srgb_enc(x) * 255 + 0.5)


# modes of the pair pack / unpack: #4 unorm8 (both), #0x10 sRGB both channels (r, g), #0x11 sRGB first channel (b) and linear unorm second (a) (g13 g13_bl_*srgb)
PAIR_MODES = {4: (False, False), 0x10: (True, True), 0x11: (True, False)}


class FragSimd(SimdGroup):
    def __init__(self, group, idx):
        SimdGroup.__init__(self, group, idx)
        self.ureg = {}                  # s2: stage staging registers written by f32mul / copy with a U destination (texture coordinates, coverage word), per lane

    def sr(self, name, lane):
        m = self.mach
        if name == 'SR_TP_IN_GRID_X':
            return m.px[lane]
        if name == 'SR_TP_IN_GRID_Y':
            return m.py[lane]
        if name == 'SR_BACKFACE':
            return m.backface[lane]
        return SimdGroup.sr(self, name, lane)

    def step(self):
        m = self.mach
        ins = m.at[self.pc]
        fn = FOPS.get(ins.op)
        if fn is None:
            return SimdGroup.step(self)
        self.pc_insn = self.pc
        self.cur = ins
        self.pc += ins.length
        self.steps += 1
        self.wlog = []
        fn(self, ins)
        self.finish_insn()


class FragMachine(Machine):
    def __init__(self, code, px, py, iw=None, coef=None, backface=None, uniforms=None, strict=True, texfn=None, tile=None):
        n = len(px)
        if not 1 <= n <= LANES:
            raise ValueError('1..32 pixels per run')
        Machine.__init__(self, code, grid=(n, 1, 1), local=(n, 1, 1), strict=strict)
        self.px, self.py = list(px), list(py)
        self.iw = list(iw) if iw is not None else [fp.f2b(1.0)] * n
        self.coef = coef or {}                    # slot -> list of f32 bits per pixel
        self.backface = list(backface) if backface is not None else [0] * n
        for k, v in (uniforms or {}).items():
            self.U[k] = v
        self.tile = list(tile) if tile is not None else [0] * n      # blending: the packed rgba8 word of the render target per pixel (what lldcol reads)
        self.colour = [None] * n
        self.prepack = [dict() for _ in range(n)]
        self.stores = [0] * n
        self.order = []
        self.texfn = texfn                               # s2: texture model of the host check: (u, v) -> (r, g, b, a) floats; the sample reads the coordinates staged in U0, U1
        self.packlog = [dict() for _ in range(n)]        # lane -> register -> {'lo': (a, b), 'hi': (a, b)}
        self.words = [dict() for _ in range(n)]          # s2: lane -> target -> packed word stored by lstcol
        self.tprepack = [dict() for _ in range(n)]       # s2: lane -> target -> the colour packed into the stored register (r, g, b, a)

    def run_group(self, gid):
        g = Group(self, gid)
        g.simds = [FragSimd(g, 0)]
        g.simds[0].run()
        self.simds_done.extend(g.simds)


def _imm(ins, i):
    k, v = ins.ops[i]
    if k != '#':
        raise Unsupported(ins.op, 'operand %d is not an immediate' % i)
    return v


@fop(2550)
def itrcoords(sg, ins):
    if _imm(ins, 2) != 0:
        raise Unsupported(2550, 'mode %#x (only #0, the captured form)' % _imm(ins, 2))
    sg.wr(ins, 0, [sg.mach.iw[l] if l < len(sg.mach.iw) else 0 for l in range(LANES)])


@fop(3664)
def f32rcp(sg, ins):
    if _imm(ins, 4) != 0:
        raise Unsupported(3664, 'rcp mode %#x (only #0, perspective)' % _imm(ins, 4))
    a, _ = sg.rs(ins, 2)
    sg.wr(ins, 0, [fp.rcp(a[l]) for l in range(LANES)])


@fop(2559)
def f32interp(sg, ins):
    n = _imm(ins, 2)
    c = sg.mach.coef.get(n)
    if c is None:
        raise Unsupported(2559, 'slot #%d has no input values' % n)
    sg.wr(ins, 0, [c[l] if l < len(c) else 0 for l in range(LANES)])


def sat(bits):
    """clamp to [0, 1]; NaN -> 0"""
    if fp.is_nan(bits) or bits >> 31:
        return 0
    return bits if bits < 0x3f800000 else 0x3f800000


@fop(3248, 3184)
def f32mul_itr(sg, ins):
    a, b = sg.rs(ins, 2)[0], sg.rs(ins, 4)[0]
    r = [fp.mul(a[l], b[l]) for l in range(LANES)]
    sg.wr(ins, 0, [sat(x) for x in r] if ins.op == 3184 else r)


@fop(3120)
def fmul_sat(sg, ins):
    a, b = ops.fsrc(sg, ins, 2), ops.fsrc(sg, ins, 4)
    sg.wr(ins, 0, [sat(fp.mul(a[l], b[l])) for l in range(LANES)])


@fop(926)
def f32mov_sat(sg, ins):
    a = _src_bits(sg, ins, 2)
    sg.wr(ins, 0, [sat(x) for x in a])


def _src_bits(sg, ins, i):
    k, n = ins.ops[i]
    if k in ('R', 'RL', 'RH') or k.startswith('U/'):
        return sg.rs(ins, i)[0]
    raise Unsupported(ins.op, 'source operand kind %s' % k)


def _record(sg, lane, half, a, b, reg=None):
    sg.mach.prepack[lane]['lo' if half == 'RL' else 'hi'] = (fp.b2f(a), fp.b2f(b))
    if reg is not None:                                   # s2: per register, so that a store of target t finds the colour that was packed for it
        sg.mach.packlog[lane].setdefault(reg, {})['lo' if half == 'RL' else 'hi'] = (fp.b2f(a), fp.b2f(b))


@fop(10246, 10248, 10256)
def packflt(sg, ins):
    mode = _imm(ins, 2)
    if mode not in PAIR_MODES:
        raise Unsupported(ins.op, 'pack mode #%#x (only #0x4 = unorm8 and the sRGB pair modes #0x10 / #0x11 are proven shapes in render programs; E21.2)' % mode)
    ea, eb = PAIR_MODES[mode]
    pa = unorm8_srgb if ea else unorm8
    pb = unorm8_srgb if eb else unorm8
    dk = ins.ops[0][0]
    if dk not in ('RL', 'RH'):
        raise Unsupported(ins.op, 'pack destination kind %s (half registers only)' % dk)
    if ins.op == 10256:
        ca, cb = _imm(ins, 3), _imm(ins, 4)
        a, b = [code_bits(10256, ca)] * LANES, [code_bits(10256, cb)] * LANES
    elif ins.op == 10248:
        a = _src_bits(sg, ins, 3)
        b = [code_bits(10248, _imm(ins, 5))] * LANES
    else:
        a, b = _src_bits(sg, ins, 3), _src_bits(sg, ins, 5)
    out = []
    for l in range(LANES):
        out.append(pa(a[l]) | pb(b[l]) << 8)
        if sg.mask >> l & 1 and l < len(sg.mach.px):
            _record(sg, l, dk, a[l], b[l], ins.ops[0][1])
    sg.wr(ins, 0, out)


def _f16_to_bits(h):
    import struct
    return fp.f2b(struct.unpack('<e', struct.pack('<H', h & 0xffff))[0])


def _bits_to_f16(b):
    import struct
    return struct.unpack('<H', struct.pack('<e', fp.b2f(b)))[0]


@fop(12416)
def icmp16(sg, ins):
    if _imm(ins, 2) != 0xc:
        raise Unsupported(12416, 'condition code #%#x (only #0xc = equal, the captured fs_front form)' % _imm(ins, 2))
    s, _ = sg.rs(ins, 3)
    cmp_, va, vb = _imm(ins, 5), _imm(ins, 6), _imm(ins, 7)
    ha, hb = _bits_to_f16(code_bits(12416, va)), _bits_to_f16(code_bits(12416, vb))
    sg.wr(ins, 0, [ha if (s[l] & 0xffff) == cmp_ else hb for l in range(LANES)])


@fop(10251)
def packflt_hh(sg, ins):
    if _imm(ins, 2) != 4 or ins.ops[0][0] not in ('RL', 'RH'):
        raise Unsupported(10251, 'only mode #4 into a half register')
    a, b = sg.rs(ins, 3)[0], sg.rs(ins, 5)[0]
    out = []
    for l in range(LANES):
        fa, fb = _f16_to_bits(a[l]), _f16_to_bits(b[l])
        out.append(unorm8(fa) | unorm8(fb) << 8)
        if sg.mask >> l & 1 and l < len(sg.mach.px):
            _record(sg, l, ins.ops[0][0], fa, fb, ins.ops[0][1])
    sg.wr(ins, 0, out)


@fop(13971)
def lstcol(sg, ins):
    if _imm(ins, 2) != 0xf0:
        raise Unsupported(13971, 'write mask %#x (only #0xf0 = rgba)' % _imm(ins, 2))
    v, _ = sg.rs(ins, 0, modpos=False)
    sel = _imm(ins, 3)
    if sel % 4 or sel > 12:
        raise Unsupported(13971, 'target selector #%#x (the captures show 4 x target for targets 0..3: r_mrt4, E23.5)' % sel)
    tgt = sel // 4
    for l in range(LANES):
        if sg.mask >> l & 1 and l < len(sg.mach.px):
            if tgt == 0:
                sg.mach.colour[l] = v[l] & M32
            sg.mach.words[l][tgt] = v[l] & M32
            pk = sg.mach.packlog[l].get(ins.ops[0][1], {})
            if 'lo' in pk and 'hi' in pk:
                sg.mach.tprepack[l][tgt] = list(pk['lo']) + list(pk['hi'])
            sg.mach.stores[l] += 1
    sg.mach.order.append('lstcol')
    if ins.ops[1][1] & 0x10:                       # the last-use bit of the data register is in the flags word
        sg._drops.append(('R', ins.ops[0][1]))


@fop(13963)
def lstcol_h(sg, ins):
    """the half-register store (r8 / rg8, write masks): the low 16 bits of the data register go to render target 0 under the channel mask (#0x90 = r + a: two unorm8 channels packed low byte first)"""
    v, _ = sg.rs(ins, 0, modpos=False)
    for l in range(LANES):
        if sg.mask >> l & 1 and l < len(sg.mach.px):
            sg.mach.colour[l] = v[l] & 0xffff
            sg.mach.stores[l] += 1
    sg.mach.order.append('lstcol')
    if ins.ops[1][1] & 0x10:
        sg._drops.append(('RL', ins.ops[0][1]))


@fop(14764)
def pixwait(sg, ins):
    sg.mach.order.append('pixwait%d' % _imm(ins, 1))


@fop(14763)
def pixrel(sg, ins):
    sg.mach.order.append('pixrel')


@fop(1028)
def f32add_imm(sg, ins):
    c = ops.fp8(_imm(ins, 2))   # section 15: every code of the 8-bit float format (Apple's corpus O programs use 0x10 .. 0xf0; the five CODES are the ones a capture showed)
    a, m = sg.rs(ins, 3)
    a = [x ^ 0x80000000 if m & 2 else x for x in a]            # source modifier bit 1 = negate (as op1020); `1 - x` is code 0x30 with #0x2
    sg.wr(ins, 0, [fp.add(a[l], c) for l in range(LANES)])


@fop(12999)
def lldcol(sg, ins):
    if _imm(ins, 2) != 0xf0:
        raise Unsupported(12999, 'tile mask %#x (only #0xf0 = rgba8, the r_bl_* form)' % _imm(ins, 2))
    t = sg.mach.tile
    sg.wr(ins, 0, [t[l] & M32 if l < len(t) else 0 for l in range(LANES)])


@fop(14433, 14432)
def unpackflt(sg, ins):
    mode = _imm(ins, 2)
    if mode not in PAIR_MODES or (ins.op == 14432 and mode != 4):
        raise Unsupported(ins.op, 'unpack mode #%#x (only #0x4 = unorm8; the pair form 14433 also #0x10 / #0x11 sRGB)' % mode)
    ea, eb = PAIR_MODES[mode]
    k, n = ins.ops[3]
    if k not in ('RL', 'RH'):
        raise Unsupported(ins.op, 'source kind %s (a half register)' % k)
    v = sg.rs(ins, 3)[0]
    lo = [fp.f2b(_srgb_dec((x & 0xff) / 255.0) if ea else (x & 0xff) / 255.0) for x in v]
    hi = [fp.f2b(_srgb_dec((x >> 8 & 0xff) / 255.0) if eb else (x >> 8 & 0xff) / 255.0) for x in v]
    dk, dn = ins.ops[0]
    if ins.op == 14432:
        sg.wr(ins, 0, lo)
    else:
        if dk != 'Rx2':
            raise Unsupported(ins.op, 'destination kind %s (a register pair)' % dk)
        sg.wr(Insn(ins.op, [('R', dn)]), 0, lo)
        sg.wr(Insn(ins.op, [('R', dn + 1)]), 0, hi)


@fop(3320, 3128)
def f32setexp(sg, ins):
    a = _src_bits(sg, ins, 3)
    k = ops.fp8(_imm(ins, 2))   # section 15: x * the 8-bit float immediate (#1 = 1/64 of fs_pos, #0x10 = 0.25 of Apple's DownsampleBloomCS average)
    sg.wr(ins, 0, [fp.mul(a[l], k) for l in range(LANES)])
    if ins.op == 3128:
        sg.wr(ins, 0, [sat(fp.mul(a[l], k)) for l in range(LANES)])


@fop(3280)
def f32mul_itr_u(sg, ins):
    """the texture-coordinate staging of the captured fs_tex: `op3280 U<n>/4, #0, #flags, Rcoef, #m, Rrcp, #m, #0, #slot`: U<n> = coef * (1 / w), per lane (same product as op3248, destination a stage staging register)"""
    kd, nd = ins.ops[0]
    if not kd.startswith('U/'):
        raise Unsupported(3280, 'destination kind %s (this model has the staging into a U register only)' % kd)
    a, b = sg.rs(ins, 3)[0], sg.rs(ins, 5)[0]
    sg.ureg[nd] = [fp.mul(a[l], b[l]) for l in range(LANES)]


@fop(15677)
def smp(sg, ins):
    """texture sample (op15677): R0..R3 = texel at the coordinates staged in U0 (u) and U1 (v). The texture and the sampler state are descriptors (not modelled): the host check supplies the texel function
    (FragMachine.texfn). What the instruction does with the coordinates (filtering, wrap) is the descriptor's business: the model is `texfn(u, v)`"""
    if sg.mach.texfn is None:
        raise Unsupported(15677, 'no texture model (FragMachine.texfn) given')
    if ins.ops[0][0] != 'Rx4':
        raise Unsupported(15677, 'destination kind %s (a register quad)' % ins.ops[0][0])
    u, v = sg.ureg.get(0), sg.ureg.get(1)
    if u is None or v is None:
        raise Unsupported(15677, 'the coordinates were not staged in U0 / U1 before the sample')
    n = ins.ops[0][1]
    texel = [sg.mach.texfn(fp.b2f(u[l]), fp.b2f(v[l])) for l in range(LANES)]
    for k in range(4):
        sg.wr(Insn(15677, [('R', n + k)]), 0, [fp.f2b(texel[l][k]) for l in range(LANES)])


@fop(612)
def copy_to_u(sg, ins):
    """the coverage word of the captured fs_discard: `op612 U0/4, #0, #flags, R0, #m`: U0 = R0 per lane"""
    kd, nd = ins.ops[0]
    if not kd.startswith('U/'):
        raise Unsupported(612, 'destination kind %s (this model has the copy into a staging register U only)' % kd)
    sg.ureg[nd] = list(sg.rs(ins, 3)[0])


# ---------------------------------------------------------------- helpers for tests
def unpack_rgba8(word):
    return tuple(word >> (8 * k) & 0xff for k in range(4))


def run(listing_lines, px, py, iw=None, coef=None, backface=None, uniforms=None, strict=True, texfn=None, tile=None):
    """listing lines (text) -> FragMachine after running (a few pixels, <= 32)"""
    from . import textasm
    prog = textasm.load(list(listing_lines))
    m = FragMachine(prog, px, py, iw, coef, backface, uniforms, strict, texfn, tile)
    m.run()
    return m
