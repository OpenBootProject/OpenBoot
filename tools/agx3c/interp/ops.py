# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Semantics of the subset instructions. Operand positions follow the `opNNNNN dst, flags, src, mod, ...` shapes of ISA reference section 7 (see docs/SUBSET.md).

Rule of this file: an instruction form whose behaviour the reference does not define raises Unsupported / Undefined; it never guesses silently. Every place where an
inference was needed is marked `GAP` and has a line in docs/INTERP-GAPS.md.
"""
from . import fp
from .errors import MemFault, Undefined, Unsupported, Hang  # noqa: F401
from .machine import op, LANES, M32, FLAG_TRUE, Frame, StackViolation


def lanes(sg):
    return [l for l in range(LANES) if sg.mask >> l & 1]


def s32(x):
    x &= M32
    return x - (1 << 32) if x >> 31 else x


def s16(x):
    x &= 0xffff
    return x - (1 << 16) if x >> 15 else x


def imm(ins, i):
    k, v = ins.ops[i]
    if k != '#':
        raise Unsupported(ins.op, 'operand %d is not an immediate (%s)' % (i, k))
    return v


def alu(sg, ins, dst, vals):
    sg.wr(ins, dst, vals)


# ---------------------------------------------------------------- moves, immediates, special registers
@op(12715)
def ldimm(sg, ins):
    sg.wr(ins, 0, [imm(ins, 2) & M32] * LANES)


@op(574)
def ldimm0(sg, ins):
    sg.wr(ins, 0, [0] * LANES)


@op(575)
def ldimm0h(sg, ins):
    sg.wr(ins, 0, [0] * LANES)


@op(14980, 14981)
def rld(sg, ins):
    name = ins.ops[2][0]
    sg.wr(ins, 0, [sg.sr(name, l) if sg.mask >> l & 1 else 0 for l in range(LANES)])


@op(606)
def copy(sg, ins):
    v, _ = sg.rs(ins, 2)
    sg.wr(ins, 0, v)


@op(610)
def copy16(sg, ins):
    v, _ = sg.rs(ins, 2)
    sg.wr(ins, 0, v)


# ---------------------------------------------------------------- integer
@op(11082)
def iadd(sg, ins):
    a, _ = sg.rs(ins, 2)
    b, mb = sg.rs(ins, 4)
    n = (mb >> 8) & 0xf
    if n > 4:
        raise Unsupported(ins.op, 'shift field %d (the encoder refuses 5)' % n)
    sg.wr(ins, 0, [(a[l] + (b[l] << n)) & M32 for l in range(LANES)])


@op(11079)
def iadd_imm(sg, ins):
    k = imm(ins, 2) & 0xff                      # imm8 (ISA reference 1.6: 1000 truncates to 232)
    a, ma = sg.rs(ins, 3)
    n = (ma >> 8) & 0xf
    if n > 4:
        raise Unsupported(ins.op, 'shift field %d' % n)
    sg.wr(ins, 0, [(k + (a[l] << n)) & M32 for l in range(LANES)])


@op(12592)
def isub(sg, ins):
    a, _ = sg.rs(ins, 2)
    b, _ = sg.rs(ins, 4)
    sg.wr(ins, 0, [(a[l] - b[l]) & M32 for l in range(LANES)])


@op(12591)
def isub_imm(sg, ins):
    a, _ = sg.rs(ins, 2)
    k = imm(ins, 4) & 0xff
    sg.wr(ins, 0, [(a[l] - k) & M32 for l in range(LANES)])


@op(11756)
def imul(sg, ins):
    a, _ = sg.rs(ins, 2)
    b, _ = sg.rs(ins, 4)
    sg.wr(ins, 0, [(a[l] * b[l]) & M32 for l in range(LANES)])


@op(11724)
def mul64(sg, ins):
    """section 14: Rd_Rd+1 = a * b, 64-bit product (source modifier bit 3 = signed operands; the constant-division code of Apple's compiler, oracle s14_oracle)"""
    a, ma = sg.rs(ins, 2)
    b, mb = sg.rs(ins, 4)
    sx = lambda v, m: (v - (1 << 32) if v & 0x80000000 else v) if m & 0x8 else v
    p = [(sx(a[l], ma) * sx(b[l], mb)) & ((1 << 64) - 1) for l in range(LANES)]
    sg.wr_words(ins, 0, [[p[l] & M32, p[l] >> 32] for l in range(LANES)])


@op(11757)
def imad(sg, ins):
    a, _ = sg.rs(ins, 2)
    b, _ = sg.rs(ins, 4)
    c, _ = sg.rs(ins, 6)
    sg.wr(ins, 0, [(a[l] * b[l] + c[l]) & M32 for l in range(LANES)])


@op(11758)
def imad16(sg, ins):
    """a * b + c where c is a 16-bit half (reference 7.2: `11758` is the 14-byte form with a 16-bit addend). GAP: sign or zero extension of the addend is not documented:
    only addends < 0x8000 (the same under both) are executed."""
    a, _ = sg.rs(ins, 2)
    b, _ = sg.rs(ins, 4)
    c, _ = sg.rs(ins, 6)
    for l in lanes(sg):
        if c[l] >= 0x8000:
            raise Undefined('imadd32 (op11758) with a 16-bit addend >= 0x8000: extension not documented')
    sg.wr(ins, 0, [(a[l] * b[l] + c[l]) & M32 for l in range(LANES)])


@op(11754)
def imad_imm(sg, ins):
    """rd = a * imm + c (reference 7.2: `11754 = a * imm + c`); operands `R, #, R, #, #imm, R, #`"""
    a, _ = sg.rs(ins, 2)
    k = imm(ins, 4)
    c, _ = sg.rs(ins, 5)
    sg.wr(ins, 0, [(a[l] * k + c[l]) & M32 for l in range(LANES)])


@op(11084)
def sxt16(sg, ins):
    a, ma = sg.rs(ins, 2)
    k = imm(ins, 4)
    if not ma & 8:
        raise Unsupported(ins.op, 'unsigned flavour of the half extend is not documented')
    sg.wr(ins, 0, [(s16(a[l]) + k) & M32 for l in range(LANES)])


@op(443)
def band(sg, ins):
    a, _ = sg.rs(ins, 2)
    b, _ = sg.rs(ins, 4)
    sg.wr(ins, 0, [a[l] & b[l] for l in range(LANES)])


@op(14496)
def bor(sg, ins):
    a, _ = sg.rs(ins, 2)
    b, _ = sg.rs(ins, 4)
    sg.wr(ins, 0, [a[l] | b[l] for l in range(LANES)])


@op(17880)
def bxor(sg, ins):
    a, _ = sg.rs(ins, 2)
    b, _ = sg.rs(ins, 4)
    sg.wr(ins, 0, [a[l] ^ b[l] for l in range(LANES)])


@op(15312)
def shl(sg, ins):
    """rd = a << b, amounts >= 32 give 0 (hw_proven, reference 7.2 / 11.6): the amount is NOT masked"""
    a, _ = sg.rs(ins, 3)
    b, _ = sg.rs(ins, 5)
    sg.wr(ins, 0, [(a[l] << b[l]) & M32 if b[l] < 32 else 0 for l in range(LANES)])


@op(17166)
def lshr(sg, ins):
    """rd = (a >> b) with a width field; #0x20 = the full 32 bits. Amounts >= 32 give 0"""
    a, _ = sg.rs(ins, 3)
    b, _ = sg.rs(ins, 5)
    w = imm(ins, 7)
    mask = M32 if w >= 32 else (1 << w) - 1
    sg.wr(ins, 0, [((a[l] >> b[l]) & mask) if b[l] < 32 else 0 for l in range(LANES)])


@op(17165)
def lshr_imm(sg, ins):
    a, _ = sg.rs(ins, 3)
    sh, w = imm(ins, 5), imm(ins, 6)
    mask = M32 if w >= 32 else (1 << w) - 1
    sg.wr(ins, 0, [((a[l] >> sh) & mask) if sh < 32 else 0 for l in range(LANES)])


@op(16959)
def ashr(sg, ins):
    """rd = (int)a >> b, amounts >= 32 sign-fill; the amount is a 16-bit half"""
    a, _ = sg.rs(ins, 2)
    b, _ = sg.rs(ins, 4)
    sg.wr(ins, 0, [(s32(a[l]) >> min(b[l], 31)) & M32 for l in range(LANES)])


@op(15311)
def shl_imm(sg, ins):
    a, _ = sg.rs(ins, 3)
    k = imm(ins, 5)
    sg.wr(ins, 0, [(a[l] << k) & M32 if k < 32 else 0 for l in range(LANES)])


@op(16957)
def ashr_imm(sg, ins):
    a, _ = sg.rs(ins, 2)
    k = imm(ins, 4)
    sg.wr(ins, 0, [(s32(a[l]) >> min(k, 31)) & M32 for l in range(LANES)])


# ---------------------------------------------------------------- float
def fmod(v, m):
    if m & 4:
        v &= 0x7fffffff
    if m & 2:
        v ^= 0x80000000
    return v


def fsrc(sg, ins, i):
    v, m = sg.rs(ins, i)
    return [fmod(x, m) for x in v]


@op(1020)
def fadd(sg, ins):
    a, b = fsrc(sg, ins, 2), fsrc(sg, ins, 4)
    sg.wr(ins, 0, [fp.add(a[l], b[l]) for l in range(LANES)])


@op(3312)
def fmul(sg, ins):
    a, b = fsrc(sg, ins, 2), fsrc(sg, ins, 4)
    sg.wr(ins, 0, [fp.mul(a[l], b[l]) for l in range(LANES)])


@op(2212)
def ffma(sg, ins):
    a, b, c = fsrc(sg, ins, 2), fsrc(sg, ins, 4), fsrc(sg, ins, 6)
    sg.wr(ins, 0, [fp.fma(a[l], b[l], c[l]) for l in range(LANES)])


def unary(fn):
    def h(sg, ins):
        a = fsrc(sg, ins, 2)
        sg.wr(ins, 0, [fn(a[l]) for l in range(LANES)])
    return h


op(3680)(unary(fp.rcp))
op(3968)(unary(fp.sincos_prim))
op(3872)(unary(fp.rsqrt))
op(1294)(unary(fp.exp2))
op(2592)(unary(fp.log2))


def _round(fn):
    """section 16: floor / ceil / trunc / rint (op3808 / 3824 / 3840 / 3792, be/agx3_isel.c id_of): an integral float, the sign of a zero result kept, NaN / inf unchanged, denormals flushed"""
    import math

    def g(b):
        b = fp.flush(b)
        if fp.is_nan(b) or fp.is_inf(b):
            return b
        x = fp.b2f(b)
        r = float(fn(x))
        return fp.f2b(math.copysign(0.0, x) if r == 0.0 else r)
    return g


op(3808)(unary(_round(lambda x: __import__('math').floor(x))))
op(3824)(unary(_round(lambda x: __import__('math').ceil(x))))
op(3840)(unary(_round(lambda x: __import__('math').trunc(x))))
op(3792)(unary(_round(round)))


@op(12104)
def int2flt(sg, ins):
    mode = imm(ins, 2)
    if mode not in (4, 5):
        raise Unsupported(ins.op, 'mode %d (documented: 5 = s32, 4 = u32)' % mode)
    a, _ = sg.rs(ins, 4)
    sg.wr(ins, 0, [fp.from_int(a[l], signed=(mode == 5)) for l in range(LANES)])


@op(10225)
def flt2int(sg, ins):
    mode = imm(ins, 2)
    if mode not in (4, 5):
        raise Unsupported(ins.op, 'mode %d (documented: 5 = signed saturating, 4 = unsigned)' % mode)
    a, _ = sg.rs(ins, 4)
    sg.wr(ins, 0, [fp.to_int_sat(a[l], signed=(mode == 5)) for l in range(LANES)])


# ---------------------------------------------------------------- compare and select
def icc(op_id, cc, a, b, bits):
    """documented integer condition codes (reference 7.4): 9 ltu, a gtu, c eq, d lts, e gts"""
    m = (1 << bits) - 1
    a &= m
    b &= m

    def sgn(x):
        return x - (1 << bits) if x >> (bits - 1) else x
    if cc == 0x9:
        return a < b
    if cc == 0xa:
        return a > b
    if cc == 0xc:
        return a == b
    if cc == 0xd:
        return sgn(a) < sgn(b)
    if cc == 0xe:
        return sgn(a) > sgn(b)
    if cc == 0xf:                                # INTEGRATION 016.1: bit test (a & b) != 0 (c_bits select(a, b, (a & 1) != 0); the quadrant selects of Apple's sin / cos)
        return (a & b) != 0
    raise Unsupported(op_id, 'integer condition code %#x is not defined by the reference (documented: 9 a c d e f)' % cc)


def fcc(op_id, cc, a, b):
    """documented float condition codes (reference 7.4): 0 eq 1 lt 2 gt 5 ge 6 le; 3 / 7 are known only as the min / max selectors of op10605"""
    if cc == 0:
        return fp.eq(a, b)
    if cc == 1:
        return fp.lt(a, b)
    if cc == 2:
        return fp.lt(b, a)
    if cc == 5:
        return fp.lt(b, a) or fp.eq(a, b)
    if cc == 6:
        return fp.lt(a, b) or fp.eq(a, b)
    raise Unsupported(op_id, 'float condition code %#x' % cc)


def setflag(sg, ins, bits):
    n = ins.ops[0][1]
    f = sg.flags[n]
    f = (f & ~sg.mask) | (bits & sg.mask)
    sg.flags[n] = f & M32


@op(11169)
def icmp_flag_imm(sg, ins):
    cc = imm(ins, 2)
    a, _ = sg.rs(ins, 3)
    k = imm(ins, 5)
    bits = 0
    for l in lanes(sg):
        bits |= int(icc(ins.op, cc, a[l], k, 32)) << l
    setflag(sg, ins, bits)


@op(11170)
def icmp_flag(sg, ins):
    cc = imm(ins, 2)
    a, _ = sg.rs(ins, 3)
    b, _ = sg.rs(ins, 5)
    bits = 0
    for l in lanes(sg):
        bits |= int(icc(ins.op, cc, a[l], b[l], 32)) << l
    setflag(sg, ins, bits)


@op(11172)
def icmp_flag16(sg, ins):
    cc = imm(ins, 2)
    a, _ = sg.rs(ins, 3)
    k = imm(ins, 5)
    bits = 0
    for l in lanes(sg):
        bits |= int(icc(ins.op, cc, a[l], k, 16)) << l
    setflag(sg, ins, bits)


@op(5659)
def fcmp_flag(sg, ins):
    cc = imm(ins, 2)
    a, b = fsrc(sg, ins, 3), fsrc(sg, ins, 5)
    bits = 0
    for l in lanes(sg):
        bits |= int(fcc(ins.op, cc, a[l], b[l])) << l
    setflag(sg, ins, bits)


@op(12297)
def isel_cmp(sg, ins):
    cc = imm(ins, 2)
    a, _ = sg.rs(ins, 3)
    b, _ = sg.rs(ins, 5)
    t, f = imm(ins, 7), imm(ins, 8)
    sg.wr(ins, 0, [t if sg.mask >> l & 1 and icc(ins.op, cc, a[l], b[l], 32) else f for l in range(LANES)])


@op(12290)
def isel(sg, ins):
    cc = imm(ins, 2)
    c, _ = sg.rs(ins, 3)
    k = imm(ins, 5)
    # INTEGRATION 016.1: the value modifiers abs (0x4) / negate (0x2) act on the sign bit as for the float ops (Apple's sin / cos quadrant sign: R5, #0x12; fitted against the M5 results of c_f32_math1)
    x, y = fsrc(sg, ins, 6), fsrc(sg, ins, 8)
    sg.wr(ins, 0, [x[l] if sg.mask >> l & 1 and icc(ins.op, cc, c[l], k, 32) else y[l] for l in range(LANES)])


@op(10605)
def fsel(sg, ins):
    """rd = (a cc b) ? x : y. Min is cc 3, max cc 7 (reference 7.4): defined here as the NaN-ignoring min / max they are used for (GAP: predicates 3 and 7 are only known by that use)"""
    cc = imm(ins, 2)
    a, b = fsrc(sg, ins, 3), fsrc(sg, ins, 5)
    x, y = fsrc(sg, ins, 7), fsrc(sg, ins, 9)
    out = [0] * LANES
    for l in lanes(sg):
        if cc == 3:
            p = fp.lt(a[l], b[l]) or fp.is_nan(b[l])
        elif cc == 7:
            p = fp.lt(b[l], a[l]) or fp.is_nan(b[l])
        else:
            p = fcc(ins.op, cc, a[l], b[l])
        out[l] = x[l] if p else y[l]
    sg.wr(ins, 0, out)


@op(10891)
def umsb(sg, ins):
    """GG6T: rd = the bit index of the highest set bit of a (agx3_table.c: inferred from Apple's spvFindUMSB code, 30 / 30 gpudb rows); a = 0 gives ~0 here (GAP: the isel selects -1 for 0 itself)"""
    a, _ = sg.rs(ins, 2)
    sg.wr(ins, 0, [(a[l] & M32).bit_length() - 1 if a[l] & M32 else M32 for l in range(LANES)])


@op(10692)
def fcmp_half(sg, ins):
    """GG6T: rd(16-bit half) = (a cc b) ? #t : #f, the compute / vertex float compare of the isel (capture c_f32_cmp, hardware fact: == != < <= > >= over 0, -0, 1, -1, 2, inf, -inf, NaN;
    != is cc 0 with t / f swapped, so a NaN compares unequal and false otherwise).  Operands as op10605: a at 3, b at 5, t / f at 7 / 8"""
    cc = imm(ins, 2)
    a, b = fsrc(sg, ins, 3), fsrc(sg, ins, 5)
    t, f = imm(ins, 7), imm(ins, 8)
    out = [0] * LANES
    for l in lanes(sg):
        out[l] = (t if fcc(ins.op, cc, a[l], b[l]) else f) & 0xffff
    sg.wr(ins, 0, out)


# ---------------------------------------------------------------- control flow (execution-mask stack, reference 1.2 and 6)
def cond(sg, ins, flag_i):
    return sg.flagvec(ins.ops[flag_i])


# section 18 (CAPTURE-G-COMPILER.md): the COUNTER model of the execution mask (Asahi's G13 model, the hypothesis of 11.1): every lane has a nesting counter, it is active when the counter is 0.
# push #n: an active lane whose condition fails gets n, an inactive lane gains n; pop #n: the counter drops by n (not below 0); else (595) #n: an active lane gets n, a lane at exactly n
# whose condition holds becomes active; break (598 / 599 / 593) #n: an active lane whose condition holds gets n. Under it Apple's amounts (if 1, loop 2, a break the sum of what it leaves)
# and our depth numbers are both consistent, one pop may close several scopes (cf_ret: three #1 scopes closed by `pop #2; pop #1`) and op595 is an else (oracle e1, csnest_*).
# Selected by Machine.cf_counter: the default since GG6G2 (env AGX3_INTERP_CF=stack selects the stack model below).  The stack model reads op595 as a discard of the scope's lanes, so the
# op595 else of the compiler's Apple amounts (AGX3C_NEST_APPLE, default on, csnest scenes PASS on hardware) lost the then-arm lanes for good: GG6G's "nested if" writes lost on the interpreter.
def counter_on(sg):
    return getattr(sg.mach, 'cf_counter', False)


def counter_sync(sg):
    if not hasattr(sg, 'cnt'):
        sg.cnt = [0] * LANES
    m = 0
    for l in range(LANES):
        if sg.cnt[l] == 0:
            m |= 1 << l
    sg.mask = m & sg.alive & sg.valid


def counter_push(sg, n, keep):
    counter_sync(sg)
    act = sg.mask
    for l in range(LANES):
        if act >> l & 1:
            if not keep >> l & 1:
                sg.cnt[l] = n
        elif sg.valid >> l & 1:
            sg.cnt[l] += n
    counter_sync(sg)


def counter_pop(sg, n):
    counter_sync(sg)
    for l in range(LANES):
        sg.cnt[l] = max(sg.cnt[l] - n, 0)
    counter_sync(sg)


def counter_else(sg, n, c):
    counter_sync(sg)
    act = sg.mask
    for l in range(LANES):
        if act >> l & 1:
            sg.cnt[l] = n
        elif sg.cnt[l] == n and c >> l & 1:
            sg.cnt[l] = 0
    counter_sync(sg)


def counter_break(sg, n, c):
    counter_sync(sg)
    act = sg.mask & c
    for l in range(LANES):
        if act >> l & 1:
            sg.cnt[l] = n
    counter_sync(sg)


def find_scope(sg, nest):
    for i in range(len(sg.stack) - 1, -1, -1):
        if sg.stack[i].nest == nest:
            return i
    return None


def push(sg, n, keep):
    """cndst: scope n; only the lanes of `keep` stay active. The lanes the scope kept are remembered per nest number (op595 retires them)"""
    sg.stack.append(Frame(n, sg.mask))
    sg.mask &= keep
    sg.scope_lanes[n] = sg.mask


@op(602)
def if_push(sg, ins):
    (counter_push if counter_on(sg) else push)(sg, imm(ins, 2), cond(sg, ins, 1))


@op(603)
def if_push_not(sg, ins):
    (counter_push if counter_on(sg) else push)(sg, imm(ins, 2), ~cond(sg, ins, 1) & M32)


@op(597)
def pop(sg, ins):
    """cndend n: pop scope n (the scopes above it go with it); the lanes masked in it come back. GAP: a pop of a nest number that is not on the stack does nothing -- the hardware-
    proven kernels cf_ret and cf_br_f_lt end with `pop #2; pop #1` on paths where those scopes are already left (INTERP-GAPS.md)"""
    n = imm(ins, 1)
    if counter_on(sg):
        return counter_pop(sg, n)
    i = find_scope(sg, n)
    if i is None:
        return
    fr = sg.stack[i]
    del sg.stack[i:]
    sg.mask = fr.saved & sg.alive


@op(595)
def mask_ret(sg, ins):
    """cndret n: the lanes of scope n (those its latest push kept, and the flag) return / are discarded for good, and the scope is left: the other lanes come back. GAP (inferred
    from cf_ret and cf_br_f_lt, hardware PASS): the reference says only 'remove the lanes of the scope for good'."""
    n = imm(ins, 2)
    if counter_on(sg):
        return counter_else(sg, n, cond(sg, ins, 1))
    dead = sg.scope_lanes.get(n, 0) & cond(sg, ins, 1) & sg.alive
    sg.alive &= ~dead & M32
    for f in sg.stack:
        f.saved &= ~dead & M32
    i = find_scope(sg, n)
    if i is not None:
        fr = sg.stack[i]
        del sg.stack[i:]
        sg.mask = fr.saved & sg.alive
    else:
        sg.mask &= ~dead & M32


def brk_common(sg, ins, brk):
    n = imm(ins, 2)
    if counter_on(sg):
        return counter_break(sg, n, brk)
    k = None
    for i in range(len(sg.stack) - 1, -1, -1):
        if sg.stack[i].nest == n:
            k = i
            break
    if k is None:
        raise Undefined('break out of scope #%d which is not on the stack' % n)
    brk &= sg.mask
    sg.mask &= ~brk & M32
    for f in sg.stack[k + 1:]:                 # lanes that left the loop do not come back at the pops of the scopes inside it
        f.saved &= ~brk & M32


@op(599)
def brk(sg, ins):
    brk_common(sg, ins, cond(sg, ins, 1))


@op(593)
def brk_in(sg, ins):
    """section 18: the break of Apple's code inside if scopes of a loop (oracle csnest_mix `op593 #0, FLAG1, #3`): modelled as 599 (the active lanes of the flag get the amount)"""
    brk_common(sg, ins, cond(sg, ins, 1))


@op(598)
def brk_not(sg, ins):
    brk_common(sg, ins, ~cond(sg, ins, 1) & M32)


def disp(ins):
    d = imm(ins, 1)
    return d - (1 << 64) if d >> 63 else d


@op(478)
def jump(sg, ins):
    if sg.mask:
        sg.pc = sg.pc_insn + disp(ins)


@op(482)
def jump_cond(sg, ins):
    if not sg.mask:
        sg.pc = sg.pc_insn + disp(ins)


@op(706)
def end(sg, ins):
    sg.done = True


@op(14404)
def nop(sg, ins):
    pass


@op(466)
def barrier(sg, ins):
    scope = imm(ins, 1)
    if scope not in (0x1114, 0x109a):
        raise Unsupported(ins.op, 'barrier scope %#x' % scope)
    sg.at_barrier = True


# ---------------------------------------------------------------- device memory (reference 4)
def parse_mem(sg, ins):
    """-> (data operand index 0, per-lane base address list, stride, byte offset, nbytes info)"""
    ops = ins.ops
    base_k = ops[3][0]
    if base_k.startswith('U/'):
        base, _ = sg.src_pair(ins, 3)
    elif base_k == 'Rx2':
        base, _ = sg.src_pair(ins, 3)
    else:
        raise Unsupported(ins.op, 'base operand kind %s' % base_k)
    size = imm(ins, len(ops) - 1)
    off = imm(ins, len(ops) - 2)
    if len(ops) >= 9 and ops[5][0] in ('R', 'RL'):
        idx, im = sg.rs(ins, 5)
        idxk = ops[5][0]
    elif len(ops) >= 8 and ops[5][0] == '#':
        idx, idxk = [0] * LANES, None
    else:
        raise Unsupported(ins.op, 'memory operand layout %s' % [o[0] for o in ops])
    return base, idx, size, off


def nwords(o):
    k = o[0]
    return int(k[2:]) if k.startswith('Rx') else 1


def mem_ld(sg, ins):
    dk = ins.ops[0][0]
    base, idx, size, off = parse_mem(sg, ins)
    nb = size if dk in ('RL', 'RH') else 4 * nwords(ins.ops[0])
    if dk in ('RL', 'RH') and size not in (1, 2):
        raise Unsupported(ins.op, 'sub-word access of %d bytes' % size)
    out = [None] * LANES
    for l in lanes(sg):
        a = (base[l] + idx[l] * size + off) & ((1 << 64) - 1)
        out[l] = sg.mach.mem.read(a, nb)
    if dk in ('RL', 'RH'):
        sg.wr(ins, 0, [int.from_bytes(out[l], 'little') if out[l] is not None else 0 for l in range(LANES)])
    else:
        sg.wr_words(ins, 0, [[int.from_bytes(out[l][4 * w:4 * w + 4], 'little') for w in range(nwords(ins.ops[0]))] if out[l] is not None else None for l in range(LANES)])


def read_data(sg, ins):
    """the data register(s) of a store: per-lane list of word lists; the data register's last-use bit sits in the flags word (operand 1, bit 4: reference 4 / 5).
    A data register >= R126 suppresses the store (reference 1.3: stores nothing, does not fault)"""
    k, n = ins.ops[0]
    nw = nwords(ins.ops[0])
    if n + nw - 1 >= 126 and k.startswith('R'):
        return None
    mod = ins.ops[1][1] & 0xff if ins.ops[1][0] == '#' else 0
    words = []
    for w in range(nw):
        kk = k if k in ('RL', 'RH') else 'R'
        v, _ = sg.rs(View(ins, [(kk, n + w), ('#', mod)]), 0)
        words.append(v)
    return words


class View(object):
    def __init__(self, ins, ops):
        self.op, self.ops = ins.op, ops


def mem_st(sg, ins):
    dk = ins.ops[0][0]
    base, idx, size, off = parse_mem(sg, ins)
    words = read_data(sg, ins)
    if words is None:
        return                                       # stores nothing, does not fault
    if dk in ('RL', 'RH') and size not in (1, 2):
        raise Unsupported(ins.op, 'sub-word access of %d bytes' % size)
    for l in lanes(sg):
        a = (base[l] + idx[l] * size + off) & ((1 << 64) - 1)
        if dk in ('RL', 'RH'):
            data = (words[0][l] & ((1 << (8 * size)) - 1)).to_bytes(size, 'little')
        else:
            data = b''.join((w[l] & M32).to_bytes(4, 'little') for w in words)
        sg.mach.mem.write(a, data)


for _i in (13555, 13519, 13564, 13582, 13573):
    op(_i)(mem_ld)
for _i in (17333, 17297, 17342, 17360, 17351):
    op(_i)(mem_st)


# ---------------------------------------------------------------- the per-thread stack (S6; ISA reference 5, ktabx report)
# op615  #slot, #0, #flags, Rsrc, #mod        store a register into the thread's stack word slot/2 (slot = #2w, w >= 1); #mod bit 4 = last use of Rsrc
# op14982 Rd, #flags, #slot, #0, #0x800000    reload that word (the form of the proven round trip rp2x_spill_own / ktabx kernel 223); a token-8 producer like lddev
# The flags words (0x80700000 / 0x800000) are scoreboard words (docs/BACKEND.md waits); the interpreter does not model asynchrony, a reload is complete at once.
# The frame is declared by the kernel (Machine.frame = specTPR A = B); an access outside it is a MemFault, without a declared frame every access faults (hardware #1252).
# Strict mode additionally flags: a reload of a word the thread never wrote, word 0, and words 4..7 while the kernel reads u0..u3 (ANSWER E8).
@op(615)
def st_stack(sg, ins):
    w = sg.stack_word(ins, imm(ins, 0))
    imm(ins, 1)
    imm(ins, 2)
    v, _ = sg.rs(ins, 3)
    for l in lanes(sg):
        sg.stack_strict(w, l)
        sg.stk_hist[(l, w)] = (sg.steps, sg.stk.get((l, w)))
        sg.stk[(l, w)] = v[l] & M32


@op(14982)
def ld_stack(sg, ins):
    if len(ins.ops) != 5 or ins.ops[0][0] != 'R':
        raise Unsupported(14982, 'only the stack reload form `Rd, #flags, #slot, #0, #mod` is modelled (the driver-word read of the preamble is not)')
    w = sg.stack_word(ins, imm(ins, 2))
    vals = [0] * LANES
    for l in lanes(sg):
        sg.stack_strict(w, l)
        if (l, w) not in sg.stk:
            if sg.mach.strict:
                sg.mach.violations.append(StackViolation(sg.pc_insn, w, l, 'read of a stack word this thread never wrote'))
            vals[l] = 0
        else:
            vals[l] = sg.stk[(l, w)]
        h = sg.stk_hist.get((l, w))
        if h is not None:
            d = sg.steps - h[0]
            if d < sg.mach.stack_min:
                sg.mach.stack_min = d
            if sg.mach.strict and d <= sg.mach.stack_gap:
                sg.mach.violations.append(StackViolation(sg.pc_insn, w, l, 'reload %d instruction(s) after the store of the same word (hardware k25: distance 1 read the previous content; '
                                                                             'proven: 5)' % d))
            if d <= sg.mach.stack_lag:
                vals[l] = h[1] if h[1] is not None else 0      # device model: the store has not landed (a never-written word reads 0, as k25 seed 0 shows)
    sg.wr(ins, 0, vals)


# ---------------------------------------------------------------- simd reductions (reference 7.7 / 4.2): over the ACTIVE lanes, every active lane gets the result
def reduce_op(fn, signed=False):
    def h(sg, ins):
        a, _ = sg.rs(ins, 2)
        act = lanes(sg)
        vals = [s32(a[l]) if signed else a[l] for l in act]
        r = vals[0]
        for v in vals[1:]:
            r = fn(r, v)
        sg.wr(ins, 0, [r & M32] * LANES)
    return h


op(17026)(reduce_op(lambda x, y: x + y))
op(17066)(reduce_op(min))
op(17058)(reduce_op(max))
op(17050)(reduce_op(min, True))
op(17042)(reduce_op(max, True))
op(16982)(reduce_op(lambda x, y: x & y))
op(17034)(reduce_op(lambda x, y: x | y))
op(17074)(reduce_op(lambda x, y: x ^ y))


# ---------------------------------------------------------------- atomics (reference 4.2): the operation is ctrl & 0xf; lanes in ascending order (the deterministic model)
def atomic_apply(ins, code, old, val):
    if code == 0:
        return (old + val) & M32
    if code == 1:
        return (old - val) & M32
    if code == 2:
        return val
    if code == 4:
        return min(old, val)
    if code == 5:
        return old if s32(old) < s32(val) else val
    if code == 6:
        return max(old, val)
    if code == 7:
        return old if s32(old) > s32(val) else val
    if code == 8:
        return old & val
    if code == 9:
        return old | val
    if code == 10:
        return old ^ val
    if code == 12:
        return fp.add(old, val)
    raise Unsupported(ins.op, 'atomic operation code %#x (documented: 0 1 2 4 5 6 7 8 9 a c)' % code)


@op(10914)
def atom_dev_lane(sg, ins):
    """device atomic without return, address = U base + R index * size + offset: `#flags, #ctrl, U8, #, R, #, #off, #size, R value, #`"""
    code = imm(ins, 1) & 0xf
    base, _ = sg.src_pair(ins, 2)
    idx, _ = sg.rs(ins, 4)
    off, size = imm(ins, 6), imm(ins, 7)
    val, _ = sg.rs(ins, 8)
    if size != 4:
        raise Unsupported(ins.op, 'atomic of %d bytes' % size)
    for l in lanes(sg):
        a = base[l] + idx[l] * size + off
        old = sg.mach.mem.u32(a)
        sg.mach.mem.write(a, atomic_apply(ins, code, old, val[l]).to_bytes(4, 'little'))


@op(12636)
def atom_tg_lane(sg, ins):
    """section 14: threadgroup atomic without return, address = U<k>/2 (16-bit base) + R<idx>L|H * size + offset: `#flags, #ctrl, U/2, #0, R<idx>L, #m, #off, #size, R value, #m`"""
    code = imm(ins, 1) & 0xf
    base, _ = sg.rs(ins, 2)
    idx, _ = sg.rs(ins, 4)
    off, size = imm(ins, 6), imm(ins, 7)
    val, _ = sg.rs(ins, 8)
    if size != 4:
        raise Unsupported(ins.op, 'threadgroup atomic with unit %d' % size)
    for l in lanes(sg):
        a = (base[l] & 0xffff) + idx[l] * size + off
        tg_check(sg, a, size)
        old = int.from_bytes(sg.group.tg[a:a + 4], 'little')
        sg.group.tg[a:a + 4] = atomic_apply(ins, code, old, val[l]).to_bytes(4, 'little')


@op(12668)
def atom_tg_lane_ret(sg, ins):
    """section 17: threadgroup atomic WITH a result (the old value): `R<d>, #flags | token << 20, #ctrl, U/2, #0, R<idx>L, #m, #off, #size, R value, #m`; lanes in order (Apple's
    hardware order for colliding lanes is not known; a program that depends on it reads lane-order results here)"""
    code = imm(ins, 2) & 0xf
    base, _ = sg.rs(ins, 3)
    idx, _ = sg.rs(ins, 5)
    off, size = imm(ins, 7), imm(ins, 8)
    val, _ = sg.rs(ins, 9)
    if size != 4:
        raise Unsupported(ins.op, 'threadgroup atomic with unit %d' % size)
    out = [0] * LANES
    for l in lanes(sg):
        a = (base[l] & 0xffff) + idx[l] * size + off
        tg_check(sg, a, size)
        old = int.from_bytes(sg.group.tg[a:a + 4], 'little')
        out[l] = old
        sg.group.tg[a:a + 4] = atomic_apply(ins, code, old, val[l]).to_bytes(4, 'little')
    sg.wr(ins, 0, out)


@op(10918)
def atom_dev(sg, ins):
    """uniform-address device atomic without return: `#flags, #ctrl, U8, #, #0, #0, #1, R value, #` (the address is the base; the immediates after the base are 0 in every use)"""
    code = imm(ins, 1) & 0xf
    base, _ = sg.src_pair(ins, 2)
    if (imm(ins, 4), imm(ins, 5)) != (0, 0):
        raise Unsupported(ins.op, 'non-zero address immediates are not documented')
    val, _ = sg.rs(ins, 7)
    for l in lanes(sg):
        a = base[l]
        old = sg.mach.mem.u32(a)
        sg.mach.mem.write(a, atomic_apply(ins, code, old, val[l]).to_bytes(4, 'little'))


# ---------------------------------------------------------------- threadgroup memory (reference 4.1)
def tg_addr(sg, ins):
    ops = ins.ops
    base = 0
    if ops[3][0] == 'U/2':
        base = sg.mach.uniform(ops[3][1], 2)
    elif ops[3] != ('#', 0):
        raise Unsupported(ins.op, 'threadgroup base operand %s' % (ops[3],))
    idx, _ = sg.rs(ins, 5)
    return base, idx, imm(ins, 7), imm(ins, 8)      # base, per-lane index, byte offset, element size


def tg_check(sg, a, n):
    if a < 0 or a + n > len(sg.group.tg):
        raise MemFault('threadgroup access %#x+%d outside the %d bytes of threadgroup memory' % (a, n, len(sg.group.tg)))


def _tg8(ins):
    """the 8-operand threadgroup form of g3_tg_rev_i (op13231 / op14203: `d, flags, #0x20000812, #0 (static base), RidxL, #mod, #off, #size`) as the 9-operand one with an immediate base"""
    from .insn import Insn
    n = Insn(13237 if ins.op == 13231 else 14209, list(ins.ops[:4]) + [('#', 0)] + list(ins.ops[4:]))
    if ins.ops[3] != ('#', 0):
        raise Unsupported(ins.op, 'threadgroup base operand %s' % (ins.ops[3],))
    return n


@op(13231)
def tg_ld8(sg, ins):
    return tg_ld(sg, _tg8(ins))


@op(14203)
def tg_st8(sg, ins):
    return tg_st(sg, _tg8(ins))


@op(13237)
def tg_ld(sg, ins):
    base, idx, off, size = tg_addr(sg, ins)
    out = [0] * LANES
    for l in lanes(sg):
        a = base + idx[l] * size + off
        tg_check(sg, a, size)
        out[l] = int.from_bytes(sg.group.tg[a:a + size], 'little')
    sg.wr(ins, 0, out)


@op(13249, 13261, 13273)
def tg_ldv(sg, ins):
    """section 16: vec2 / vec3 / vec4 threadgroup load: n consecutive 32-bit words at base + index * size + offset into the destination tuple"""
    base, idx, off, size = tg_addr(sg, ins)
    n = {13249: 2, 13261: 3, 13273: 4}[ins.op]
    out = [None] * LANES
    for l in lanes(sg):
        a = base + idx[l] * size + off
        tg_check(sg, a, 4 * n)
        out[l] = [int.from_bytes(sg.group.tg[a + 4 * w:a + 4 * w + 4], 'little') for w in range(n)]
    sg.wr_words(ins, 0, out)


@op(14209)
def tg_st(sg, ins):
    base, idx, off, size = tg_addr(sg, ins)
    words = read_data(sg, ins)
    if words is None:
        return
    for l in lanes(sg):
        a = base + idx[l] * size + off
        tg_check(sg, a, size)
        sg.group.tg[a:a + size] = (words[0][l] & ((1 << (8 * size)) - 1)).to_bytes(size, 'little')


# ---------------------------------------------------------------- section 15: immediate forms of the native peepholes
def fp8(c):
    """the 8-bit float immediate of the ALU: sign bit 7, exponent bits 4..6, mantissa bits 0..3; e = 0 -> m / 64, else (16 + m) * 2^(e - 7) (codes 0x10 / 0x20 / 0x28 / 0x30 = 0.25 / 0.5 /
    0.75 / 1.0 of the captures, 0x01 = 1/64 of fs_pos)"""
    e, m = (c >> 4) & 7, c & 15
    v = fp.Fraction(16 + m, 1) * fp.Fraction(2) ** (e - 7) if e else fp.Fraction(m, 64)
    return fp.f2b(float(-v if c & 0x80 else v)) if (c & 0x7f) else (0x80000000 if c & 0x80 else 0)


@op(442)
def band_imm(sg, ins):
    a, _ = sg.rs(ins, 2)
    k = imm(ins, 4)
    sg.wr(ins, 0, [a[l] & k for l in range(LANES)])


@op(14495)
def bor_imm(sg, ins):
    a, _ = sg.rs(ins, 2)
    k = imm(ins, 4)
    sg.wr(ins, 0, [a[l] | k for l in range(LANES)])


@op(17879)
def bxor_imm(sg, ins):
    a, _ = sg.rs(ins, 2)
    k = imm(ins, 4)
    sg.wr(ins, 0, [a[l] ^ k for l in range(LANES)])


@op(12589)
def isub_ri(sg, ins):
    k = imm(ins, 2) & 0xff
    b, _ = sg.rs(ins, 3)
    sg.wr(ins, 0, [(k - b[l]) & M32 for l in range(LANES)])


@op(1028)
def fadd_imm(sg, ins):
    c = fp8(imm(ins, 2))
    b = fsrc(sg, ins, 3)
    sg.wr(ins, 0, [fp.add(c, b[l]) for l in range(LANES)])


@op(3320)
def fmul_imm(sg, ins):
    c = fp8(imm(ins, 2))
    b = fsrc(sg, ins, 3)
    sg.wr(ins, 0, [fp.mul(c, b[l]) for l in range(LANES)])


@op(2214)
def ffma_ci(sg, ins):
    a, b, c = fsrc(sg, ins, 2), fsrc(sg, ins, 4), fp8(imm(ins, 6))
    sg.wr(ins, 0, [fp.fma(a[l], b[l], c) for l in range(LANES)])


@op(2220)
def ffma_bi(sg, ins):
    a, b, c = fsrc(sg, ins, 2), fp8(imm(ins, 4)), fsrc(sg, ins, 5)
    sg.wr(ins, 0, [fp.fma(a[l], b, c[l]) for l in range(LANES)])


@op(2222)
def ffma_bci(sg, ins):
    a, b, c = fsrc(sg, ins, 2), fp8(imm(ins, 4)), fp8(imm(ins, 5))
    sg.wr(ins, 0, [fp.fma(a[l], b, c) for l in range(LANES)])
