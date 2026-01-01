# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Pixel formats of the reference rasteriser: float / integer channel values <-> memory bytes of the corpus formats.

Colour values travel through the rasteriser as 4-tuples (r, g, b, a) of Python numbers in the LOGICAL channel order (bgra8 is stored b, g, r, a but its tuple is r, g, b, a).
unorm / snorm / float formats hold floats (the value the format represents, e.g. 0x80 -> 128/255), integer formats hold ints.  `quantize(fmt, v)` is what a write
followed by a read gives back; every framebuffer write goes through it, so blending reads exactly the stored value.

Conversion rules (public API rules, status P unless said):
  float -> unorm n: clamp to [0,1], multiply by 2^n-1, round to nearest, ties to even (Metal spec 8.3.x says round to nearest even), NaN -> 0
  float -> snorm n: clamp to [-1,1], multiply by 2^(n-1)-1, round to nearest even; decode max(c / (2^(n-1)-1), -1)
  sRGB: linear -> sRGB with the standard piecewise curve then unorm8 (alpha is linear); decode through the standard curve
  float16 / float32: IEEE round to nearest even; float16 overflow -> inf
  rg11b10f: R, G 11 bits (5 exponent, 6 mantissa), B 10 bits (5, 5), no sign (negative -> 0), draws round toward zero (observed), clears to nearest (H), large values clamp to the maximum finite value (H: hardware may saturate to inf)
  uint / sint: value clamped to the range of the format
