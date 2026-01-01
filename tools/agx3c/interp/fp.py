# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Single-precision helpers on bit patterns. Exact (Fraction) arithmetic, round to nearest even; NaN results are the canonical 0x7fc00000.
Denormal INPUTS of add / mul / fma are flushed to zero (ISA reference 7.3, render reference 11.4); denormal results are NOT flushed (not documented: INTERP-GAPS.md)."""
import math
import struct
from fractions import Fraction

QNAN = 0x7fc00000
INF = 0x7f800000
M32 = 0xffffffff


def f2b(x):
    try:
        return struct.unpack('<I', struct.pack('<f', x))[0]
    except OverflowError:
        return INF if x > 0 else INF | 0x80000000


def b2f(b):
    return struct.unpack('<f', struct.pack('<I', b & M32))[0]


def is_nan(b):
    return (b & 0x7f800000) == 0x7f800000 and (b & 0x7fffff) != 0


def is_inf(b):
    return (b & 0x7fffffff) == INF


def is_denorm(b):
    return (b & 0x7f800000) == 0 and (b & 0x7fffff) != 0


def flush(b):
    """denormal -> signed zero"""
    return b & 0x80000000 if is_denorm(b) else b


def frac(b):
    """finite bit pattern -> Fraction"""
    s = -1 if b >> 31 else 1
    e = (b >> 23) & 0xff
    m = b & 0x7fffff
    if e == 0:
        return s * Fraction(m, 1 << 149)
    return s * Fraction((1 << 23) | m) * (Fraction(2) ** (e - 150))


def rnd(q, neg_zero=False):
    """Fraction -> f32 bits, round to nearest even (gradual underflow)"""
    if q == 0:
        return 0x80000000 if neg_zero else 0
    sign = 0x80000000 if q < 0 else 0
    a = abs(q)
    e = a.numerator.bit_length() - a.denominator.bit_length()
    if Fraction(2) ** e > a:
        e -= 1
    # 2^e <= a < 2^(e+1)
    if e < -126:
        e = -126
    scale = Fraction(2) ** (e - 23)
    m = a / scale
    n = m.numerator // m.denominator
    r = m - n
    if r > Fraction(1, 2) or (r == Fraction(1, 2) and n & 1):
        n += 1
    if n >= 1 << 24:
        n >>= 1
        e += 1
    if e > 127:
        return sign | INF
    if n < 1 << 23:
        return sign | n          # denormal (e == -126)
    return sign | ((e + 127) << 23) | (n & 0x7fffff)


def add(a, b, ftz=True):
    if ftz:
        a, b = flush(a), flush(b)
    if is_nan(a) or is_nan(b):
        return QNAN
    if is_inf(a) or is_inf(b):
        if is_inf(a) and is_inf(b) and (a ^ b) >> 31:
            return QNAN
        return a if is_inf(a) else b
    if (a & 0x7fffffff) == 0 and (b & 0x7fffffff) == 0:
        return a & b & 0x80000000
    q = frac(a) + frac(b)
    return rnd(q)


def neg(a):
    return a ^ 0x80000000


def mul(a, b, ftz=True):
    if ftz:
        a, b = flush(a), flush(b)
    if is_nan(a) or is_nan(b):
        return QNAN
    s = (a ^ b) & 0x80000000
    if is_inf(a) or is_inf(b):
        if (a & 0x7fffffff) == 0 or (b & 0x7fffffff) == 0:
            return QNAN
        return s | INF
    if (a & 0x7fffffff) == 0 or (b & 0x7fffffff) == 0:
        return s
    return rnd(frac(a) * frac(b))


def fma(a, b, c, ftz=True):
    if ftz:
        a, b, c = flush(a), flush(b), flush(c)
    if is_nan(a) or is_nan(b) or is_nan(c):
        return QNAN
    az, bz = (a & 0x7fffffff) == 0, (b & 0x7fffffff) == 0
    if is_inf(a) or is_inf(b):
        if az or bz:
            return QNAN
        p = ((a ^ b) & 0x80000000) | INF
        if is_inf(c) and (p ^ c) >> 31:
            return QNAN
        return p
    if is_inf(c):
        return c
    if az or bz:
        return add((a ^ b) & 0x80000000, c, ftz=False)
    return rnd(frac(a) * frac(b) + frac(c), neg_zero=False)


def to_int_sat(a, signed=True):
    """float -> int32 / uint32 with saturation, NaN -> 0 (ISA reference 7.6: mode 5 = signed saturating, NaN -> 0)"""
    if is_nan(a):
        return 0
    if is_inf(a):
        hi = (1 << 31) - 1 if signed else M32
        return (hi if not a >> 31 else (1 << 31 if signed else 0)) & M32
    x = frac(a)
    n = x.numerator // x.denominator if x >= 0 else -((-x).numerator // (-x).denominator)   # trunc toward zero
    lo, hi = (-(1 << 31), (1 << 31) - 1) if signed else (0, M32)
    return max(lo, min(hi, n)) & M32


def from_int(v, signed=True):
    v &= M32
    if signed and v >> 31:
        v -= 1 << 32
    return rnd(Fraction(v))


def approx(fn, a):
    """1-ulp approximations (rcp, rsqrt, exp2, log2): correctly rounded here; denormal input gives +-inf (render reference 11.4) except exp2"""
    return fn(a)


def rcp(a):
    if is_nan(a):
        return QNAN
    if is_denorm(a) or (a & 0x7fffffff) == 0:
        return (a & 0x80000000) | INF
    if is_inf(a):
        return a & 0x80000000
    return rnd(1 / frac(a))


def rsqrt(a):
    if is_nan(a) or (a >> 31 and (a & 0x7fffffff) != 0):
        return QNAN
    if is_denorm(a) or (a & 0x7fffffff) == 0:
        return (a & 0x80000000) | INF
    if is_inf(a):
        return 0
    x = frac(a)
    return f2b(1.0 / math.sqrt(float(x)))


def sincos_prim(a):
    """op3968 (INTEGRATION 016.1): the primitive of Apple's sin / cos, sin(pi/2 s) / s for s in [-1, 1] (Apple computes sin x = op3968(s) * s). Modelled as the rounded exact value;
    the M5 results of c_f32_math1 (64 sin + 64 cos through Apple's whole sequence) are bit-exact for 112 / 128 and within 2 ulp for the rest. Outside [-1, 1] the hardware is not
    known (GAP, INTERP-GAPS.md): the same formula is used, the sequence only gets there for |x| > 2^22 pi/2 or inf, where its last select discards the value. Denormal input is
    flushed (0 -> pi/2), inf and NaN give NaN."""
    if is_nan(a) or is_inf(a):
        return QNAN
    a = flush(a)
    x = b2f(a)
    if x == 0.0:
        return f2b(math.pi / 2)
    return f2b(math.sin(math.pi / 2 * x) / x)


def exp2(a):
    if is_nan(a):
        return QNAN
    if is_inf(a):
        return 0 if a >> 31 else INF
    try:
        return f2b(2.0 ** b2f(a))
    except OverflowError:
        return INF


def log2(a):
    if is_nan(a) or (a >> 31 and (a & 0x7fffffff) != 0):
        return QNAN
    if is_denorm(a) or (a & 0x7fffffff) == 0:
        return 0xff800000
    if is_inf(a):
        return INF
    return f2b(math.log2(float(frac(a))))


def lt(a, b):
    """ordered a < b (flushed zeros compare equal)"""
    if is_nan(a) or is_nan(b):
        return False
    return frac_or_inf(a) < frac_or_inf(b)


def eq(a, b):
    if is_nan(a) or is_nan(b):
        return False
    return frac_or_inf(a) == frac_or_inf(b)


def frac_or_inf(a):
    if is_inf(a):
        return math.inf if not a >> 31 else -math.inf
    return float(frac(a))
