#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen sampled textures and samplers (M3c): the fragment-stage texture state, the sampler state, the memory image of the sampled texture.

Nothing here reads a capture.  Inputs: the scene description (texture, sampler), the tables below (status P / H, evidence = the corpus-3 scene named), reference 5.9 / 6.1.

    state_spec(tex)            fields of the TexStateRead of a sampled texture (without the two addresses)
    sampler_spec(smp)          fields of the 8-byte Sampler of a user sampler
    texture_memory(tex)        (data bytes, tag bytes or b'', compressed) = the bytes the driver leaves in the texture allocation after the upload
    placement(tex)             offset of the allocation in the constants pool (rule texture_placement)

Texture contents are generated from the generator rule of the description (`contents.generator`, the rule is stated in `contents.description`): texel8_pattern, hash_bytes,
half_ramp, float_ramp, bc1_blocks, bc3_blocks, astc4_void_extent_blocks, r3_ctex_blocks.  Every generator is a pure function of the description, so the memory is DERIVED, not captured
(the test compares it with the capture's texture memory for every textured scene of corpus 3).
"""
import collections
import struct

try:
    from . import fbc, formats
except ImportError:
    import fbc
    import formats

M32 = 0xffffffff
# ---------------------------------------------------------------- formats
SF = collections.namedtuple('SF', 'hi lo swz bpp block srgb')           # block = (block width, block height, block bytes) for the block formats, else None
RGBA, RGBZ1 = ('R', 'G', 'B', 'A'), ('R', 'G', 'B', 'One')
SAMPLED_FORMATS = {
    # plain colour formats: code (hi, lo) and read swizzle as the render-target rows of formats.py (P: r_texf_*; the sRGB bit of a sampled texture is word 3 bit 12 like the D1 sets, not bit 29)
    'rgba8_unorm':      SF(0, 10, RGBA, 4, None, False),
    'bgra8_unorm':      SF(0, 10, ('B', 'G', 'R', 'A'), 4, None, False),
    'rgba8_unorm_srgb': SF(0, 10, RGBA, 4, None, True),
    'r8_unorm':         SF(0, 0, ('R', 'Zero', 'Zero', 'One'), 1, None, False),
    'rg8_unorm':        SF(2, 2, ('R', 'G', 'Zero', 'One'), 2, None, False),
    'rgb10a2_unorm':    SF(2, 9, RGBA, 4, None, False),
    'rgba16_float':     SF(2, 140, RGBA, 8, None, False),
    'rgba32_float':     SF(0, 142, RGBA, 16, None, False),
    # block formats (H: one scene each)
    'bc1_rgba':         SF(0, 29, RGBA, 0, (4, 4, 8), False),
    'bc3_rgba':         SF(2, 29, RGBA, 0, (4, 4, 16), False),
    'bc4_r_unorm':      SF(3, 29, ('R', 'Zero', 'Zero', 'One'), 0, (4, 4, 8), False),
    'bc5_rg_unorm':     SF(0, 30, ('R', 'G', 'Zero', 'One'), 0, (4, 4, 16), False),
    'bc6h_rgb_ufloat':  SF(2, 158, RGBZ1, 0, (4, 4, 16), False),
    'bc7_rgba_unorm':   SF(3, 30, RGBA, 0, (4, 4, 16), False),
    'etc2_rgb8':        SF(0, 22, RGBZ1, 0, (4, 4, 8), False),
    'eac_r11_unorm':    SF(3, 22, ('R', 'Zero', 'Zero', 'One'), 0, (4, 4, 8), False),
    'eac_rg11_unorm':   SF(0, 23, ('R', 'G', 'Zero', 'One'), 0, (4, 4, 16), False),
    'eac_rgba8':        SF(1, 22, RGBA, 0, (4, 4, 16), False),
    'astc_4x4_ldr':     SF(0, 24, RGBA, 0, (4, 4, 16), False),
    'astc_8x8_ldr':     SF(3, 25, RGBA, 0, (8, 8, 16), False),
    'astc_8x8_hdr':     SF(3, 153, RGBA, 0, (8, 8, 16), False),
}
TEX_TYPE = {'2d': 'Tex2D', '2d_array': 'Tex2DArray', '3d': 'Tex3D', 'cube': 'TexCube'}
RAW_TAG = {1: 0x1f, 2: 0x3f, 4: 0x7f, 8: 0xff, 16: 0xff}


class Unsupported(ValueError):
    def __init__(self, feature, detail=None):
        ValueError.__init__(self, detail or feature)
        self.feature, self.detail = feature, detail or feature


def check(tex):
    if tex.format not in SAMPLED_FORMATS:
        raise Unsupported('texture format %s' % tex.format, 'texture format %s has no row (code / swizzle not derived)' % tex.format)
    if tex.type not in TEX_TYPE:
        raise Unsupported('texture type %s' % tex.type)
    if tex.storage != 'shared':
        raise Unsupported('private texture', 'a private texture is filled by a blit (not a CPU upload): not modelled')
    sf = SAMPLED_FORMATS[tex.format]
    if sf.block is not None and (tex.mip_levels != 1 or tex.type != '2d'):
        raise Unsupported('block-compressed texture with levels / slices')
    if tex.contents is None:
        raise Unsupported('texture without contents')


def is_compressed(tex):
    """H (r_tex_* / r_texf_* against r3_tex_*): a 2-D texture of a plain colour format is allocated with a tag plane and marked compressed (lossless) in its state; arrays, cubes, 3-D textures
    and the block formats are plain memory (31 captured scenes, the rule has no counter-example)"""
    return tex.type == '2d' and SAMPLED_FORMATS[tex.format].block is None


# ---------------------------------------------------------------- generators
def hash32(x):
    x &= M32
    x ^= x >> 16
    x = x * 0x7feb352d & M32
    x ^= x >> 15
    x = x * 0x846ca68b & M32
    x ^= x >> 16
    return x


def _texel8(x, y, level, slice_):
    return bytes(((0x10 * x + 1 + slice_ * 64) & 0xff, (0x10 * y + 2) & 0xff, (0x40 + level * 0x30 + slice_ * 8 + (x ^ y)) & 0xff, 0xff))


def level_dims(tex, level):
    return max(1, tex.width >> level), max(1, tex.height >> level)


def slices_of(tex, level=0):
    if tex.type == '3d':
        return max(1, tex.depth >> level)
    if tex.type == 'cube':
        return 6
    return max(1, tex.array_length)


def level_image(tex, level, slice_):
    """linear bytes of one (level, slice) as the generator rule states: rows tightly packed (block formats: block order)"""
    g = tex.contents.generator
    w, h = level_dims(tex, level)
    sf = SAMPLED_FORMATS[tex.format]
    if g == 'texel8_pattern':
        out = bytearray()
        for y in range(h):
            for x in range(w):
                if tex.type == '3d':
                    out += _texel8(x + slice_, y, level, slice_)         # 3-D: texel (x, y, z) uses x' = x + z and slice' = z
                else:
                    out += _texel8(x, y, level, slice_)
        return bytes(out)
    n = w * h * sf.bpp
    if g == 'hash_bytes':
        return bytes(hash32(k + level * 977) & 0xff for k in range(n))
    if g == 'half_ramp':
        return b''.join(struct.pack('<e', ((k * 37) % 256) / 255.0) for k in range(w * h * 4))
    if g == 'float_ramp':
        return b''.join(struct.pack('<f', ((k * 37) % 256) / 255.0) for k in range(w * h * 4))
    nblocks = ((w + sf.block[0] - 1) // sf.block[0]) * ((h + sf.block[1] - 1) // sf.block[1]) if sf.block else 0
    if g == 'bc1_blocks':
        return b''.join(bytes((0x00, 0xf8, 0x1f, 0x00)) + struct.pack('<I', hash32(k)) for k in range(nblocks))
    if g == 'bc3_blocks':
        out = bytearray()
        for k in range(nblocks):
            b = bytearray(16)
            b[0], b[1] = 0xff, 0x20
            for i in range(2, 8):
                b[i] = hash32(k * 8 + i) & 0xff
            b[8:12] = bytes((0x00, 0xf8, 0x1f, 0x00))
            b[12:16] = struct.pack('<I', hash32(k))
            out += b
        return bytes(out)
    if g in ('astc4_void_extent_blocks', 'r3_ctex_blocks'):
        out = bytearray()
        kind = tex.contents.params.get('kind', 0)
        HV = (0x3400, 0x3800, 0x3a00, 0x3b00, 0x3c00, 0x3000, 0x2c00, 0x3900)
        for k in range(nblocks):
            b = bytearray(16 if sf.block[2] == 16 else 8)
            if g == 'r3_ctex_blocks':
                for i in range(len(b)):
                    b[i] = hash32(k * 131 + i * 7 + kind * 977 + 3) & 0xff
            if g == 'r3_ctex_blocks' and kind == 7:                              # BC6H: b[0] &= 0xfc
                b[0] &= 0xfc
            if g == 'r3_ctex_blocks' and kind == 8:                              # BC7: b[0] = 0x40 | (b[0] & 0x80)
                b[0] = 0x40 | (b[0] & 0x80)
            if g == 'astc4_void_extent_blocks' or kind in (9, 10):          # r3_ctex kinds 9 / 10 = ASTC 8x8 LDR / HDR: void-extent blocks over the hash; the other kinds keep the hash bytes
                b[0:8] = b'\xff' * 8
                b[0], b[1] = 0xfc, (0xff if kind == 10 else 0xfd)
                if kind == 10:
                    b[8:16] = struct.pack('<4H', HV[k % 8], HV[(k // 2) % 8], HV[(k // 3) % 8], 0x3c00)
                elif g == 'r3_ctex_blocks':
                    b[8:16] = struct.pack('<4H', 0x1000 * (k % 16) & 0xffff, (0x0800 * (k % 7) + 0x4000) & 0xffff, (0x3000 + 0x200 * (k % 9)) & 0xffff, 0xffff)
                else:
                    b[8:16] = struct.pack('<4H', 0x1000 * (k % 16) & 0xffff, (0x0800 * (k % 7) + 0x4000) & 0xffff, (0x3000 + 0x400 * level) & 0xffff, 0xffff)
            out += b
        return bytes(out)
    raise Unsupported('texture generator %s' % g, 'texture generator %s has no implementation' % g)


# ---------------------------------------------------------------- storage
def _rup(n, a):
    return (n + a - 1) // a * a


def memory(tex):
    """(data bytes, tag bytes, compressed).  Layout (H, checked against the capture memory of every textured scene):
    * block formats: the blocks in row-major order, nothing else;
    * a 2-D colour texture (compressed class): levels one after the other, every level in the Morton / tile storage of fbc.Layout of its size padded to 128 bytes (fbc.Layout.data of the whole chain),
      followed by the tag plane, filled with the raw tag of the bytes per pixel (0x7f for 4 B);
    * array / cube / 3-D colour textures: slice s of level 0 at s * slice bytes (the Morton image of one slice, padded to 128 bytes), no tag plane."""
    check(tex)
    sf = SAMPLED_FORMATS[tex.format]
    if sf.block is not None:                             # blocks in Morton order over the block grid (H: r_tex_bc1: generator blocks 0 1 4 5 2 3 ...), the block taking the place of a texel of fbc.Layout
        img = level_image(tex, 0, 0)
        gw, gh = (tex.width + sf.block[0] - 1) // sf.block[0], (tex.height + sf.block[1] - 1) // sf.block[1]
        bb = sf.block[2]
        Ll = fbc.Layout(gw, gh, bb)
        data = bytearray(Ll.data)
        for by in range(gh):
            for bx in range(gw):
                o = Ll.px_off(bx, by)
                data[o:o + bb] = img[(by * gw + bx) * bb:(by * gw + bx + 1) * bb]
        return bytes(data), b'', False
    bpp = sf.bpp
    comp = is_compressed(tex)
    if tex.type == '2d':
        L = fbc.Layout(tex.width, tex.height, bpp, 1, tex.mip_levels)
        data = bytearray(L.data)
        off = 0
        for lv in range(tex.mip_levels):
            w, h = level_dims(tex, lv)
            Ll = fbc.Layout(w, h, bpp)
            img = level_image(tex, lv, 0)
            for y in range(h):
                for x in range(w):
                    o = off + Ll.px_off(x, y)
                    data[o:o + bpp] = img[(y * w + x) * bpp:(y * w + x + 1) * bpp]
            off += Ll.data if lv == 0 and tex.mip_levels == 1 else _rup(Ll.data, 128)
        tag = bytes([RAW_TAG[bpp]]) * L.meta
        return bytes(data), tag, True
    if tex.mip_levels != 1:
        raise Unsupported('mip levels of array / cube / 3-D textures')
    w, h = tex.width, tex.height
    Ll = fbc.Layout(w, h, bpp)
    stride = _rup(Ll.data, 128)
    n = slices_of(tex)
    data = bytearray(stride * n)
    for z in range(n):
        img = level_image(tex, 0, z)
        for y in range(h):
            for x in range(w):
                o = z * stride + Ll.px_off(x, y)
                data[o:o + bpp] = img[(y * w + x) * bpp:(y * w + x + 1) * bpp]
    return bytes(data), b'', False


def texture_memory(tex):
    d, t, c = memory(tex)
    return d, t, c


# ---------------------------------------------------------------- state
def state_spec(tex, data_bytes):
    """TexStateRead fields (typed names) of the sampled texture, without base / tag.  Word layout: texfmt.build_state / reference 5.9.  `data_bytes` is not used by the fields (kept for symmetry)"""
    check(tex)
    sf = SAMPLED_FORMATS[tex.format]
    comp = is_compressed(tex)
    spec = {'type': TEX_TYPE[tex.type], 'format_hi': sf.hi, 'format_lo': sf.lo, 'swz_r': sf.swz[0], 'swz_g': sf.swz[1], 'swz_b': sf.swz[2], 'swz_a': sf.swz[3],
            'width_m1': tex.width - 1, 'height_m1': tex.height - 1}
    if tex.mip_levels > 1:
        spec['multi_level'] = True
        spec['levels_m1'] = tex.mip_levels - 1
    if tex.type in ('2d_array', '3d'):
        spec['depth_m1'] = (tex.array_length if tex.type == '2d_array' else tex.depth) - 1
    if tex.type == 'cube' and tex.array_length > 1:
        spec['depth_m1'] = tex.array_length * 6 - 1
    if comp:
        spec['compressed_w1'] = True
        spec['compressed_w3'] = True
    if sf.srgb:
        spec['unk_00c_b12'] = 1                           # sampled sRGB: word 3 bit 12 (capture r_texf_srgb), not bit 29 as reference 5.9 says
    return spec


# ---------------------------------------------------------------- sampler
FILTER = {'nearest': 'Nearest', 'linear': 'Linear'}
MIP = {'none': 'None', 'nearest': 'Nearest', 'linear': 'Linear'}
WRAP = {'clamp_to_edge': 'ClampToEdge', 'repeat': 'Repeat', 'mirror_repeat': 'Mirror', 'clamp_to_border': 'Border'}
BORDER = {'transparent_black': 0, 'opaque_black': 1, 'opaque_white': 2}
LOD_MAX = 15.0


def sampler_spec(s):
    """Sampler fields of a user sampler: filters, wrap modes, min / max LOD clamp (max 15.0 when the clamp is unbounded), log2 of the anisotropy, border colour code, pixel_coords = not normalized,
    compare_unk = 15 (every captured user sampler has compare 'never': the compare function is not derived: other compare values are refused)"""
    if s.compare != 'never':
        raise Unsupported('sampler compare function %s' % s.compare, 'sampler compare %s: the compare_unk word is only known for "never" (15)' % s.compare)
    for k, v in (('address_s', s.address_s), ('address_t', s.address_t), ('address_r', s.address_r)):
        if v not in WRAP:
            raise Unsupported('sampler address mode %s' % v)
    if s.max_anisotropy not in (1, 2, 4, 8, 16):
        raise Unsupported('sampler anisotropy %d' % s.max_anisotropy)
    spec = {'mag_filter': FILTER[s.mag_filter], 'min_filter': FILTER[s.min_filter], 'mip_filter': MIP[s.mip_filter], 'wrap_s': WRAP[s.address_s], 'wrap_t': WRAP[s.address_t],
            'wrap_r': WRAP[s.address_r], 'max_lod': min(LOD_MAX, s.lod_max_clamp), 'compare_unk': 0xf}
    if s.lod_min_clamp:
        spec['min_lod'] = s.lod_min_clamp
    if s.max_anisotropy > 1:
        spec['log2_aniso'] = s.max_anisotropy.bit_length() - 1
    if s.border_color != 'transparent_black':
        spec['border_colour'] = BORDER[s.border_color]
    if not s.normalized_coordinates:
        spec['pixel_coords'] = True
    return spec


# ---------------------------------------------------------------- placement
TEX_COMPRESSED_OFFSET = 0x5000
TEX_PLAIN_OFFSET = 0x4f00


def placement(tex, buffer_bytes=0):
    """offset of the texture memory (data, then the tag plane) in the constants pool: layout.SmallHeap (ONE allocator rule, H): the cursor starts at 0x4d00 + the bound buffers, a block of 0x1000 bytes or more
    is aligned to 0x1000.  `buffer_bytes` = the bound buffers rounded to 0x100 (0x200 in every textured corpus scene: +0x4f00 for a plain texture, +0x5000 with a tag plane)"""
    data, tag, comp = texture_memory(tex)
    try:
        from . import layout as _L
    except ImportError:
        import layout as _L
    return _L.small_alloc_offset(len(data) + len(tag), buffer_bytes, bool(tag))


def placement_constant(tex):
    """offset of the texture allocation in the constants pool (rule texture_placement, H: 31 textured scenes, one texture each): a compressed (tag plane) texture at +0x5000, a plain one at
    +0x4f00 (the small-allocation heap of the pool is bumped from +0x4f00; storage with a tag plane is aligned to 0x1000, plain storage to 0x100)"""
    return TEX_COMPRESSED_OFFSET if is_compressed(tex) else TEX_PLAIN_OFFSET


# ---------------------------------------------------------------- the driver's sampler record in the scene block (inline layout regime)
SAMPLER_WRAP = {'clamp_to_edge': 0, 'mirror_clamp_to_edge': 5, 'repeat': 1, 'mirror_repeat': 2, 'clamp_to_zero': 3, 'clamp_to_border': 3}
SAMPLER_COMPARE = {'never': 7, 'less': 2, 'equal': 4, 'less_equal': 0, 'greater': 3, 'not_equal': 5, 'greater_equal': 1, 'always': 6}
SAMPLER_BORDER = {'transparent_black': 0, 'opaque_black': 1, 'opaque_white': 2}


def sampler_word(s):
    """the hardware sampler word (64 bit) of a sampler description, a pure function of the sampler (P, static analysis sampler record: AGXMetalG17X SamplerStateFields::SamplerStateFields;
    the bit positions are P, the descriptor getter identities H):
      bits 0-9 min(lodMin, lodMax) * 64 (0..960), 10-19 lodMax * 64 (clamped to 960), 20-22 ceil(log2(maxAnisotropy)) when >= 2 (normalized coordinates), 23 mag filter linear, 25 min filter linear,
      27 / 28 mip filter nearest / linear, 29-31 / 32-34 / 35-37 wrap S / T / R (clampToEdge 0, repeat 1, mirrorRepeat 2, clampToZero / clampToBorder 3, mirrorClampToEdge 5), 38 not normalized,
      39-41 compare function code with bit 42 set (all 10 corpus samplers: never = 7: 0x0780), 61-62 border colour (opaque black 1, opaque white 2).
    Outside what the corpus shows: nearest mip filter (bits 39-40 are mip bits there: not captured), non-normalized coordinates, a custom border, a LOD bias (not in the description)"""
    if s.mip_filter == 'nearest' or not s.normalized_coordinates or s.border_color not in SAMPLER_BORDER or s.compare not in SAMPLER_COMPARE or s.min_filter not in ('nearest', 'linear') \
            or s.mag_filter not in ('nearest', 'linear') or any(a not in SAMPLER_WRAP for a in (s.address_s, s.address_t, s.address_r)):
        raise Unsupported('sampler outside the driver sampler encoder', 'nearest mip filter / pixel coordinates / custom border / unknown address mode are not captured (the mip bits at 39-40 are unverified)')
    lod_max = min(max(int(s.lod_max_clamp * 64) if s.lod_max_clamp < 1e6 else 960, 0), 960)
    lod_min = min(max(int(s.lod_min_clamp * 64), 0), lod_max, 960)
    w = lod_min | lod_max << 10
    if s.max_anisotropy >= 2:
        w |= (s.max_anisotropy - 1).bit_length() << 20
    if s.mag_filter == 'linear':
        w |= 1 << 23
    if s.min_filter == 'linear':
        w |= 1 << 25
    if s.mip_filter == 'linear':
        w |= 1 << 28
    w |= SAMPLER_WRAP[s.address_s] << 29 | SAMPLER_WRAP[s.address_t] << 32 | SAMPLER_WRAP[s.address_r] << 35
    w |= SAMPLER_COMPARE[s.compare] << 39 | 1 << 42
    w |= SAMPLER_BORDER[s.border_color] << 61
    return w


def sampler_record(s):
    """the 8 bytes at +0x40 of the 'scene' block of the constants pool (user vertex_buffer_va) that the driver writes for the bound sampler in the inline layout regime (the region-regime r3_tex_* scenes
    have zeros there): the hardware sampler word (sampler_word)"""
    return struct.pack('<Q', sampler_word(s))
