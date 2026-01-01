# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Shader registry of the reference rasteriser.

Every shader of the corpus-3 scene descriptions is a tiny MSL function.  There is NO MSL compiler here: each supported function is transcribed by hand into a Python
function and registered under (function name, SHA-1 of its MSL source text, first 12 hex digits).  A description whose source text differs from the registered one
is refused (`Unsupported('shader_source_changed')`), a description with an unknown function is refused (`Unsupported('shader_missing')`).  Transcription conventions:

  vertex shader   fn(c, vid, iid, binst) -> VOut          c = VertexCtx (c.buf(slot) -> (bytes, offset), c.const(slot) -> bytes, c.attr(index) -> value)
  fragment shader fn(c, v) -> FOut                        v = dict name -> tuple of interpolated values; c = FragCtx (c.pos, c.front, c.sample_id, c.point_coord,
                                                          c.bary, c.sample(tex_slot, sampler_slot, coord, ...), c.ddx(name), c.ddy(name))
  float arithmetic is done in Python doubles and rounded to float32 where the MSL has float (outputs, hash code); `half` arithmetic rounds to float16 after every operation.
  fast-math is ignored.  `interp` maps a varying name to its interpolation qualifier (default 'perspective': perspective, noperspective, flat, centroid, sample).

`coverage()` lists registered / total functions over the 271 descriptions (see REFRAST.md for the table).
"""
import hashlib
import math
import struct

from .pixfmt import f32, f16
from .texture import Unsupported


def src_hash(source):
    return hashlib.sha1(source.encode()).hexdigest()[:12]


class VOut:
    __slots__ = ('pos', 'v', 'psize', 'layer', 'vp')

    def __init__(self, pos, v=None, psize=None, layer=None, vp=None):
        self.pos, self.v, self.psize, self.layer, self.vp = pos, v or {}, psize, layer, vp


class FOut:
    __slots__ = ('colors', 'depth', 'sample_mask', 'discard', 'src1', 'nonconst', 'pert')

    def __init__(self, colors=None, depth=None, sample_mask=None, discard=False, src1=None):
        self.colors, self.depth, self.sample_mask, self.discard, self.src1 = colors or {}, depth, sample_mask, discard, src1
        self.pert = []
        self.nonconst = False      # set by the pipeline: the shader read a varying that differs between the vertices (its result went through interpolation arithmetic)


class Entry:
    def __init__(self, name, stage, fn, h, interp, notes):
        self.name, self.stage, self.fn, self.hash, self.interp, self.notes = name, stage, fn, h, interp or {}, notes


REGISTRY = {}       # name -> {hash: Entry}
UNSUPPORTED_NAMES = {}   # name -> reason (functions that are known and deliberately not implemented)


def _reg(stage, name, h, interp=None, notes=''):
    def deco(fn):
        REGISTRY.setdefault(name, {})[h] = Entry(name, stage, fn, h, interp, notes)
        return fn
    return deco


def vertex(name, h, **kw):
    return _reg('vertex', name, h, **kw)


def fragment(name, h, **kw):
    return _reg('fragment', name, h, **kw)


def lookup(name, source):
    """the registered Entry for the function; refuses unknown functions and changed source text"""
    h = src_hash(source)
    ent = REGISTRY.get(name)
    if ent is None:
        raise Unsupported('shader_missing', '%s %s' % (name, UNSUPPORTED_NAMES.get(name, h)))
    e = ent.get(h)
    if e is None:
        raise Unsupported('shader_source_changed', '%s: registered %s, description has %s' % (name, ','.join(ent), h))
    return e


# ================================================================================================ helpers
_VTX = struct.Struct('<10f')            # Vtx: float4 pos, float4 col, float2 uv, float2 pad -> 48 bytes (pad not read)
VTX_STRIDE = 48


def _vtx(c, vid):
    b, o = c.buf(0)
    return _VTX.unpack_from(b, o + vid * VTX_STRIDE)


def _fp(*xs):
    return tuple(f32(x) for x in xs)


def _u32(x):
    return x & 0xffffffff


# ================================================================================================ vertex shaders: constant-array triangles
_P6 = ((-0.8, -0.8), (0.8, -0.8), (0.0, 0.8), (-0.8, 0.1), (0.8, 0.1), (0.0, 0.9))


@vertex('vs_min', '1428426cab78')
def vs_min(c, vid, iid, binst):
    x, y = _P6[vid]
    return VOut(_fp(x, y, 0.5, 1.0))


@vertex('vs_min2', 'b8f0ecfdbfd5')
def vs_min2(c, vid, iid, binst):
    x = 0.8 if vid == 1 else (0.0 if vid == 2 else -0.8)
    y = 0.8 if vid == 2 else -0.8
    return VOut(_fp(x, y, 0.5, 1.0))


@vertex('vs_full', '3982d51d0f89')
def vs_full(c, vid, iid, binst):
    x, y = ((-1.0, -1.0), (3.0, -1.0), (-1.0, 3.0))[vid]
    return VOut(_fp(x, y, 0.5, 1.0))


@vertex('vs_tilt', '92a780b2f26b')
def vs_tilt(c, vid, iid, binst):
    x, y = ((-0.8, -0.8), (0.8, -0.8), (0.0, 0.8))[vid]
    return VOut(_fp(x, y, f32(0.3 + f32(0.2 * float(vid))), 1.0))


@vertex('vs_zout', '9c99fa0db611')
def vs_zout(c, vid, iid, binst):
    p = ((-0.8, -0.8, -0.5), (0.8, -0.8, 1.5), (0.0, 0.8, 0.5))[vid]
    return VOut(_fp(p[0], p[1], p[2], 1.0), {'col': _fp(1.0, 0.5, 0.25, 1.0), 'uv': (0.0, 0.0)})


@vertex('vs_buf', 'fe8fe81378f8')
def vs_buf(c, vid, iid, binst):
    b, o = c.buf(0)
    return VOut(struct.unpack_from('<4f', b, o + vid * 16))


# ================================================================================================ vertex shaders: Vtx buffer
@vertex('vs_main', '460367ecff7f')
def vs_main(c, vid, iid, binst):
    f = _vtx(c, vid)
    return VOut(f[0:4], {'col': f[4:8], 'uv': f[8:10]})


@vertex('vs_point', 'a709de48dfd3')
def vs_point(c, vid, iid, binst):
    f = _vtx(c, vid)
    return VOut(f[0:4], {'col': f[4:8], 'uv': f[8:10]}, psize=6.0)


def _vs_i(h):
    def fn(c, vid, iid, binst):
        f = _vtx(c, vid)
        return VOut(f[0:4], {'col': f[4:8]})
    return fn


for _n, _h in (('vs_i_centroid', '32db26e527be'), ('vs_i_flat', '4f78f7886cdf'), ('vs_i_noperspective', '29164bb1af3a'), ('vs_i_sample', 'aaf142fedddf')):
    vertex(_n, _h)(_vs_i(_h))


@vertex('vs_inst', '0b65762a17da')
def vs_inst(c, vid, iid, binst):
    f = _vtx(c, vid)
    x, y = f32(f[0] * 0.4 + f32((float(iid) - 1.0) * 0.6)), f32(f[1] * 0.4)
    k = (f32(1.0 - 0.4 * float(iid)), f32(0.4 * float(iid)), 0.5, 1.0)
    return VOut((x, y, f[2], f[3]), {'col': tuple(f32(f[4 + i] * k[i]) for i in range(4)), 'uv': f[8:10]})


@vertex('vs_binst', '4b8d2fda19cf')
def vs_binst(c, vid, iid, binst):
    f = _vtx(c, vid)
    x = f32(f[0] * 0.4 + f32((float(iid - binst) - 0.5) * 0.8))
    y = f32(f[1] * 0.4)
    col = (f32(float(iid) * 0.25), f32(1.0 - float(iid) * 0.25), 0.5, 1.0)
    return VOut((x, y, f[2], f[3]), {'col': col, 'uv': f[8:10]})


# ================================================================================================ procedural geometry
def _hash_tri(vid):
    tri, corner = vid // 3, vid % 3
    h = _u32(tri * 2654435761)
    h ^= h >> 15
    h = _u32(h * 2246822519)
    h ^= h >> 13
    cx = f32(float(h & 0xffff) / 32768.0 - 1.0)
    cy = f32(float((h >> 16) & 0xffff) / 32768.0 - 1.0)
    return h, corner, cx, cy


@vertex('vs_geo', '1f3e04904353')
def vs_geo(c, vid, iid, binst):
    sz, = struct.unpack_from('<f', c.const(0))
    h, corner, cx, cy = _hash_tri(vid)
    if corner == 0:
        ox, oy = -sz, -sz
    elif corner == 1:
        ox, oy = sz, -sz
    else:
        ox, oy = 0.0, sz
    z = f32(f32(float((h >> 5) & 0xfff) / 4096.0) * 0.9 + 0.05)
    return VOut(_fp(cx + ox, cy + oy, z, 1.0))


@vertex('vs_proc', '49aef97b1793')
def vs_proc(c, vid, iid, binst):
    h, corner, cx, cy = _hash_tri(vid)
    ox, oy = ((-0.03, -0.03), (0.03, -0.03), (0.0, 0.03))[corner]
    pos = _fp(cx + f32(ox), cy + f32(oy), 0.5, 1.0)
    f = float(corner)
    v = {'a': (f, 0.0, 0.0, 1.0), 'b': (0.0, f, 0.0, 1.0), 'c': (0.0, 0.0, f, 1.0), 'd': (cx, cy, 0.0, 1.0), 'e': (cy, cx, 1.0, 1.0), 'f': (f, f, cx, 1.0),
         'g': (1.0, f, cy, 1.0), 'h': (f32(0.1 * f), f32(0.2), f32(0.3), 1.0)}
    return VOut(pos, v)


@vertex('vs_vparr', '5744b03209fe')
def vs_vparr(c, vid, iid, binst):
    x, y = ((-0.9, -0.9), (0.9, -0.9), (0.0, 0.9))[vid]
    col = _fp(1.0, 0.0, 0.0, 1.0) if iid == 0 else _fp(0.0, 1.0, 0.0, 1.0)
    return VOut(_fp(x, y, 0.5, 1.0), {'col': col, 'uv': (0.0, 0.0)}, vp=iid)


@vertex('vs_attr16', '502f81562748')
def vs_attr16(c, vid, iid, binst):
    a = [c.attr(i) for i in range(16)]
    x = lambda i: a[i][0] if isinstance(a[i], tuple) else a[i]
    y = lambda i: a[i][1]
    z = lambda i: a[i][2]
    w = lambda i: a[i][3]
    r = (x(0) + x(1) + x(2) + x(4) + x(5) + x(6) + x(7) + x(8) + float(x(9)) * 0.001 + float(a[10]) * 0.01 + float(a[11]) * 0.01 + x(12) + float(x(13)) * 0.01 + x(14) + x(15))
    g = (y(1) + y(2) + y(4) + y(5) + y(6) + y(7) + y(8) + float(y(9)) * 0.001 + y(12) + float(y(13)) * 0.01 + y(14) + y(15))
    b = (z(2) + z(5) + z(6) + z(7) + z(12) + float(z(13)) * 0.01 + z(14) + w(5) + w(6) + w(12) + float(w(13)) * 0.01 + w(14) + x(3))
    fr = lambda t: abs(t) - math.floor(abs(t))
    return VOut(tuple(a[3]), {'col': _fp(fr(r), fr(g), fr(b), 1.0), 'uv': (0.0, 0.0)})


# ================================================================================================ fragment shaders
@fragment('fs_min', '2847ebd790f9')
def fs_min(c, v):
    return FOut({0: _fp(1.0, 0.5, 0.25, 1.0)})


@fragment('fs_min2', '414c273cd7c6')
def fs_min2(c, v):
    return FOut({0: _fp(0.25, 0.5, 1.0, 1.0)})


@fragment('fs_const', '68547ebcae46')
def fs_const(c, v):
    return FOut({0: _fp(1.0, 0.5, 0.25, 1.0)})


@fragment('fs_vary', '5fe5b1199d78')
def fs_vary(c, v):
    return FOut({0: _fp(*v['col'])})


@fragment('fs_pos', '16c4a94f16ec')
def fs_pos(c, v):
    p = c.pos
    return FOut({0: _fp(p[0] / 64.0, p[1] / 64.0, 0.25, 1.0)})


@fragment('fs_a2c', '3685cd057d85')
def fs_a2c(c, v):
    return FOut({0: _fp(1.0, 0.5, 0.25, v['uv'][0])})


@fragment('fs_discard', '899806fd0bde')
def fs_discard(c, v):
    if ((int(c.pos[0]) ^ int(c.pos[1])) & 4) != 0:
        return FOut(discard=True)
    return FOut({0: _fp(*v['col'])})


@fragment('fs_depthout', '2fc63082e5ee')
def fs_depthout(c, v):
    return FOut({0: _fp(*v['col'])}, depth=f32(0.4))


@fragment('fs_front', 'fb95823351f1')
def fs_front(c, v):
    return FOut({0: _fp(0.0, 1.0, 0.0, 1.0) if c.front else _fp(1.0, 0.0, 0.0, 1.0)})


@fragment('fs_sample', '5a71557bcce6')
def fs_sample(c, v):
    s = float(c.sample_id)
    return FOut({0: _fp(s * 0.25, 1.0 - s * 0.25, 0.5, 1.0)})


@fragment('fs_smask', 'b2cd94352eaa')
def fs_smask(c, v):
    return FOut({0: _fp(*v['col'])}, sample_mask=0x5)


@fragment('fs_mrt', '5e6153bae595')
def fs_mrt(c, v):
    col = v['col']
    return FOut({0: _fp(*col), 1: _fp(col[1], col[2], col[0], col[3]), 2: _fp(v['uv'][0], v['uv'][1], 0.25, 1.0), 3: _fp(0.1, 0.2, 0.3, 0.4)})


@fragment('fs_dual', 'ee5d6e0f0905')
def fs_dual(c, v):
    return FOut({0: _fp(*v['col'])}, src1=_fp(0.25, 0.5, 0.75, 0.5))


@fragment('fs_big', 'd19572c99eec')
def fs_big(c, v):
    s = [0.0] * 4
    for k in 'abcdefgh':
        s = [f32(s[i] + v[k][i]) for i in range(4)]
    return FOut({0: _fp(*[x * 0.125 for x in s])})


@fragment('fs_bary', 'b9212c7ea1dc')
def fs_bary(c, v):
    b = c.bary
    return FOut({0: _fp(b[0], b[1], b[2], 1.0)})


@fragment('fs_pc', 'b27f5cc8243d')
def fs_pc(c, v):
    p = c.point_coord
    return FOut({0: _fp(p[0], p[1], 0.5, 1.0)})


def _to_int(x, lo=-2 ** 31, hi=2 ** 31 - 1):
    if x != x:
        return 0
    return int(min(max(math.trunc(x), lo), hi))


@fragment('fs_sint', '95d71cd2d537')
def fs_sint(c, v):
    return FOut({0: tuple(_to_int(f32(x * 100.0)) - 50 for x in v['col'])})


@fragment('fs_uint', '423dd4351574')
def fs_uint(c, v):
    return FOut({0: tuple(_to_int(f32(x * 200.0), 0, 2 ** 32 - 1) for x in v['col'])})


def _flat_fs(name, h, interp):
    fragment(name, h, interp={'col': interp})(lambda c, v: FOut({0: _fp(*v['col'])}))


_flat_fs('fs_i_centroid', 'cd8ee1583d9c', 'centroid')
_flat_fs('fs_i_flat', 'c01aaac66468', 'flat')
_flat_fs('fs_i_noperspective', 'c6d0c6329140', 'noperspective')
_flat_fs('fs_i_sample', '5c1944a9199d', 'sample')


@fragment('fs_dfdx', '9c0ca5b331ca')
def fs_dfdx(c, v):
    d = c.ddx('uv')
    return FOut({0: _fp(abs(d[0]) * 32.0, abs(d[1]) * 32.0, 0.5, 1.0)})


@fragment('fs_dfdy', '812d9e79e651')
def fs_dfdy(c, v):
    d = c.ddy('uv')
    return FOut({0: _fp(abs(d[0]) * 32.0, abs(d[1]) * 32.0, 0.5, 1.0)})


@fragment('fs_fwidth', '64e10fbdbcab')
def fs_fwidth(c, v):
    dx, dy = c.ddx('col'), c.ddy('col')
    return FOut({0: _fp(*[(abs(dx[i]) + abs(dy[i])) * 8.0 for i in range(3)], 1.0)})


@fragment('fs_half', 'e46d96f78864')
def fs_half(c, v):
    col, uv = v['col'], v['uv']
    h = lambda x: f16(x)
    # fast-math: the compiler fuses a * b + c into one fma (a single rounding to half); the corpus validates this (separate roundings differ by 1 on 53 pixels of r2_f_half)
    c4 = [h(h(col[i]) * 0.5 + h((uv[0], uv[1], uv[0], uv[1])[i])) for i in range(4)]
    c4 = [h(x * x + h(0.1)) for x in c4]
    return FOut({0: _fp(*[h(h(math.sqrt(x)) * 0.5) for x in c4])})


@fragment('fs_tex', 'd5cd47d487f6')
def fs_tex(c, v):
    return FOut({0: _fp(*c.sample(0, 0, v['uv']))})


@fragment('fs_tex_3d', 'c7049b758f85')
def fs_tex_3d(c, v):
    return FOut({0: _fp(*c.sample(0, 0, (v['uv'][0], v['uv'][1], 0.5)))})


@fragment('fs_tex_arr', 'd322fd13d9b3')
def fs_tex_arr(c, v):
    return FOut({0: _fp(*c.sample(0, 0, v['uv'], slice=2))})


@fragment('fs_tex_cube', '8975e2d81654')
def fs_tex_cube(c, v):
    uv = v['uv']
    return FOut({0: _fp(*c.sample(0, 0, (f32(uv[0] * 2.0 - 1.0), f32(uv[1] * 2.0 - 1.0), 1.0)))})


@fragment('fs_texlod', '3fae445f2765')
def fs_texlod(c, v):
    return FOut({0: _fp(*c.sample(0, 0, v['uv'], lod=2.0))})


@fragment('fs_fbf', 'ab69227cc71f')
def fs_fbf(c, v):
    col, prev = v['col'], c.prev
    return FOut({0: _fp(col[0] * 0.5 + prev[0] * 0.5, col[1] * 0.5 + prev[1] * 0.5, col[2] * 0.5 + prev[2] * 0.5, 1.0)})


@fragment('fs_quad', '94c2704201dc')
def fs_quad(c, v):
    q = c.quad('col')
    s = f32(sum(f32(l[0] + l[1]) for l in q))                 # quad_sum(in.col.x + in.col.y)
    m = max(l[2] for l in q)                                  # quad_max(in.col.z)
    return FOut({0: _fp(s * 0.25, m, q[1][0], 1.0)})          # quad_broadcast(in.col.x, 1u)


# names that exist in the descriptions and are deliberately not implemented (reason shown by the CLI)
for _n, _why in (('fs_layer', 'layered rendering (no capture exists)'), ('vs_layer', 'layered rendering'),
                 ('fs_mesh', 'mesh shading'), ('ms_tri', 'mesh shading'), ('ms_obj', 'mesh shading'), ('os_main', 'mesh shading'), ('tile_k', 'tile shading'),
                 ('vs_tess', 'tessellation'), ('vs_tessq', 'tessellation'), ('vs_rtf', 'ray tracing'), ('fs_rtf', 'ray tracing'), ('vs_multibuf', 'unknown vertex data in the description')):
    UNSUPPORTED_NAMES[_n] = _why


def coverage(descs):
    """-> (functions used, registered with matching hash, {name: reason or None}) over an iterable of SceneDescs"""
    used = {}
    for d in descs:
        for n, s in d.shaders.items():
            used.setdefault((n, src_hash(s.source)), []).append(d.name)
    ok = {k: v for k, v in used.items() if k[0] in REGISTRY and k[1] in REGISTRY[k[0]]}
    return used, ok
