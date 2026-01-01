# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Sampled textures of the scene descriptions: the named generators materialised, and a sampler (nearest / linear / mip, address modes, border colours).

The generator rules are stated in words in each description's `contents.description` and in SCENES.md; they are re-implemented here (the builder's
materialiser did not exist when this module was written: if tools/agxgen later gets one, it can replace `generate()`).  Compressed formats (bc*, eac*, etc2, astc) are NOT
implemented: `generate` raises `Unsupported`.

Sampling rules (status): nearest = floor(u * size) then the address mode (P); linear = 2x2 (3x3x3 not needed) weights from the fractional part of u * size - 0.5 in exact
arithmetic (H: hardware quantises the weights, unknown to us -> such pixels are classified 'approx' by the pipeline); mip level from the screen-space derivatives of
the coordinate, lod = log2(max(|dP/dx|, |dP/dy|)) in texels, level / trilinear per the sampler (H: hardware lod arithmetic unknown).
"""
import math
import struct

from . import pixfmt


class Unsupported(Exception):
    """the description needs something the reference rasteriser does not implement; .feature is a short stable key"""

    def __init__(self, feature, detail=''):
        super().__init__('%s%s' % (feature, (': ' + detail) if detail else ''))
        self.feature = feature
        self.detail = detail


def hash32(x):
    x &= 0xffffffff
    x ^= x >> 16
    x = (x * 0x7feb352d) & 0xffffffff
    x ^= x >> 15
    x = (x * 0x846ca68b) & 0xffffffff
    x ^= x >> 16
    return x


def level_size(t, level):
    return max(1, t.width >> level), max(1, t.height >> level), max(1, t.depth >> level) if t.type == '3d' else 1


class Tex:
    """levels[level][slice] = list of w*h (or w*h*d for 3d) decoded 4-tuples; sizes[level] = (w, h, d)"""

    def __init__(self, desc):
        self.desc = desc
        self.type = desc.type
        self.format = desc.format
        self.levels = []
        self.sizes = []
        self.nslices = 6 if desc.type == 'cube' else (desc.array_length if desc.type == '2d_array' else 1)
        self.approx_decode = False


def _rgb565(v):
    r, g, b = v >> 11, (v >> 5) & 63, v & 31
    return ((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2))


def _bc1_block(b, allow_alpha=True):
    """16 texels (row-major) of 8-bit (r, g, b, a) of one BC1 block"""
    c0, c1 = b[0] | b[1] << 8, b[2] | b[3] << 8
    e0, e1 = _rgb565(c0), _rgb565(c1)
    if c0 > c1 or not allow_alpha:
        # OBSERVED (r_tex_bc1, r_tex_bc3): the 4-colour palette entries are interpolated with the 6-bit weights 21/64 and 43/64 ((c0 * (64 - w) + c1 * w + 32) >> 6), e.g. red 255 and blue 255 give
        # (171, 0, 84) and (84, 0, 171), not (170, 0, 85) and (85, 0, 170) of the (2 c0 + c1) / 3 formula
        pal = [e0 + (255,), e1 + (255,), tuple((e0[i] * 43 + e1[i] * 21 + 32) >> 6 for i in range(3)) + (255,), tuple((e0[i] * 21 + e1[i] * 43 + 32) >> 6 for i in range(3)) + (255,)]
    else:
        pal = [e0 + (255,), e1 + (255,), tuple((e0[i] + e1[i]) // 2 for i in range(3)) + (255,), (0, 0, 0, 0)]
    sel = b[4] | b[5] << 8 | b[6] << 16 | b[7] << 24
    return [pal[(sel >> (2 * i)) & 3] for i in range(16)]


def _bc4_block(b):
    """16 values 0..255 of one BC4 / BC3-alpha block (8 bytes)"""
    a0, a1 = b[0], b[1]
    # the same 6-bit-weight interpolation as BC1 (observed there: 21/64, 43/64); (x + 32) >> 6 fits 208 of 210 palette entries seen in r3_tex_bc4 / bc5 (the two misses are exact halves, (135, 151) sel 3 / 4, which the GPU rounds down while it rounds the other ties up)
    W8 = (0, 9, 18, 27, 37, 46, 55, 64)
    W6 = (0, 13, 26, 38, 51, 64)          # OBSERVED (r3_tex_bc4: 33 of 33 mode-6 palette entries): round(k * 64 / 5); the 8-level mode uses 0, 9, 18, 27, 37, 46, 55, 64 (observed)
    if a0 > a1:
        pal = [a0, a1] + [(a0 * (64 - W8[k]) + a1 * W8[k] + 32) >> 6 for k in range(1, 7)]
    else:
        pal = [a0, a1] + [(a0 * (64 - W6[k]) + a1 * W6[k] + 32) >> 6 for k in range(1, 5)] + [0, 255]
    bits = int.from_bytes(bytes(b[2:8]), 'little')
    return [pal[(bits >> (3 * i)) & 7] for i in range(16)]


_BLOCK_BYTES = {'bc1_rgba': 8, 'bc3_rgba': 16, 'bc4_r_unorm': 8, 'bc5_rg_unorm': 16}


def _block_data(t, gen, params, lv, nblocks):
    """bytes of every block of a level (the generators of SCENES.md)"""
    bb = _BLOCK_BYTES[t.format]
    out = []
    for k in range(nblocks):
        if gen == 'bc1_blocks':
            out.append(bytes([0x00, 0xf8, 0x1f, 0x00]) + struct.pack('<I', hash32(k)))
        elif gen == 'bc3_blocks':
            out.append(bytes([0xff, 0x20]) + bytes(hash32(k * 8 + i) & 0xff for i in range(2, 8)) + bytes([0x00, 0xf8, 0x1f, 0x00]) + struct.pack('<I', hash32(k)))
        elif gen == 'r3_ctex_blocks':
            out.append(bytes(hash32(k * 131 + i * 7 + params['kind'] * 977 + 3) & 0xff for i in range(bb)))
        else:
            raise Unsupported('texture_generator', gen)
    return out


def _decode_compressed(t, gen, params):
    tx = Tex(t)
    tx.approx_decode = True            # block decode arithmetic (palette interpolation rounding) is implementation defined
    for lv in range(t.mip_levels):
        w, h, d = level_size(t, lv)
        tx.sizes.append((w, h, d))
        bw, bh = (w + 3) // 4, (h + 3) // 4
        blocks = _block_data(t, gen, params, lv, bw * bh)
        px = [None] * (w * h)
        for k, b in enumerate(blocks):
            if t.format == 'bc1_rgba':
                tex = [tuple(v / 255.0 for v in p) for p in _bc1_block(b)]
            elif t.format == 'bc3_rgba':
                a = _bc4_block(b[:8])
                tex = [tuple(v / 255.0 for v in (p[0], p[1], p[2], a[i])) for i, p in enumerate(_bc1_block(b[8:], False))]
            elif t.format == 'bc4_r_unorm':
                tex = [(v / 255.0, 0.0, 0.0, 1.0) for v in _bc4_block(b)]
            else:
                r, g = _bc4_block(b[:8]), _bc4_block(b[8:])
                tex = [(r[i] / 255.0, g[i] / 255.0, 0.0, 1.0) for i in range(16)]
            bx, by = k % bw, k // bw
            for i in range(16):
                x, y = bx * 4 + i % 4, by * 4 + i // 4
                if x < w and y < h:
                    px[y * w + x] = tex[i]
        tx.levels.append([px])
    return tx


def generate(t):
    """materialise a description.textures[] entry"""
    if t.format in _BLOCK_BYTES and t.contents is not None:
        return _decode_compressed(t, t.contents.generator, t.contents.params)
    if pixfmt.FORMATS.get(t.format) is None:
        raise Unsupported('texture_format_compressed', t.format)
    c = t.contents
    if c is None:
        raise Unsupported('texture_no_contents', t.name)
    gen = c.generator
    fm = pixfmt.FORMATS[t.format]
    tx = Tex(t)
    for lv in range(t.mip_levels):
        w, h, d = level_size(t, lv)
        tx.sizes.append((w, h, d))
        slices = []
        for sl in range(tx.nslices):
            px = []
            if gen == 'texel8_pattern':
                if fm.name != 'rgba8_unorm':
                    raise Unsupported('texture_generator', '%s with %s' % (gen, fm.name))
                zs = d if t.type == '3d' else 1
                for z in range(zs):
                    for y in range(h):
                        for x in range(w):
                            xx = x + z if t.type == '3d' else x
                            ss = z if t.type == '3d' else sl
                            px.append(((0x10 * xx + 1 + ss * 64) & 0xff, (0x10 * y + 2) & 0xff, (0x40 + lv * 0x30 + ss * 8 + (xx ^ y)) & 0xff, 0xff))
                px = [tuple(v / 255.0 for v in p) for p in px]
            elif gen == 'hash_bytes':
                n = w * h * fm.bpp
                data = bytes(hash32(k + lv * 977) & 0xff for k in range(n))
                px = [fm.decode(data[i * fm.bpp:(i + 1) * fm.bpp]) for i in range(w * h)]
            elif gen == 'half_ramp':
                vals = [float((k * 37) % 256) / 255.0 for k in range(w * h * 4)]
                data = b''.join(struct.pack('<e', v) for v in vals)
                px = [fm.decode(data[i * 8:(i + 1) * 8]) for i in range(w * h)]
            elif gen == 'float_ramp':
                vals = [float((k * 37) % 256) / 255.0 for k in range(w * h * 4)]
                px = [tuple(pixfmt.f32(v) for v in vals[i * 4:i * 4 + 4]) for i in range(w * h)]
            else:
                raise Unsupported('texture_generator', gen)
            slices.append(px)
        tx.levels.append(slices)
    return tx


# ------------------------------------------------------------------------------------------------ sampler
BORDER = {'transparent_black': (0.0, 0.0, 0.0, 0.0), 'opaque_black': (0.0, 0.0, 0.0, 1.0), 'opaque_white': (1.0, 1.0, 1.0, 1.0)}


def _addr(i, n, mode):
    """integer texel coordinate -> (index or None for border)"""
    if mode == 'clamp_to_edge':
        return min(max(i, 0), n - 1)
    if mode == 'repeat':
        return i % n
    if mode == 'mirror_repeat':
        m = i % (2 * n)
        return m if m < n else 2 * n - 1 - m
    if mode == 'mirror_clamp_to_edge':
        m = abs(i) if i >= 0 else -i - 1
        m = m % (2 * n) if m < 2 * n else n - 1
        return m if m < n else 2 * n - 1 - m
    if mode in ('clamp_to_border', 'clamp_to_zero'):
        return i if 0 <= i < n else None
    raise Unsupported('address_mode', mode)


class Sampler:
    def __init__(self, desc):
        self.d = desc
        if not desc.normalized_coordinates:
            raise Unsupported('sampler_unnormalized')
        if desc.compare != 'never':
            raise Unsupported('sampler_compare')
        self.border = (0.0, 0.0, 0.0, 0.0) if 'clamp_to_zero' in (desc.address_s, desc.address_t) else BORDER[desc.border_color]

    def _texel(self, tex, level, sl, x, y, z, ax, ay, az):
        w, h, d = tex.sizes[level]
        ix, iy = _addr(x, w, ax), _addr(y, h, ay)
        if ix is None or iy is None:
            return self.border
        if tex.type == '3d':
            iz = _addr(z, d, az)
            if iz is None:
                return self.border
            return tex.levels[level][0][(iz * h + iy) * w + ix]
        return tex.levels[level][sl][iy * w + ix]

    def _at_level(self, tex, level, sl, u, v, w3, filt):
        w, h, d = tex.sizes[level]
        ds = self.d
        x, y = u * w, v * h
        if filt == 'nearest':
            fx, fy = x - math.floor(x), y - math.floor(y)
            if min(fx, 1 - fx) < 0.02 or min(fy, 1 - fy) < 0.02:
                self.approx = True          # within 1/50 texel of a texel boundary the hardware's coordinate arithmetic decides the texel
            z = math.floor(w3 * d) if tex.type == '3d' else 0
            return self._texel(tex, level, sl, math.floor(x), math.floor(y), z, ds.address_s, ds.address_t, ds.address_r)
        if tex.type == '3d':
            raise Unsupported('sampler_linear_3d')
        x -= 0.5
        y -= 0.5
        x0, y0 = math.floor(x), math.floor(y)
        fx, fy = x - x0, y - y0
        if fx != 0.0 or fy != 0.0:
            self.approx = True              # filter weights are hardware arithmetic (H)
        out = [0.0, 0.0, 0.0, 0.0]
        for dy, wy in ((0, 1 - fy), (1, fy)):
            for dx, wx in ((0, 1 - fx), (1, fx)):
                wgt = wx * wy
                if wgt == 0.0:
                    continue
                t = self._texel(tex, level, sl, x0 + dx, y0 + dy, 0, ds.address_s, ds.address_t, ds.address_r)
                for i in range(4):
                    out[i] += wgt * t[i]
        return tuple(out)

    def sample(self, tex, coord, lod=None, grads=None, slice=0):
        """coord = (u, v[, w]); lod = explicit level; grads = ((dudx, dvdx), (dudy, dvdy)) in normalised units for the implicit lod"""
        ds = self.d
        self.approx = tex.approx_decode
        u, v = coord[0], coord[1]
        w3 = coord[2] if len(coord) > 2 else 0.0
        if tex.type == 'cube':
            sl, u, v = _cube(coord)
        else:
            sl = slice
        nlev = len(tex.sizes)
        if lod is None:
            if grads is not None and (ds.mip_filter != 'none' or ds.max_anisotropy > 1):
                w0, h0, _ = tex.sizes[0]
                rx = math.hypot(grads[0][0] * w0, grads[0][1] * h0)
                ry = math.hypot(grads[1][0] * w0, grads[1][1] * h0)
                if ds.max_anisotropy > 1:
                    big, small = max(rx, ry), min(rx, ry)
                    n = min(ds.max_anisotropy, max(1.0, math.ceil(big / small))) if small > 0 else 1.0
                    rho = big / n
                else:
                    rho = max(rx, ry)
                lod = math.log2(rho) if rho > 0 else -1000.0
                if ds.mip_filter != 'none' and lod > 0:
                    self.approx = True      # the lod arithmetic of the hardware is unknown
            else:
                lod = 0.0
        lod = min(max(lod, ds.lod_min_clamp), ds.lod_max_clamp)
        magn = lod <= 0.0
        filt = ds.mag_filter if magn else ds.min_filter
        if ds.mip_filter == 'none' or nlev == 1:
            lv = 0 if ds.mip_filter == 'none' or lod <= 0 else min(nlev - 1, int(math.floor(lod + 0.5)))
            if ds.mip_filter == 'none':
                lv = 0
            return self._at_level(tex, lv, sl, u, v, w3, filt)
        lod = max(0.0, min(lod, nlev - 1))
        if ds.mip_filter == 'nearest':
            return self._at_level(tex, int(math.floor(lod + 0.5)), sl, u, v, w3, filt)
        l0 = int(math.floor(lod))
        fr = lod - l0
        a = self._at_level(tex, l0, sl, u, v, w3, filt)
        if fr == 0.0 or l0 + 1 >= nlev:
            return a
        b = self._at_level(tex, l0 + 1, sl, u, v, w3, filt)
        return tuple(a[i] * (1 - fr) + b[i] * fr for i in range(4))


def _cube(c):
    x, y, z = c
    ax, ay, az = abs(x), abs(y), abs(z)
    if ax >= ay and ax >= az:
        face, sc, tc, ma = (0, -z, -y, ax) if x > 0 else (1, z, -y, ax)
    elif ay >= az:
        face, sc, tc, ma = (2, x, z, ay) if y > 0 else (3, x, -z, ay)
    else:
        face, sc, tc, ma = (4, x, -y, az) if z > 0 else (5, -x, -y, az)
    return face, 0.5 * (sc / ma + 1.0), 0.5 * (tc / ma + 1.0)
