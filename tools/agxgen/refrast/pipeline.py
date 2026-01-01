# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The reference render pass: scene description -> expected images with confidence classes.  See REFRAST.md for the rule table.

    render(desc) -> {'color0': Image, ..., 'depth': Image, 'stencil': Image}

Per-fragment order (Metal / D3D11): fragment shader -> alpha-to-coverage -> shader sample mask -> stencil test -> depth test -> stencil / depth update -> blend -> write mask.
Depth is interpolated per sample, colour is shaded once per pixel (per sample when the shader reads sample_id or the varying is `sample` qualified).
"""
import math
import struct

from .. import scenedesc
from . import fetch as vfetch
from . import pixfmt
from .image import Image, EXACT, EDGE, APPROX
from .pixfmt import f32
from .raster import SV, Tri, SAMPLE_POS, area2, clip_polygon, to_screen
from .shaders import FOut, VOut, lookup
from .texture import Sampler, Unsupported, generate

MAX_PIXELS = 8500000            # work caps (pure Python): refused above, with a stable feature key
MAX_VERTICES = 60000
MAX_FRAGMENTS = 600000


class VertexCtx:
    def __init__(self, bufs, consts, attrs=None):
        self._b, self._c, self._a = bufs, consts, attrs

    def buf(self, slot):
        r = self._b.get(slot)
        if r is None:
            raise Unsupported('buffer_unbound', 'vertex buffer slot %d' % slot)
        return r

    def const(self, slot):
        r = self._c.get(slot)
        if r is None:
            raise Unsupported('constant_unbound', 'bytes slot %d' % slot)
        return r

    def attr(self, i):
        return self._a[i]


class Tracked(dict):
    """varyings dict that records which names the shader read"""
    __slots__ = ('read',)

    def __getitem__(self, k):
        self.read.add(k)
        return dict.__getitem__(self, k)


class FragCtx:
    __slots__ = ('pos', 'front', 'sample_id', 'point_coord', 'bary', 'sample', 'ddx', 'ddy', 'approx', 'prev', 'quad', 'edge')


def _cmp(op, a, b):
    return {'never': False, 'less': a < b, 'equal': a == b, 'less_equal': a <= b, 'greater': a > b, 'not_equal': a != b, 'greater_equal': a >= b, 'always': True}[op]


def _stencil_op(op, old, ref, mask_bits=0xff):
    if op == 'keep':
        return old
    if op == 'zero':
        return 0
    if op == 'replace':
        return ref & 0xff
    if op == 'increment_clamp':
        return min(old + 1, 255)
    if op == 'decrement_clamp':
        return max(old - 1, 0)
    if op == 'invert':
        return (~old) & 0xff
    if op == 'increment_wrap':
        return (old + 1) & 0xff
    return (old - 1) & 0xff


class Surf:
    """one attachment: per-sample value lists + per-sample undefined flags"""

    def __init__(self, kind, fmt, w, h, ns, value, undef):
        self.kind, self.fmt, self.w, self.h, self.ns = kind, fmt, w, h, ns
        n = w * h
        self.sp = [[value] * n for _ in range(ns)]
        self.undef = [bytearray([1 if undef else 0]) * n for _ in range(ns)]


def _factor(name, src, dst, const, src1, a_sat, alpha_chan):
    """blend factor for the rgb (alpha_chan False -> 3 values) or alpha (alpha_chan True -> 1 value) part"""
    def pick(vec):
        return (vec[3],) if alpha_chan else vec[:3]
    one = (1.0,) if alpha_chan else (1.0, 1.0, 1.0)
    zero = (0.0,) if alpha_chan else (0.0, 0.0, 0.0)
    if name == 'zero':
        return zero
    if name == 'one':
        return one
    if name == 'src_color':
        return pick(src)
    if name == 'one_minus_src_color':
        return tuple(1 - x for x in pick(src))
    if name == 'src_alpha':
        return (src[3],) * len(one)
    if name == 'one_minus_src_alpha':
        return (1 - src[3],) * len(one)
    if name == 'dst_color':
        return pick(dst)
    if name == 'one_minus_dst_color':
        return tuple(1 - x for x in pick(dst))
    if name == 'dst_alpha':
        return (dst[3],) * len(one)
    if name == 'one_minus_dst_alpha':
        return (1 - dst[3],) * len(one)
    if name == 'src_alpha_saturated':
        return one if alpha_chan else (min(src[3], 1 - dst[3]),) * 3
    if name == 'blend_color':
        return pick(const)
    if name == 'one_minus_blend_color':
        return tuple(1 - x for x in pick(const))
    if name == 'blend_alpha':
        return (const[3],) * len(one)
    if name == 'one_minus_blend_alpha':
        return (1 - const[3],) * len(one)
    if src1 is None:
        raise Unsupported('blend_src1_without_dual_output')
    if name == 'src1_color':
        return pick(src1)
    if name == 'one_minus_src1_color':
        return tuple(1 - x for x in pick(src1))
    if name == 'src1_alpha':
        return (src1[3],) * len(one)
    if name == 'one_minus_src1_alpha':
        return (1 - src1[3],) * len(one)
    raise Unsupported('blend_factor', name)


def _op(op, s, d, sf, df):
    """blend equation in float32 arithmetic (every product and sum rounded to float32: r_bl_revsub needs it, 0.6f - 0.1f = 127.50000x, not 127.4999)"""
    if op == 'add':
        return [f32(f32(s[i] * sf[i]) + f32(d[i] * df[i])) for i in range(len(s))]
    if op == 'subtract':
        return [f32(f32(s[i] * sf[i]) - f32(d[i] * df[i])) for i in range(len(s))]
    if op == 'reverse_subtract':
        return [f32(f32(d[i] * df[i]) - f32(s[i] * sf[i])) for i in range(len(s))]
    if op == 'min':
        return [min(s[i], d[i]) for i in range(len(s))]
    return [max(s[i], d[i]) for i in range(len(s))]


def blend(bl, fm, src, dst, const, src1):
    """blend state bl (scenedesc.Blend), colour format fm, source (rgba), destination (rgba as stored), constant, dual-source colour -> rgba (not yet quantised)"""
    if fm.kind in ('unorm', 'snorm'):
        lo = 0.0 if fm.kind == 'unorm' else -1.0
        src = tuple(min(1.0, max(lo, x)) for x in src)
        if src1 is not None:
            src1 = tuple(min(1.0, max(lo, x)) for x in src1)
    const = tuple(min(1.0, max(0.0, f32(x))) for x in const)
    dst = tuple(f32(x) for x in dst)
    src = tuple(f32(x) for x in src)
    sa = src_alpha_sat = None
    rgb = _op(bl.rgb_op, src[:3], dst[:3], _factor(bl.src_rgb, src, dst, const, src1, True, False), _factor(bl.dst_rgb, src, dst, const, src1, True, False))
    al = _op(bl.alpha_op, (src[3],), (dst[3],), _factor(bl.src_alpha, src, dst, const, src1, True, True), _factor(bl.dst_alpha, src, dst, const, src1, True, True))
    return (rgb[0], rgb[1], rgb[2], al[0])


class Renderer:
    def __init__(self, desc, max_pixels=MAX_PIXELS):
        self.d = desc
        t = desc.targets
        self.W, self.H = t.width, t.height
        if self.W * self.H > max_pixels:
            raise Unsupported('size_cap', '%dx%d pixels exceed the work cap of %d' % (self.W, self.H, max_pixels))
        self.layers_ok(t)
        self.conf = bytearray(self.W * self.H)          # EDGE marks of the geometry
        self.approx = bytearray(self.W * self.H)        # APPROX marks of the shading
        self.zapprox = bytearray(self.W * self.H)       # APPROX marks of the depth plane arithmetic
        self.frags = 0
        self._res()
        self._targets()

    @staticmethod
    def layers_ok(t):
        if t.layers != 1 or t.render_target_array_length:
            raise Unsupported('layered_rendering')

    # ------------------------------------------------------------------ resources
    def _res(self):
        d = self.d
        self.bufs = {b.name: scenedesc.buffer_bytes(b) for b in d.resources.buffers}
        self._tex = {}
        self.samplers = {s.name: Sampler(s) for s in d.resources.samplers} if d.resources.samplers else {}

    def texture(self, name):
        if name not in self._tex:
            t = [x for x in self.d.resources.textures if x.name == name]
            if not t:
                raise Unsupported('texture_missing', name)
            self._tex[name] = generate(t[0])
        return self._tex[name]

    # ------------------------------------------------------------------ targets
    def _targets(self):
        t = self.d.targets
        W, H = self.W, self.H
        self.colors = []          # (index, Surf, attachment desc)
        for a in t.color:
            fm = pixfmt.get(a.format)
            ns = a.samples
            if ns not in SAMPLE_POS:
                raise Unsupported('sample_count', str(ns))
            if a.texture is not None and a.texture.compression == 'lossy':
                raise Unsupported('lossy_target', 'lossy framebuffer compression: the stored bytes are not the rendered pixels')
            self.colors.append((a.index, self._init_surf('color', a.format, ns, a.load, a.clear, a.initial, fm), a))
        self.depth = self.stencil = None
        if t.depth is not None:
            dfm = 'depth16_unorm' if t.depth.format == 'depth16_unorm' else 'depth32_float'
            if t.depth.format not in ('depth32_float', 'depth16_unorm', 'depth32_float_stencil8'):
                raise Unsupported('depth_format', t.depth.format)
            self.depth = self._init_surf('depth', dfm, t.depth.samples, t.depth.load, t.depth.clear, t.depth.initial, None)
        if t.stencil is not None:
            if t.stencil.format not in ('stencil8', 'depth32_float_stencil8'):
                raise Unsupported('stencil_format', t.stencil.format)
            self.stencil = self._init_surf('stencil', 'stencil8', t.stencil.samples, t.stencil.load, t.stencil.clear, t.stencil.initial, None)

    def _init_surf(self, kind, fmt, ns, load, clear, initial, fm):
        W, H = self.W, self.H
        def val(v):
            if kind == 'color':
                v = tuple(v) + (0.0,) * (4 - len(v)) if len(v) < 4 else tuple(v)
                if fm.is_int:
                    v = tuple(int(x) for x in v)
                else:
                    v = tuple(f32(x) for x in v)           # the GPU converts a clear colour from float32 (0.9 -> 229.49999 -> 0xe5)
                return fm.quantize(v, clear=True)
            if kind == 'depth':
                return pixfmt.depth_quantize(fmt, v[0] if isinstance(v, (list, tuple)) else v)
            return int(v[0] if isinstance(v, (list, tuple)) else v) & 0xff
        if load == 'clear':
            return Surf(kind, fmt, W, H, ns, val(clear if isinstance(clear, (list, tuple)) else clear), False)
        if load == 'load' and initial is not None and initial.kind == 'prefill_pass' and initial.value is not None:
            return Surf(kind, fmt, W, H, ns, val(initial.value), False)
        return Surf(kind, fmt, W, H, ns, val([0.0, 0.0, 0.0, 0.0]) if kind == 'color' else val(0), True)

    # ------------------------------------------------------------------ binding resolution
    def _bindings(self, draw, stage):
        bufs, consts, texs, smps = {}, {}, {}, {}
        for b in draw.bindings:
            if b.stage != stage:
                continue
            if b.unknown:
                raise Unsupported('binding_unknown', '%s slot %d: %s' % (b.kind, b.slot, b.note or ''))
            if b.kind == 'buffer':
                if b.resource is None:
                    bufs[b.slot] = None
                else:
                    if b.resource not in self.bufs:
                        raise Unsupported('buffer_missing', b.resource)
                    bufs[b.slot] = (self.bufs[b.resource], b.offset or 0)
            elif b.kind == 'bytes':
                consts[b.slot] = scenedesc.segment_bytes(b.data)
            elif b.kind == 'texture':
                texs[b.slot] = self.texture(b.resource)
            elif b.kind == 'sampler':
                smps[b.slot] = self.samplers[b.resource]
            else:
                raise Unsupported('binding_kind', b.kind)
        return bufs, consts, texs, smps

    # ------------------------------------------------------------------ the pass
    def run(self):
        d = self.d
        pipes = {p.name: p for p in d.pipelines}
        for dr in d.draws:
            if dr.kind not in ('draw', 'draw_indexed'):
                raise Unsupported('draw_kind', dr.kind)
            self.draw(dr, pipes[dr.pipeline])
        return self.images()

    def draw(self, dr, pipe):
        d = self.d
        if pipe.kind != 'render' or pipe.tessellation or pipe.mesh:
            raise Unsupported('pipeline_kind', pipe.kind)
        rs = d.raster_states[dr.raster]
        if not rs.rasterization_enabled:
            return
        self.rs, self.pipe, self.dr = rs, pipe, dr
        self.dss = d.depth_stencil_states[dr.depth_stencil]
        vs = lookup(pipe.vs, d.shaders[pipe.vs].source)
        fs = lookup(pipe.fs, d.shaders[pipe.fs].source) if pipe.fs else None
        self.vs, self.fs = vs, fs
        vb, vc, _, _ = self._bindings(dr, 'vertex')
        self.vctx = (vb, vc)
        _, _, self.ftex, self.fsmp = self._bindings(dr, 'fragment')
        self.fbufs = self._bindings(dr, 'fragment')[0]
        if pipe.sample_count != (self.colors[0][2].samples if self.colors else (self.depth.ns if self.depth else (self.stencil.ns if self.stencil else 1))):
            raise Unsupported('sample_count_mismatch')
        self.ns = pipe.sample_count
        # colour attachments of the pipeline
        self.pcol = {c.index: c for c in pipe.color_attachments}
        self.interp = fs.interp if fs else {}
        self.sample_rate = any(m == 'sample' for m in self.interp.values()) or (fs is not None and fs.name in ('fs_sample',))
        # draw parameters
        kind = dr.kind
        inst_n, first_inst, first_v, count, base_v = dr.instance_count, dr.base_instance, dr.first_vertex, dr.vertex_count, dr.base_vertex
        if dr.indirect is not None:
            a = dr.indirect.arguments
            inst_n = a.get('instance_count', inst_n)
            first_inst = a.get('base_instance', first_inst)
            base_v = a.get('base_vertex', base_v)
            count = a.get('vertex_count', a.get('index_count', count))
            first_v = a.get('vertex_start', a.get('first_vertex', first_v))
        if kind == 'draw_indexed':
            ix = dr.index
            buf = self.bufs[ix.buffer]
            n = ix.count if ix.count is not None else count
            first_idx = (dr.indirect.arguments.get('first_index', 0) if dr.indirect else 0)
            if ix.type == 'u16':
                idx = struct.unpack_from('<%dH' % n, buf, ix.offset + first_idx * 2)
                rst = 0xffff
            else:
                idx = struct.unpack_from('<%dI' % n, buf, ix.offset + first_idx * 4)
                rst = 0xffffffff
            strip = dr.primitive in ('triangle_strip', 'line_strip')
            seq = [None if (strip and i == rst) else i + base_v for i in idx]
        else:
            seq = list(range(first_v, first_v + count))
        if len(seq) * inst_n > MAX_VERTICES:
            raise Unsupported('size_cap', '%d vertices exceed the work cap' % (len(seq) * inst_n))
        for inst in range(inst_n):
            iid = first_inst + inst
            self._draw_instance(seq, iid, first_inst, dr.primitive)

    # ------------------------------------------------------------------ vertex stage / assembly
    def _vertex(self, vid, iid, binst, cache):
        k = (vid, iid)
        r = cache.get(k)
        if r is None:
            vb, vc = self.vctx
            attrs = None
            if self.pipe.vertex_layout is not None:
                attrs = vfetch.fetch(self.pipe.vertex_layout, vb, vid, iid, binst)
            ctx = VertexCtx(vb, vc, attrs)
            r = self.vs.fn(ctx, vid, iid, binst)
            pos = tuple(f32(x) for x in r.pos)
            r = VOut(pos, r.v, r.psize, r.layer, r.vp)
            if r.layer:
                raise Unsupported('layered_rendering')
            cache[k] = r
        return r

    def _draw_instance(self, seq, iid, binst, prim):
        cache = {}
        V = lambda i: self._vertex(i, iid, binst, cache)
        tris, lines, points = [], [], []
        if prim == 'triangles':
            for i in range(0, len(seq) - 2, 3):
                if None not in seq[i:i + 3]:
                    tris.append((V(seq[i]), V(seq[i + 1]), V(seq[i + 2])))
        elif prim == 'triangle_strip':
            run = []
            for e in seq + [None]:
                if e is None:
                    for i in range(len(run) - 2):
                        a, b, c = run[i], run[i + 1], run[i + 2]
                        tris.append((V(a), V(b), V(c)) if i % 2 == 0 else (V(b), V(a), V(c)))
                    run = []
                else:
                    run.append(e)
        elif prim == 'lines':
            for i in range(0, len(seq) - 1, 2):
                if None not in seq[i:i + 2]:
                    lines.append((V(seq[i]), V(seq[i + 1])))
        elif prim == 'line_strip':
            run = []
            for e in seq + [None]:
                if e is None:
                    for i in range(len(run) - 1):
                        lines.append((V(run[i]), V(run[i + 1])))
                    run = []
                else:
                    run.append(e)
        elif prim == 'points':
            for e in seq:
                if e is not None:
                    points.append(V(e))
        else:
            raise Unsupported('primitive', str(prim))
        for t in tris:
            self.triangle(*t)
        for l in lines:
            self.line(*l)
        for p in points:
            self.point(p)

    # ------------------------------------------------------------------ state
    def _rect(self, vp_index):
        rs = self.rs
        vps = rs.viewports
        vp = vps[min(vp_index, len(vps) - 1)]
        x0 = max(0, math.ceil(vp.x - 0.5))
        y0 = max(0, math.ceil(vp.y - 0.5))
        x1 = min(self.W, math.ceil(vp.x + vp.w - 0.5))
        y1 = min(self.H, math.ceil(vp.y + vp.h - 0.5))
        if rs.scissors:
            sc = rs.scissors[min(vp_index, len(rs.scissors) - 1)]
            x0, y0 = max(x0, sc.x), max(y0, sc.y)
            x1, y1 = min(x1, sc.x + sc.w), min(y1, sc.y + sc.h)
        return vp, (x0, y0, x1, y1)

    def _screen_poly(self, verts, vp):
        poly = clip_polygon([(v.pos, v.v) for v in verts], self.rs.depth_clip == 'clip')
        if len(poly) < 3:
            return None
        sv = [to_screen(p, vv, vp) for p, vv in poly]
        return sv           # depth clamp (depth_clip == 'clamp') is applied per fragment AFTER interpolation (r3_depthclamp: clamping the vertices first is wrong)

    def triangle(self, a, b, c):
        vp_i = a.vp or 0
        vp, rect = self._rect(vp_i)
        sv = self._screen_poly((a, b, c), vp)
        if sv is None:
            return
        ar = sum(area2(sv[0], sv[i], sv[i + 1]) for i in range(1, len(sv) - 1))
        if ar == 0:
            return
        cw_visual = ar > 0
        front = cw_visual == (self.rs.front_face == 'cw')
        if (self.rs.cull == 'back' and not front) or (self.rs.cull == 'front' and front):
            return
        flat = a.v
        n = len(sv)
        if self.rs.fill == 'lines':
            for i in range(n):
                self._line_sv(sv[i], sv[(i + 1) % n], flat, rect, vp, front)
            return
        for i in range(1, n - 1):
            bnd = (i == 1 or False, True, i == n - 2)   # edge opposite v0 is (v1,v2): boundary; (v2,v0): boundary only for the last fan triangle; (v0,v1): only for the first
            # edge k opposite vertex k: e0 = v1->v2 (boundary), e1 = v2->v0 (fan diagonal unless last), e2 = v0->v1 (fan diagonal unless first)
            bnd = (True, i == n - 2, i == 1)
            tri = Tri(sv[0], sv[i], sv[i + 1], bnd)
            self.fragments(tri, rect, flat, front, False, None)

    def _line_sv(self, p, q, flat, rect, vp, front):
        dx, dy = q.x - p.x, q.y - p.y
        ln = math.hypot(dx, dy)
        if ln == 0:
            return
        # OBSERVED (r_lstrip, r_lines, r_wire): the line is a parallelogram extruded by half a pixel along the MINOR axis (an x-major line is 1 pixel tall, a y-major line 1 pixel wide),
        # not a rectangle perpendicular to the segment (which gives two pixels in every other row of a 2:1 steep line)
        nx, ny = (0.0, 0.5) if abs(dx) >= abs(dy) else (0.5, 0.0)
        corners = []
        for s, (ox, oy) in ((p, (nx, ny)), (p, (-nx, -ny)), (q, (nx, ny)), (q, (-nx, -ny))):
            corners.append(SV(s.x + ox, s.y + oy, s.z, s.iw, s.v))
        for tri in (Tri(corners[0], corners[1], corners[2]), Tri(corners[1], corners[3], corners[2])):
            # OBSERVED (r_lines, r_lstrip): the pixel whose diamond |dx| + |dy| < 0.5 around its centre contains the END point is not drawn (the start pixel is):
            # the end cap follows the diamond-exit rule, the sides the minor-axis parallelogram below
            self.fragments(tri, rect, flat, front, True, None, drop_diamond=(q.x, q.y))

    def line(self, a, b):
        vp, rect = self._rect(a.vp or 0)
        sv = self._screen_poly((a, b), vp) if False else None
        poly = clip_polygon([(a.pos, a.v), (b.pos, b.v)], self.rs.depth_clip == 'clip')
        if len(poly) < 2:
            return
        s0, s1 = to_screen(poly[0][0], poly[0][1], vp), to_screen(poly[1][0], poly[1][1], vp)
        if self.rs.depth_clip == 'clamp':
            lo, hi = min(vp.znear, vp.zfar), max(vp.znear, vp.zfar)
            s0.z, s1.z = min(max(s0.z, lo), hi), min(max(s1.z, lo), hi)
        self._line_sv(s0, s1, a.v, rect, vp, True)

    def point(self, a):
        vp, rect = self._rect(a.vp or 0)
        x, y, z, w = a.pos
        if w <= 0 or (self.rs.depth_clip == 'clip' and not (0 <= z <= w)):
            return
        s = to_screen(a.pos, a.v, vp)
        if self.rs.depth_clip == 'clamp':
            s.z = min(max(s.z, min(vp.znear, vp.zfar)), max(vp.znear, vp.zfar))
        size = a.psize if a.psize is not None else 1.0
        h = size * 0.5
        pcs = ((0.0, 0.0), (1.0, 0.0), (0.0, 1.0), (1.0, 1.0))
        cs = []
        for (ox, oy), pc in zip(((-h, -h), (h, -h), (-h, h), (h, h)), pcs):
            v = dict(s.v)
            v['__pc'] = pc
            cs.append(SV(s.x + ox, s.y + oy, s.z, s.iw, v))
        for tri in (Tri(cs[0], cs[1], cs[2]), Tri(cs[1], cs[3], cs[2])):
            self.fragments(tri, rect, a.v, True, True, True)

    # ------------------------------------------------------------------ fragments
    def _interp(self, tri, flat, fx, fy, mode_of):
        """varyings at the fixed-point position; mode_of(name) -> qualifier"""
        v0, v1, v2 = tri.v
        b = tri.bary(fx, fy)
        lam = (b[0] * v0.iw, b[1] * v1.iw, b[2] * v2.iw)
        ls = lam[0] + lam[1] + lam[2]
        out = {}
        for k in v0.v:
            if k == '__pc':
                continue
            m = mode_of(k)
            if m == 'flat':
                out[k] = flat[k]
                continue
            w = b if m == 'noperspective' else ((lam[0] / ls, lam[1] / ls, lam[2] / ls) if ls != 0 else b)
            a0, a1, a2 = v0.v[k], v1.v[k], v2.v[k]
            out[k] = tuple(w[0] * a0[i] + w[1] * a1[i] + w[2] * a2[i] for i in range(len(a0)))
        return out, b

    def fragments(self, tri, rect, flat, front, force_edge, is_point, drop_diamond=None):
        ns = self.ns
        px_list = tri.pixels(rect, ns, force_edge)
        if drop_diamond is not None:
            ex, ey = drop_diamond
            px_list = [f for f in px_list if abs(f[0] + 0.5 - ex) + abs(f[1] + 0.5 - ey) >= 0.5]
        self.frags += len(px_list)
        self._tri = tri
        if self.frags > MAX_FRAGMENTS:
            raise Unsupported('size_cap', 'too many fragments')
        W = self.W
        fs = self.fs
        mode_of = lambda k: self.interp.get(k, 'perspective')
        v0, v1, v2 = tri.v
        sample_rate = self.sample_rate
        depth_bias = self._bias(tri)
        spos = [(sx * 16, sy * 16) for sx, sy in SAMPLE_POS[ns]]
        for px, py, cov, band in px_list:
            idx = py * W + px
            if band:
                self.conf[idx] = EDGE
            if not cov:
                continue
            cxp, cyp = px * 256 + 128, py * 256 + 128
            # per-sample depth
            zs = []
            for s in range(ns):
                if ns == 1:
                    X, Y = cxp, cyp
                else:
                    X, Y = px * 256 + spos[s][0], py * 256 + spos[s][1]
                b = tri.bary(X, Y)
                zs.append(b[0] * v0.z + b[1] * v1.z + b[2] * v2.z)
            if fs is None:
                outs = [FOut()] * ns if sample_rate else FOut()
                shaded = [FOut()] * ns
            else:
                shaded = self._shade(tri, flat, front, is_point, px, py, cov, cxp, cyp, spos, mode_of, sample_rate, idx)
            self._fragment_ops(idx, px, py, cov, zs, shaded, front, depth_bias, tri)

    def _bias(self, tri):
        db = self.rs.depth_bias
        if db is None or (db.constant == 0 and db.slope == 0):
            return None
        dzx, dzy = tri.slopes()
        m = max(abs(dzx), abs(dzy))
        if self.depth is None:
            return None
        if self.depth.fmt == 'depth16_unorm':
            r = 2.0 ** -16
        else:
            zmax = max(v.z for v in tri.v)
            e = math.frexp(zmax)[1] - 1 if zmax > 0 else -126
            r = 2.0 ** (max(e, -126) - 23)
        bias = db.constant * r + db.slope * m
        if db.clamp > 0:
            bias = min(db.clamp, bias)
        elif db.clamp < 0:
            bias = max(db.clamp, bias)
        return bias

    def _shade(self, tri, flat, front, is_point, px, py, cov, cxp, cyp, spos, mode_of, sample_rate, idx):
        ns = self.ns
        v0, v1, v2 = tri.v
        results = []
        samples = [s for s in range(ns) if cov >> s & 1] if sample_rate else [None]
        ctx = FragCtx()
        ctx.front = front
        ctx.approx = False
        ctx.edge = False                # a shader sets it when the pixel is not required of the hardware (s2: a float compare inside the decision margin)
        ctx.prev = None
        cache = {}
        for s in samples:
            if s is None:
                fx, fy = cxp, cyp
                ctx.sample_id = 0
            else:
                fx, fy = px * 256 + spos[s][0], py * 256 + spos[s][1]
                ctx.sample_id = s
            varyings, b = self._interp_cached(tri, flat, fx, fy, mode_of, cov, px, py, spos, ns)
            if self.colors:
                ctx.prev = self.colors[0][1].sp[s if s is not None else 0][idx]          # framebuffer fetch: [[color(0)]] input = the stored value
            ctx.bary = (b[0], b[2], b[1]) if tri.swapped else b        # barycentric_coord in the vertex order of the primitive
            z = b[0] * v0.z + b[1] * v1.z + b[2] * v2.z
            ctx.pos = (px + 0.5, py + 0.5, z, 1.0 / (b[0] * v0.iw + b[1] * v1.iw + b[2] * v2.iw) if (b[0] * v0.iw + b[1] * v1.iw + b[2] * v2.iw) else 0.0)
            ctx.point_coord = (0.0, 0.0)
            if is_point:
                lam = (b[0] * v0.iw, b[1] * v1.iw, b[2] * v2.iw)
                ls = sum(lam)
                pcs = [t.v['__pc'] for t in tri.v]
                ctx.point_coord = tuple(sum(lam[k] / ls * pcs[k][i] for k in range(3)) for i in range(2))
            ctx.quad = lambda name, _t=tri, _f=flat, _px=px, _py=py, _m=mode_of, _c=ctx: self._quad(_c, _t, _f, _px, _py, _m, name)
            ctx.ddx = lambda name, _t=tri, _f=flat, _x=fx, _y=fy, _m=mode_of: self._deriv(_t, _f, _x, _y, _m, name, 256, 0)
            ctx.ddy = lambda name, _t=tri, _f=flat, _x=fx, _y=fy, _m=mode_of: self._deriv(_t, _f, _x, _y, _m, name, 0, 256)
            ctx.sample = lambda ts, ss, coord, lod=None, slice=0, _c=ctx, _t=tri, _f=flat, _x=fx, _y=fy, _m=mode_of: self._sample(_c, _t, _f, _x, _y, _m, ts, ss, coord, lod, slice)
            tv = Tracked(varyings)
            tv.read = set()
            out = self.fs.fn(ctx, tv)
            out.nonconst = any(mode_of(k) != 'flat' and len({v.v[k] for v in tri.v}) > 1 for k in tv.read if k in v0.v)
            out.pert = []
            if out.nonconst and not is_point:
                for sgn in (-1.0, 1.0):
                    pv = {k: (x if mode_of(k) == 'flat' else tuple(c * (1.0 + sgn * 4e-7) for c in x)) for k, x in varyings.items()}
                    out.pert.append(self.fs.fn(ctx, pv))
            if ctx.approx:
                self.approx[idx] = 1
            if ctx.edge:
                self.conf[idx] = EDGE
            results.append(out)
        if sample_rate:
            full = [FOut()] * ns
            for s, o in zip(samples, results):
                full[s] = o
            return full
        return [results[0]] * ns

    def _interp_cached(self, tri, flat, fx, fy, mode_of, cov, px, py, spos, ns):
        # centroid qualified varyings of a partially covered pixel: OBSERVED (r2_f_interp_centroid, 4x: 96 mismatching edge pixels with the mean of the covered sample positions,
        # 0 with this rule) they are evaluated at the position of the lowest-numbered covered sample
        base, b = self._interp(tri, flat, fx, fy, mode_of)
        cen = [k for k in base if mode_of(k) == 'centroid']
        if cen and ns > 1 and cov != (1 << ns) - 1:
            s0 = next(s for s in range(ns) if cov >> s & 1)
            c, _ = self._interp(tri, flat, px * 256 + spos[s0][0], py * 256 + spos[s0][1], mode_of)
            for k in cen:
                base[k] = c[k]
        return base, b

    def _quad(self, ctx, tri, flat, px, py, mode_of, name):
        """the varying `name` in the four lanes of the 2x2 quad of the pixel (lane 0 top left, 1 top right, 2 bottom left, 3 bottom right); lanes outside the primitive extrapolate (helper
        invocations take part in quad operations; H)"""
        qx, qy = px & ~1, py & ~1
        ctx.approx = True
        return [self._interp(tri, flat, (qx + (l & 1)) * 256 + 128, (qy + (l >> 1)) * 256 + 128, mode_of)[0][name] for l in range(4)]

    def _deriv(self, tri, flat, fx, fy, mode_of, name, dx, dy):
        a, _ = self._interp(tri, flat, fx, fy, mode_of)
        b, _ = self._interp(tri, flat, fx + dx, fy + dy, mode_of)
        self._approx_mark = True
        return tuple(b[name][i] - a[name][i] for i in range(len(a[name])))

    def _sample(self, ctx, tri, flat, fx, fy, mode_of, ts, ss, coord, lod, slice):
        tex, smp = self.ftex[ts], self.fsmp[ss]
        grads = None
        if lod is None and 'uv' in tri.v[0].v:
            gx = self._deriv(tri, flat, fx, fy, mode_of, 'uv', 256, 0)
            gy = self._deriv(tri, flat, fx, fy, mode_of, 'uv', 0, 256)
            grads = (gx, gy)
        r = smp.sample(tex, coord, lod, grads, slice)
        if smp.approx:
            ctx.approx = True
        return r

    # ------------------------------------------------------------------ per-fragment operations
    def _fragment_ops(self, idx, px, py, cov, zs, shaded, front, bias, tri):
        ns = self.ns
        o0 = shaded[0]
        # discard: with per-pixel shading every sample goes; with per-sample shading each sample decides
        fs = self.fs
        pipe = self.pipe
        # alpha to coverage.  OBSERVED (r3_a2c, 4x, 3599 interior pixels): the number of covered samples is k = floor(alpha * ns + 1 - t(x, y)) with the 2x2 ordered-dither
        # thresholds t = 1/8 at (even x, even y), 3/8 at (odd, odd), 5/8 at (odd x, even y), 7/8 at (even x, odd y); which k of the covered samples stay is H (lowest indices)
        if pipe.alpha_to_coverage:
            o = shaded[0].colors.get(0)
            if o is not None:
                a = min(1.0, max(0.0, o[3]))
                t = {(0, 0): 0.125, (1, 1): 0.375, (1, 0): 0.625, (0, 1): 0.875}[(px & 1, py & 1)]
                k = min(ns, max(0, math.floor(a * ns + 1.0 - t))) if ns > 1 else (1 if a >= 0.5 else 0)       # OBSERVED (r3_a2c_1x): one sample, no dither: covered iff alpha >= 0.5 (0.491 .. 0.509 unseen)
                keep = 0
                n = 0
                for s in range(ns):
                    if cov >> s & 1 and n < k:
                        keep |= 1 << s
                        n += 1
                if 0.0 < a < 1.0:
                    self.approx[idx] = 1
                cov &= keep
        for s in range(ns):
            if not (cov >> s & 1):
                continue
            o = shaded[s]
            if o.discard:
                continue
            if o.sample_mask is not None and not (o.sample_mask >> s & 1):
                continue
            z = zs[s]
            if o.depth is not None:
                z = o.depth
                zb = z
            else:
                zb = z + bias if bias is not None else z
            if self.rs.depth_clip == 'clamp':
                vp = self.rs.viewports[0]
                zb = min(max(zb, min(vp.znear, vp.zfar)), max(vp.znear, vp.zfar))
            self._sample_ops(idx, s, zb, o, front)

    def _sample_ops(self, idx, s, z, o, front):
        dss = self.dss
        st = self.stencil
        dp = self.depth
        face = dss.front_stencil if front else dss.back_stencil
        ref = self.dr.stencil_ref
        sv = None
        if st is not None and face is not None:
            sv = st.sp[s][idx]
            rm = face.read_mask & 0xff
            if not _cmp(face.compare, ref & rm, sv & rm):
                self._stencil_write(st, s, idx, face, face.fail_op, sv, ref)
                return
        zq = pixfmt.depth_quantize(dp.fmt, z) if dp is not None else None
        if dp is not None:
            cur = dp.sp[s][idx]
            ok = _cmp(dss.depth_compare, zq, cur)
            if not ok and dss.depth_compare in ('less', 'less_equal', 'greater', 'greater_equal', 'equal', 'not_equal') and abs(zq - cur) < 1e-5 * max(1.0, abs(cur)):
                self.conf[idx] = EDGE if zq != cur else self.conf[idx]
            elif ok and zq != cur and abs(zq - cur) < 1e-5 * max(1.0, abs(cur)) and dss.depth_compare not in ('always', 'never'):
                self.conf[idx] = EDGE
            if not ok:
                if sv is not None:
                    self._stencil_write(st, s, idx, face, face.depth_fail_op, sv, ref)
                return
        if sv is not None:
            self._stencil_write(st, s, idx, face, face.pass_op, sv, ref)
        if dp is not None and dss.depth_write:
            dp.sp[s][idx] = zq
            dp.undef[s][idx] = 0
            if o.depth is None and len({v.z for v in self._tri.v}) > 1:
                self.zapprox[idx] = 1       # depth of a sloped plane: the hardware's plane-equation arithmetic is not ours bit for bit
        self._color_write(idx, s, o)

    def _stencil_write(self, st, s, idx, face, op, old, ref):
        new = _stencil_op(op, old, ref)
        wm = face.write_mask & 0xff
        st.sp[s][idx] = (old & ~wm & 0xff) | (new & wm)
        if wm:
            st.undef[s][idx] = 0 if (wm == 0xff or not st.undef[s][idx]) else st.undef[s][idx]

    def _color_value(self, fm, pc, val, dst, src1):
        """the value stored for the shader output val over the stored destination dst: blend, write mask, conversion -> (value, rgb float result before conversion)"""
        bl = pc.blend
        if bl is not None and bl.enabled and not fm.is_int:
            res = blend(bl, fm, val, dst, self.dr.blend_constant, src1)
        else:
            res = val
        wm = [c in pc.write_mask for c in 'rgba']
        if not all(wm):
            res = tuple(res[i] if wm[i] else dst[i] for i in range(4))
        return (fm.quantize(res) if not fm.is_int else fm.quantize(tuple(int(x) for x in res))), res

    def _color_write(self, idx, s, o):
        if self.fs is None:
            return
        for ci, surf, att in self.colors:
            val = o.colors.get(ci)
            pc = self.pcol.get(ci)
            if val is None or pc is None:
                continue
            fm = pixfmt.FORMATS[surf.fmt]
            dst = surf.sp[s][idx]
            und = surf.undef[s][idx]
            new, res = self._color_value(fm, pc, val, dst, o.src1)
            wm = [c in pc.write_mask for c in 'rgba']
            if o.pert and not fm.is_int:
                # interpolated values carry the hardware's float32 interpolation arithmetic: a pixel whose stored value changes when the shader runs on varyings perturbed by a
                # relative 4e-7 (a few float32 ulps; observed: r_fmt_rgba32f differs by 1 ulp on 48 pixels) is APPROX
                for p in o.pert:
                    pv = p.colors.get(ci)
                    if pv is not None and self._color_value(fm, pc, pv, dst, p.src1)[0] != new:
                        self.approx[idx] = 1
                        break
            if fm.srgb:
                # OBSERVED (r_fmt_srgb8): the hardware's linear -> sRGB encoder differs from the exact curve by up to ~0.014 of a code (3 of 117 codes have a threshold
                # 5e-5 off); a pixel whose exact encoded value lies within 0.03 of a rounding boundary is APPROX
                for c in range(3):
                    t = pixfmt.srgb_encode(min(1.0, max(0.0, res[c]))) * 255.0
                    if abs(t - math.floor(t) - 0.5) < 0.03:
                        self.approx[idx] = 1
            surf.sp[s][idx] = new
            if any(wm):
                bl = pc.blend
                reads_dst = (bl is not None and bl.enabled and not fm.is_int) or not all(wm)
                surf.undef[s][idx] = und if reads_dst else 0

    # ------------------------------------------------------------------ results
    def images(self):
        W, H = self.W, self.H
        n = W * H
        out = {}
        if any(self.conf) or any(self.approx):
            conf = bytearray(EDGE if self.conf[i] else (APPROX if self.approx[i] else EXACT) for i in range(n))
        else:
            conf = bytearray(n)
        dconf = (bytearray(EDGE if self.conf[i] else (APPROX if self.zapprox[i] else EXACT) for i in range(n)) if (any(self.conf) or any(self.zapprox)) else bytearray(n))
        sconf = bytearray(EDGE if c else EXACT for c in self.conf) if any(self.conf) else bytearray(n)

        def undefined(surf, store):
            if store == 'dontcare':
                return bytearray([1]) * n
            und = bytearray(n)
            for u in surf.undef:
                if any(u):
                    for i in range(n):
                        if u[i]:
                            und[i] = 1
            return und
        for ci, surf, att in self.colors:
            fm = pixfmt.FORMATS[surf.fmt]
            ns = surf.ns
            resolve = att.store in ('resolve', 'store_and_resolve')
            px = surf.sp[0] if ns == 1 else self._resolve(surf, fm)
            im = Image('color%d' % ci, 'color', surf.fmt, W, H, list(px), bytearray(conf), undefined(surf, att.store), resolved=(ns == 1 or resolve), samples=ns)
            im.sample_px = surf.sp if ns > 1 else None          # per-sample values (multisample targets)
            out['color%d' % ci] = im
        if self.depth is not None:
            sp = self.depth.sp
            px = sp[0] if self.depth.ns == 1 else [sum(s[i] for s in sp) / len(sp) for i in range(n)]
            out['depth'] = Image('depth', 'depth', self.depth.fmt, W, H, list(px), dconf, undefined(self.depth, self.d.targets.depth.store), resolved=self.depth.ns == 1, samples=self.depth.ns)
        if self.stencil is not None:
            out['stencil'] = Image('stencil', 'stencil', 'stencil8', W, H, list(self.stencil.sp[0]), sconf, undefined(self.stencil, self.d.targets.stencil.store), resolved=self.stencil.ns == 1, samples=self.stencil.ns)
        return out

    def _resolve(self, surf, fm):
        ns = surf.ns
        n = self.W * self.H
        out = []
        cache = {}
        for i in range(n):
            vals = tuple(surf.sp[s][i] for s in range(ns))
            r = cache.get(vals)
            if r is None:
                if fm.is_int:
                    r = vals[0]
                elif fm.kind == 'unorm' and not fm.srgb:
                    # OBSERVED on the GPU (r2_f_interp_sample: sums 250, 210, 170 of four 8-bit samples resolve to 63, 53, 43): the resolve averages the integer codes and
                    # rounds ties UP, not to even
                    ms = [1023, 1023, 1023, 3] if fm.packed == 'rgb10a2' else [(1 << fm.bits) - 1] * 4
                    r = tuple(((2 * sum(round(v[c] * ms[c]) for v in vals) + ns) // (2 * ns)) / ms[c] for c in range(4))
                else:
                    r = fm.quantize(tuple(sum(v[c] for v in vals) / ns for c in range(4)))
                cache[vals] = r
            out.append(r)
        return out


def render(desc, max_pixels=MAX_PIXELS):
    """expected images of the pass described by desc (a scenedesc.SceneDesc): {'color0': Image, ..., 'depth': Image, 'stencil': Image}.  Raises Unsupported(feature) for
    what is not implemented (stable `.feature` key)"""
    return Renderer(desc, max_pixels).run()