"""
import math
import struct


class FormatError(Exception):
    pass


def f32(x):
    """round a Python float to float32 (overflow -> +-inf)"""
    try:
        return struct.unpack('<f', struct.pack('<f', x))[0]
    except OverflowError:
        return math.copysign(math.inf, x)


def f16(x):
    try:
        return struct.unpack('<e', struct.pack('<e', x))[0]
    except OverflowError:
        return math.copysign(math.inf, x)


def _rne(x):
    return round(x)            # Python's round() is round-half-to-even


def to_unorm(v, n):
    if v != v:
        return 0
    m = (1 << n) - 1
    if v <= 0.0:
        return 0
    if v >= 1.0:
        return m
    return _rne(v * m)


def to_snorm(v, n):
    if v != v:
        return 0
    m = (1 << (n - 1)) - 1
    v = min(1.0, max(-1.0, v))
    return _rne(v * m)


def srgb_encode(c):
    if c != c or c <= 0.0:
        return 0.0
    if c >= 1.0:
        return 1.0
    if c <= 0.0031308:
        return 12.92 * c
    return 1.055 * (c ** (1.0 / 2.4)) - 0.055


def srgb_decode(s):
    if s <= 0.04045:
        return s / 12.92
    return ((s + 0.055) / 1.055) ** 2.4


_SRGB_DEC = [srgb_decode(i / 255.0) for i in range(256)]


def _f_to_small(v, ebits, mbits, rtz=True):
    """unsigned small float (no sign bit) of the value v >= 0"""
    if v != v or v <= 0.0:
        return 0
    bias = (1 << (ebits - 1)) - 1
    maxe = (1 << ebits) - 1
    if math.isinf(v):
        return maxe << mbits
    m, e = math.frexp(v)           # v = m * 2^e, 0.5 <= m < 1
    e -= 1
    m *= 2.0                        # 1 <= m < 2
    E = e + bias
    if E >= maxe:                   # saturate to the largest finite value
        return ((maxe - 1) << mbits) | ((1 << mbits) - 1)
    if E <= 0:                      # denormal
        q = (math.floor if rtz else _rne)(v / (2.0 ** (1 - bias - mbits)))
        return q if q < (1 << mbits) else (1 << mbits)
    q = (math.floor if rtz else _rne)((m - 1.0) * (1 << mbits))
    if q == (1 << mbits):
        q = 0
        E += 1
        if E >= maxe:
            return ((maxe - 1) << mbits) | ((1 << mbits) - 1)
    return (E << mbits) | q


def _small_to_f(bits, ebits, mbits):
    bias = (1 << (ebits - 1)) - 1
    e = bits >> mbits
    m = bits & ((1 << mbits) - 1)
    if e == 0:
        return m * (2.0 ** (1 - bias - mbits))
    if e == (1 << ebits) - 1:
        return math.inf if m == 0 else math.nan
    return (1.0 + m / (1 << mbits)) * (2.0 ** (e - bias))


class Fmt:
    """one colour format.  kind: unorm | snorm | float | uint | sint; chans: stored channels (1..4); bpp: bytes per pixel; order: logical channel index of each stored channel"""

    def __init__(self, name, kind, bpp, order, bits=None, srgb=False, packed=None):
        self.name, self.kind, self.bpp, self.order, self.bits, self.srgb, self.packed = name, kind, bpp, order, bits, srgb, packed
        self.chans = len(order)
        self.is_int = kind in ('uint', 'sint')

    # ------------------------------------------------------------------ quantisation / codec
    def quantize(self, v, clear=False):
        """the 4-tuple that reading the pixel back after writing v gives; clear=True: the conversion of a load-action clear value (round to nearest even for half floats)"""
        return self.decode(self.encode(v, clear))

    def encode(self, v, clear=False):
        k = self.kind
        if self.packed == 'rgb10a2':
            r, g, b, a = v
            w = to_unorm(r, 10) | to_unorm(g, 10) << 10 | to_unorm(b, 10) << 20 | to_unorm(a, 2) << 30
            return struct.pack('<I', w)
        if self.packed == 'rg11b10f':
            rz = not clear      # OBSERVED (r3_fmt_rg11b10f): a draw's float32 -> 11 / 10-bit float conversion truncates (round toward zero), like half targets
            w = _f_to_small(v[0], 5, 6, rz) | _f_to_small(v[1], 5, 6, rz) << 11 | _f_to_small(v[2], 5, 5, rz) << 22
            return struct.pack('<I', w)
        out = []
        for i in self.order:
            c = v[i]
            if k == 'unorm':
                if self.srgb and i < 3:
                    c = srgb_encode(c)
                out.append(to_unorm(c, self.bits))
            elif k == 'snorm':
                out.append(to_snorm(c, self.bits))
            elif k == 'float':
                out.append(c)
            elif k == 'uint':
                out.append(min(max(int(c), 0), (1 << self.bits) - 1))
            else:
                out.append(min(max(int(c), -(1 << (self.bits - 1))), (1 << (self.bits - 1)) - 1))
        if k == 'float':
            if self.bits == 16:
                return b''.join(_pk_e(c, clear) for c in out)
            return struct.pack('<%df' % len(out), *[f32(c) for c in out])
        fm = {(8, 'unorm'): 'B', (16, 'unorm'): 'H', (8, 'snorm'): 'b', (16, 'snorm'): 'h', (8, 'uint'): 'B', (16, 'uint'): 'H', (32, 'uint'): 'I', (32, 'sint'): 'i', (8, 'sint'): 'b'}[(self.bits, k)]
        return struct.pack('<%d%s' % (len(out), fm), *out)

    def decode(self, b):
        k = self.kind
        if self.packed == 'rgb10a2':
            w, = struct.unpack('<I', b)
            return ((w & 1023) / 1023.0, ((w >> 10) & 1023) / 1023.0, ((w >> 20) & 1023) / 1023.0, (w >> 30) / 3.0)
        if self.packed == 'rg11b10f':
            w, = struct.unpack('<I', b)
            return (_small_to_f(w & 2047, 5, 6), _small_to_f((w >> 11) & 2047, 5, 6), _small_to_f(w >> 22, 5, 5), 1.0)
        n = self.chans
        if k == 'float':
            vals = struct.unpack('<%de' % n, b) if self.bits == 16 else struct.unpack('<%df' % n, b)
        else:
            fm = {(8, 'unorm'): 'B', (16, 'unorm'): 'H', (8, 'snorm'): 'b', (16, 'snorm'): 'h', (8, 'uint'): 'B', (16, 'uint'): 'H', (32, 'uint'): 'I', (32, 'sint'): 'i', (8, 'sint'): 'b'}[(self.bits, k)]
            raw = struct.unpack('<%d%s' % (n, fm), b)
            if k == 'unorm':
                m = (1 << self.bits) - 1
                vals = [(_SRGB_DEC[c] if (self.srgb and idx < 3) else c / m) for idx, c in zip(self.order, raw)]
            elif k == 'snorm':
                m = (1 << (self.bits - 1)) - 1
                vals = [max(c / m, -1.0) for c in raw]
            else:
                vals = list(raw)
        out = [0, 0, 0, 1] if self.is_int else [0.0, 0.0, 0.0, 1.0]
        for i, c in zip(self.order, vals):
            out[i] = c
        return tuple(out)


RTZ_F16 = True      # OBSERVED on the GPU (r_fmt_rgba16f / r16f / rg16f / r_bl_f16 / r_mrt4_f16): a float32 value stored into a half render target by a draw is converted ROUND TOWARD ZERO;
# a load-action clear value is converted to nearest (r_bl_f16: clear 0.6 -> 0x38cd, not 0x38cc)


def _pk_e(c, clear=False):
    """float -> little-endian half bytes, round toward zero when RTZ_F16 (the GPU's observed render-target conversion), else to nearest even"""
    if c != c or math.isinf(c):
        return struct.pack('<e', c)
    if clear or not RTZ_F16:
        try:
            return struct.pack('<e', c)
        except OverflowError:
            return struct.pack('<e', math.copysign(math.inf, c))
    if abs(c) >= 65504.0:
        return struct.pack('<e', math.copysign(65504.0, c))
    h = struct.pack('<e', c)
    hv = struct.unpack('<e', h)[0]
    if abs(hv) > abs(c):
        b, = struct.unpack('<H', h)
        h = struct.pack('<H', b - 1)
    return h


FORMATS = {
    'rgba8_unorm': Fmt('rgba8_unorm', 'unorm', 4, (0, 1, 2, 3), 8),
    'rgba8_unorm_srgb': Fmt('rgba8_unorm_srgb', 'unorm', 4, (0, 1, 2, 3), 8, srgb=True),
    'bgra8_unorm': Fmt('bgra8_unorm', 'unorm', 4, (2, 1, 0, 3), 8),
    'r8_unorm': Fmt('r8_unorm', 'unorm', 1, (0,), 8),
    'rg8_unorm': Fmt('rg8_unorm', 'unorm', 2, (0, 1), 8),
    'r16_unorm': Fmt('r16_unorm', 'unorm', 2, (0,), 16),
    'rg16_unorm': Fmt('rg16_unorm', 'unorm', 4, (0, 1), 16),
    'rgba16_unorm': Fmt('rgba16_unorm', 'unorm', 8, (0, 1, 2, 3), 16),
    'rgba8_snorm': Fmt('rgba8_snorm', 'snorm', 4, (0, 1, 2, 3), 8),
    'r16_float': Fmt('r16_float', 'float', 2, (0,), 16),
    'rg16_float': Fmt('rg16_float', 'float', 4, (0, 1), 16),
    'rgba16_float': Fmt('rgba16_float', 'float', 8, (0, 1, 2, 3), 16),
    'r32_float': Fmt('r32_float', 'float', 4, (0,), 32),
    'rgba32_float': Fmt('rgba32_float', 'float', 16, (0, 1, 2, 3), 32),
    'r32_uint': Fmt('r32_uint', 'uint', 4, (0,), 32),
    'rgba8_uint': Fmt('rgba8_uint', 'uint', 4, (0, 1, 2, 3), 8),
    'rgba32_sint': Fmt('rgba32_sint', 'sint', 16, (0, 1, 2, 3), 32),
    'rgb10a2_unorm': Fmt('rgb10a2_unorm', 'unorm', 4, (0, 1, 2, 3), 10, packed='rgb10a2'),
    'rg11b10_float': Fmt('rg11b10_float', 'float', 4, (0, 1, 2), 11, packed='rg11b10f'),
}

DEPTH_FORMATS = ('depth32_float', 'depth16_unorm')


def get(name):
    try:
        return FORMATS[name]
    except KeyError:
        raise FormatError('colour format %s is not implemented' % name)


# ------------------------------------------------------------------ depth / stencil value codecs
def depth_quantize(fmt, z):
    """stored depth value of z (clamped to [0, 1]) in the depth format"""
    if z != z:
        z = 0.0
    z = min(1.0, max(0.0, z))
    if fmt == 'depth16_unorm':
        return to_unorm(z, 16) / 65535.0
    return f32(z)


def depth_bytes(fmt, vals):
    if fmt == 'depth16_unorm':
        return struct.pack('<%dH' % len(vals), *[to_unorm(v, 16) for v in vals])
    return struct.pack('<%df' % len(vals), *vals)
