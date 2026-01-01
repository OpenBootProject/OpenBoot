#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen builder (M2): the user-mode side of a render pass from a scene description, blob store and documented rules.

    build(desc, store, layout=None, props=None, overrides=None, ctx=None, exclude=()) -> Built
    build_pass(desc, store, layout=None, ...) -> decode.Pass          the same typed Pass decode.decode_pass yields (canonical roles, layout.py)

Inputs, and nothing else:  (1) the scene description (scenedesc.SceneDesc), (2) the blob store (blobstore.Store: opaque programs and device constants, selected BY KEY,
never by scene name; the donor of a key is only the scene the store took the items from), (3) the program-property table (progprops.py: user-block words that travel with the
programs), (4) the documented rules of this file (every rule has an entry in rules.RULES with status P / H and its evidence), (5) `ctx`: per-submission values (pass_id,
slot id), (6) `overrides`: {(object path, field): value}, an explicit and COUNTED escape hatch; the acceptance tests fill it from the capture and report its size.
build.py never reads a capture, never branches on a scene name and holds no per-scene table.

Provenance.  Every field of the built objects carries a source tag: `default` (the XML default: a corpus constant), `rule:<id>`, `layout` (an address chosen by layout.py), `blob:<item>`
(taken from a blob-store item or a pipeline entry of its manifest), `props:<group>` (program-property table), `ctx` (submission context) or `override`.  `Built.field_counts()` counts
them over the leaves of the Pass.

Scope (M2): one colour attachment, no depth / stencil, 1 sample, one non-indexed triangle draw with opaque blending and full write mask, fragment shader without varyings
(r2_t0, r_tri, r2_t_vp class).  Anything else raises Unsupported with the first feature that is outside.
"""
import collections
import copy
import json
import os
import struct
import sys

try:
    from . import blobstore, compose, container, decode, desc, formats, layout as L, progprops, rules, scenedesc, texstate, userblock
    from .gen import agx3_desc_pack as D
    from .gen import agx3_pack as P
    from .gen import agx3_user_pack as U
    from .packrt import Sym
except ImportError:                        # run as a script from tools/agxgen
    import blobstore, compose, container, decode, desc, formats, progprops, rules, scenedesc, texstate, userblock
    import layout as L
    from gen import agx3_desc_pack as D
    from gen import agx3_pack as P
    from gen import agx3_user_pack as U
    from packrt import Sym


NotSupported = rules.NotSupported          # the builder refuses what it does not handle (reason text + stable feature keys); `Unsupported` is the M2 name
Unsupported = NotSupported


class NeedsRule(NotSupported):
    """a value has no rule and no named source (the open-questions list / m2-report.md "needs a rule")"""


Ctx = collections.namedtuple('Ctx', 'pass_id slot_id slot_ids', defaults=(None,))
# per-submission values.  pass_id (user word +0x810) is an id the submitter picks per pass (U: nothing in the corpus relates it to anything; 271 distinct values); slot_id (trailer entry
# +0x18) is the resource slot of the render target (0x14..0x18 in the corpus: an IOGPU resource id, H).  A generator takes both from its caller: these defaults are the values of the
# first captured triangle, only so that a set is reproducible.
DEFAULT_CTX = Ctx(pass_id=0x0a0509af, slot_id=0x14)


def ctx_of(cap):
    """the submission context of a decoded capture (pass_id, the slot id of every trailer entry in order): what a scoreboard / test takes from the capture because the submitter chooses them"""
    return Ctx(cap.submit.user.pass_id, cap.submit.entries[0].slot_id, tuple(e.slot_id for e in cap.submit.entries))



# ---------------------------------------------------------------- provenance
class Prov(object):
    def __init__(self):
        self.tags = {}

    def put(self, obj, name, tag):
        self.tags[(id(obj), name)] = tag

    def get(self, obj, name):
        return self.tags.get((id(obj), name), 'default')


def _walk_to(obj, dotted):
    """(owner struct, last name, index or None) of a dotted field path (a[i] allowed on any component)"""
    parts = dotted.split('.')
    for p in parts[:-1]:
        obj = _getp(obj, p)
    last = parts[-1]
    if '[' in last:
        nm, i = last[:-1].split('[')
        return obj, nm, int(i)
    return obj, last, None


def _getp(obj, p):
    if '[' in p:
        nm, i = p[:-1].split('[')
        return getattr(obj, nm)[int(i)]
    return getattr(obj, p)


def setf(prov, obj, dotted, value, tag):
    """set one field (dotted path) and record its source; returns obj"""
    owner, nm, idx = _walk_to(obj, dotted)
    if idx is None:
        setattr(owner, nm, value)
    else:
        getattr(owner, nm)[idx] = value
    prov.put(owner, nm, tag)
    return obj


def mk(prov, cls, spec, tag):
    """a struct of class cls with the XML defaults and the fields of spec ({dotted: value} or {dotted: (value, tag)}) set"""
    o = cls()
    for k, v in spec.items():
        if isinstance(v, tuple) and len(v) == 2 and isinstance(v[1], str) and v[1].split(':')[0] in ('rule', 'layout', 'blob', 'props', 'ctx', 'default'):
            setf(prov, o, k, v[0], v[1])
        else:
            setf(prov, o, k, v, tag)
    return o


# ---------------------------------------------------------------- object paths (shared by overrides and the leaf diff)
def iter_objects(p):
    """(path, struct) of every structured object of a Pass, in a stable order; the path scheme is the one overrides use"""
    out = [('submit.header', p.submit.header), ('submit.user', p.submit.user), ('submit.trailer_header', p.submit.trailer_header)]
    out += [('submit.entry[%d]' % i, e) for i, e in enumerate(p.submit.entries)]
    for i, b in enumerate(p.stream.blocks):
        out += [('stream[%d].part[%d]' % (i, j), x) for j, x in enumerate(b.parts)]
        if b.record is not None:
            out.append(('stream[%d].record' % i, b.record))
    for o in p.objects:
        out.append(('obj:%s' % _obj_id(o), o.value))
    return out


def _obj_id(o):
    return ('%s %s' % (o.kind, o.how)) if o.how.startswith('array entry') else o.how


def iter_leaves(obj, prefix=''):
    """(dotted path, owner, field name, index or None, value) of every leaf field of a struct"""
    for f in type(obj).fields():
        x = getattr(obj, f['name'])
        n = f['count']
        for i in range(n or 1):
            xi = x[i] if n else x
            nm = '%s%s%s' % (prefix, f['name'], '[%d]' % i if n else '')
            if f['kind'] == 'struct':
                for r in iter_leaves(xi, nm + '.'):
                    yield r
            else:
                yield nm, obj, f['name'], (i if n else None), xi


def leaf_key(f, v):
    return decode._fval(f, v)


def leaf_diff(a, b):
    """[(object path, dotted field, value in a, value in b)] over the structured objects of two passes (objects present in only one are listed with field '<object>')"""
    da, db = dict(iter_objects(a)), dict(iter_objects(b))
    out = []
    for path, x in da.items():
        y = db.get(path)
        if y is None:
            out.append((path, '<object>', None, None))
            continue
        for (nm, owner, fname, idx, v), (_, _, _, _, w) in zip(iter_leaves(x), iter_leaves(y)):
            f = [f for f in type(owner).fields() if f['name'] == fname][0]
            if leaf_key(f, v) != leaf_key(f, w):
                out.append((path, nm, v, w))
    for path in db:
        if path not in da:
            out.append((path, '<object>', None, None))
    return out


# ---------------------------------------------------------------- the plan: what the description says, reduced to what M2 builds
class Plan(object):
    def __init__(self, d, policy=None):
        feats = []
        self.policy_hint = policy               # None: derived from the description's creation order

        def bad(feature, detail=None):
            feats.append((feature, detail or feature))
        t = d.targets
        if len(t.color) > 1:
            same = all((x.format, x.load, x.store, x.samples, x.width, x.height) == (t.color[0].format, 'clear', 'store', 1, t.width, t.height) and x.resolve is None for x in t.color)
            if len(t.color) != 4 or not same or t.depth is not None or t.stencil is not None or any(len(p.color_attachments) != 4 for p in d.pipelines) \
                    or formats.is_subrange(t.color[0].format, t.width, t.height):
                bad('multiple render targets', '%d colour attachments (rule mrt_attachments: only four equal clear / store targets without depth, not sub-range)' % len(t.color))
        if len(t.color) == 0 and t.depth is None and t.stencil is None:
            bad('no attachment', 'no colour, depth or stencil attachment')
        if t.stencil is not None:
            if t.stencil.format == 'stencil8' and t.depth is None:                 # M3c: S8 alone (rule zls_planes)
                if t.stencil.load != 'clear' or t.stencil.store not in ('store', 'dontcare'):
                    bad('stencil load / store action', 'stencil load %s / store %s' % (t.stencil.load, t.stencil.store))
            elif t.stencil.format != 'depth32_float_stencil8' or t.depth is None or t.depth.format != t.stencil.format:
                bad('stencil attachment other than depth32f_stencil8 (S8 alone)')
            elif t.stencil.load != 'clear' or t.stencil.store not in ('store', 'dontcare'):
                bad('stencil load / store action', 'stencil load %s / store %s' % (t.stencil.load, t.stencil.store))
        if t.depth is not None:
            dp = t.depth
            if dp.format not in rules.DEPTH_FORMATS:
                bad('depth format %s' % dp.format)
            if dp.format == 'depth16_unorm' and any(r.depth_bias is not None for r in d.raster_states.values()):
                bad('depth bias with depth16', 'depth bias with a depth16 attachment (entry constant of D16 with a bias is not derived)')
            if (dp.load, dp.store) != ('clear', 'store') and not (dp.samples == 4 and (dp.load, dp.store) == ('clear', 'dontcare')):
                bad('depth load / store action other than clear / store', 'depth load %s / store %s' % (dp.load, dp.store))
            if (dp.samples != 1 and not (dp.format == 'depth32_float' and dp.samples == 4 and dp.load == 'clear' and t.stencil is None and t.color and t.color[0].samples == 4)) or dp.width != t.width or dp.height != t.height or dp.texture is None or dp.texture.mip_levels != 1:
                bad('depth attachment with samples / another extent / mip levels')
        layered_ok = (t.layers == 4 and t.render_target_array_length == 4 and len(t.color) == 1 and t.color[0].texture is not None and t.color[0].texture.type == '2d_array'
                      and t.color[0].texture.array_length == 4 and t.color[0].samples == 1 and t.depth is None and t.stencil is None and t.color[0].format == 'rgba8_unorm')       # rule layered_target (H, r2_f_layered)
        if t.visibility_buffer is not None or ((t.layers != 1 or t.render_target_array_length) and not layered_ok):
            bad('visibility buffer / layers', ('visibility buffer (occlusion query): a third trailer entry for the buffer (size 2 x 128 bytes, share 1 %, unk_010 0xf), the buffer at +0x4f00 of the constants heap (allocation named VIS in the capture), D0DrawVis; no rule (the open-questions list Q19 B; answer: U, +0x4f00 is H by the small-allocation bump order)') if t.visibility_buffer is not None else 'layers / render-target array length other than the four-slice layered target')
        if d.setup:
            bad('setup steps (a pass with an earlier pass)')
        c = t.color[0] if t.color else None
        if c is not None:
            if c.samples == 1:
                if c.resolve is not None:
                    bad('MSAA / resolve')
                if c.load != 'clear' or c.store != 'store':
                    bad('colour load / store action other than clear / store', 'colour load %s / store %s (M2: clear / store)' % (c.load, c.store))
            else:                                                       # M3c rule msaa_pass: 2 / 4 / 8 samples at 64x64, clear + resolve / store-and-resolve (store alone: no resolve target)
                if c.samples not in rules.SAMPLE_POSITIONS or (t.width, t.height) != (64, 64):
                    bad('MSAA / resolve', 'MSAA with %d samples at %dx%d (only 2 / 4 / 8 samples at 64x64 are known)' % (c.samples, t.width, t.height))
                if c.load != 'clear' or (c.store not in ('resolve', 'store_and_resolve') or c.resolve is None) and not (c.store == 'store' and c.resolve is None):
                    bad('colour load / store action other than clear / store', 'MSAA colour load %s / store %s' % (c.load, c.store))
                if t.stencil is not None or (t.depth is not None and not (t.depth.format == 'depth32_float' and t.depth.samples == c.samples == 4)):
                    bad('depth attachment with samples / another extent / mip levels', 'MSAA with depth / stencil attachment: not modelled')
            if c.format not in formats.TILE_FORMAT_WORD:
                bad('colour format other than rgba8_unorm / bgra8_unorm', 'colour format %s (tile format / sRGB / swizzle words of the other formats are not derived yet)' % c.format)
            elif 'int' in c.format and (c.samples != 1 or len(t.color) != 1 or c.format not in ('r32_uint', 'rgba8_uint', 'rgba32_sint')):
                bad('integer colour format (end-of-tile descriptor block at D1+0x8c0)', 'colour format %s: only the three captured integer formats with one target, no MSAA are built (rule integer_tail)' % c.format)
            if c.texture is not None and c.texture.compression == 'lossy' and not (c.format == 'rgba8_unorm' and (t.width, t.height) == (64, 64) and c.samples == 1 and len(t.color) == 1):
                bad('uncompressed / lossy colour target', 'lossy colour target other than 64x64 rgba8 (rule lossy_target: one scene)')
            if t.width != c.width or t.height != c.height:
                bad('render area differs from the colour attachment extent', 'render area %dx%d' % (t.width, t.height))
        if len(d.draws) == 0:
            bad('no draw (clear / load-store only pass)')
        if feats and len(d.draws) == 0:
            raise NotSupported('; '.join(x[1] for x in feats), [x[0] for x in feats])
        dr = d.draws[0]
        pl = [p for p in d.pipelines if p.name == dr.pipeline][0]
        for dd in d.draws[1:]:
            if dd.blend_constant != dr.blend_constant or dd.bindings != dr.bindings:
                bad('several draws with different bindings / blend constant')
            if dd.raster != dr.raster:
                import dataclasses
                ra, rb = dataclasses.replace(d.raster_states[dd.raster], depth_bias=None), dataclasses.replace(d.raster_states[dr.raster], depth_bias=None)
                if ra != rb:
                    bad('several draws with different raster state (other than depth bias)')
            if dd.primitive != dr.primitive:
                bad('several draws with different primitive types', 'several draws with different primitive types (answer Q20 D: U, no capture; the natural rule, re-emit only the changed record, is untested)')
        for dd in d.draws:
            if dd.kind == 'draw_patches' or dd.patches:
                bad('tessellation draw')
            elif dd.kind == 'draw_mesh' or dd.mesh_draw:
                bad('mesh draw')
            elif dd.kind == 'dispatch_tile' or dd.tile_dispatch:
                bad('tile dispatch')
            elif dd.indirect and (len(d.draws) != 1 or dd.indirect.buffer not in [b_.name for b_ in d.resources.buffers] or dd.visibility or (dd.kind == 'draw_indexed' and (dd.index is None or dd.index.type not in ('u16', 'u32')))):
                bad('indirect draw')
            elif dd.kind == 'draw_indexed' and (dd.index is None or (dd.index.count is None and not dd.indirect) or dd.index.type not in ('u16', 'u32')):
                bad('indexed draw without an index buffer')
            if dd.visibility:
                bad('occlusion query', 'occlusion query draw: a driver kernel launch before the draw (vertex-state tag 0x24, its own ESL block and code record), the stream records PppFr2 / PppRec00840002 and the visibility mode of PppFr are not derived: three captures (r_occl, r3_occl_bool / count), no census (the open-questions list Q19 B; answer: U, no driver code located, the launch and the two records would be carried per mode)')
            if dd.base_instance != dr.base_instance:
                bad('several draws with different base instances')
        if dr.primitive is not None and dr.primitive not in rules.PRIMITIVE_ENUM:
            bad('primitive type %s' % dr.primitive)
        if pl.kind != 'render' or pl.tessellation or pl.mesh:
            bad('pipeline kind other than plain render')
        if pl.sample_count != (c.samples if c is not None else 1) or (pl.alpha_to_coverage and c is None):
            bad('alpha to coverage / MSAA pipeline')
        if pl.color_attachments:
            col = pl.color_attachments[0]
        rs = d.raster_states[dr.raster]
        if not rs.rasterization_enabled:
            bad('rasterisation discard')
        if len(rs.viewports) != 1 and not (len(rs.viewports) == 2 and (not rs.scissors or len(rs.scissors) in (1, 2))):
            bad('several viewports')
        if rs.scissors and len(rs.scissors) > 1 and len(rs.scissors) != len(rs.viewports):
            bad('several scissors')
        vbs = [x for x in dr.bindings if x.kind == 'buffer' and x.stage == 'vertex']
        if [x.slot for x in vbs] not in ([0], [0, 1], [0, 1, 2]) and len(vbs) > 1:
            bad('several vertex buffers (D0 holds one base address)', '%d vertex buffer bindings (slots %s): only slots 0 and 1 are known (D0 +0xa0 / +0xa8)' % (len(vbs), [x.slot for x in vbs]))
        for b_ in dr.bindings:
            if b_.kind == 'bytes':
                if b_.data is None or len(scenedesc.segment_bytes(b_.data)) != 4 or b_.stage != 'vertex':
                    bad('inline bytes binding other than one 4-byte vertex constant')
            elif b_.kind in ('texture', 'sampler'):
                pass                                                    # checked below (rule sampled_texture)
            elif b_.kind != 'buffer':
                bad('%s binding' % b_.kind)
            elif (b_.resource is None or b_.unknown) and not (b_.resource is None and b_.slot == 1 and len(vbs) == 3):
                bad('nil / unknown buffer binding')
        tb_ = [b_ for b_ in dr.bindings if b_.kind == 'texture']
        sb_ = [b_ for b_ in dr.bindings if b_.kind == 'sampler']
        self.tex = self.smp = None
        if tb_ or sb_:
            try:
                self._check_sampled(d, dr, tb_, sb_, c)
            except texstate.Unsupported as e:
                bad(e.feature, e.detail)
            except KeyError:
                bad('nil / unknown texture or sampler binding')
        if feats:
            raise NotSupported('; '.join(x[1] for x in feats), [x[0] for x in feats])
        self.draws = list(d.draws)
        self.launches = []                      # draw indices at which the stream (re)emits the pipeline group: the first draw and every change of pipeline
        for i, x in enumerate(self.draws):
            if i == 0 or x.pipeline != self.draws[i - 1].pipeline:
                self.launches.append(i)
        self.rasters = []                       # distinct raster states in order of first use (depth-bias array entries)
        for x in self.draws:
            if x.raster not in self.rasters:
                self.rasters.append(x.raster)
        self.pipelines = []                     # distinct pipelines in order of first use (VA-0 table slots)
        for x in self.draws:
            if x.pipeline not in self.pipelines:
                self.pipelines.append(x.pipeline)
        self.desc, self.color, self.draw, self.pipeline, self.raster = d, c, dr, pl, rs
        self.ds = d.depth_stencil_states[dr.depth_stencil]
        self.width, self.height = t.width, t.height
        self.ncolor = len(t.color)
        self.samples = c.samples if c is not None else 1
        self.ms = self.samples > 1
        self.ms_only = self.ms and c.resolve is None            # rule msaa_store_only (H, r3_ms4_store): store without a resolve target, the multisample surface is the only target
        if self.ms_only and c.spare_resolve is None:             # the capture holds the harness's unused 1x texture of the scene as a render-target allocation (raw tag plane at +0x4000) that no pointer of the pass names: the description must carry it (spare_resolve), else it has no layout role
            raise NotSupported('MSAA store without resolve: the unreferenced 1x render-target allocation of the scene has no layout role (builder would match everything else: trailer, tail, flags)', ['MSAA store without resolve (unreferenced render-target allocation)'])
        self.ms_data = self.ms_tag = self.ms_seg = 0
        if c is not None:
            self.fmt = formats.FORMATS[c.format]
            self.compressed = c.texture is None or bool(c.texture.allow_gpu_optimized_contents)
            self.lossy = c.texture is not None and c.texture.compression == 'lossy'
            self.layers = t.layers if (c.texture is not None and c.texture.type == '2d_array') else 1
            self.data_bytes, self.tag_bytes, self.rt_alloc = formats.rt_layout(c.format, t.width, t.height, self.compressed, self.lossy, self.layers)
            self.subrange = formats.is_subrange(c.format, t.width, t.height, self.compressed) or self.lossy
            self.rt_role, self.rt_off = (L.CONST_TABLE, L.small_alloc_offset(self.data_bytes + self.tag_bytes, _inline_bytes(d, 'inline'), self.tag_bytes > 0)) if self.subrange else ('RT_COLOR0', 0)
            if self.lossy:                                          # rule lossy_target (H): a sub-range of the driver pool
                self.rt_role, self.rt_off = L.DRVPOOL58, 0x800
            if self.ms:
                self.ms_data, self.ms_tag, self.ms_seg = formats.ms_layout(c.format, t.width, t.height, self.samples)
        else:                                                   # M3c: no colour attachment (depth / stencil only)
            self.lossy = False
            self.layers = 1
            self.fmt, self.compressed, self.data_bytes, self.tag_bytes, self.rt_alloc, self.subrange, self.rt_role, self.rt_off = None, True, 0, 0, 0, False, None, 0
        self.depth = t.depth
        self.zattach = t.depth if t.depth is not None else t.stencil          # the attachment that names the format of the depth / stencil allocation (S8 alone: the stencil attachment)
        self.zls = formats.zls_layout(self.zattach.format, t.width, t.height) if self.zattach is not None and self.zattach.format in formats.DEPTH_NAMES else None
        self.zms = self.depth is not None and self.depth.samples > 1       # rule msaa_depth (H): the depth plane of a 4x pass is a private multisample surface
        self.ms_role = 'RT_MS1' if self.zms else 'RT_MS0'
        self.zms_seg = 0
        if self.zms:
            zd, zt, zseg = formats.ms_layout('depth32_float', t.width, t.height, self.depth.samples)
            self.zls, self.zms_seg = (zd, zt, None, 0, 0, zseg), zseg
        self.depth_alloc = (self.zls[0], self.zls[1], self.zls[5]) if self.zls is not None else None
        # rule zls_subrange (H): a depth / stencil plane set whose data + tag is under 16 KiB is a sub-range of the constants pool at +0x5000, like a small colour target (r_dep_d16, r_dep_s8)
        self.zsub = self.zls is not None and not self.zms and (self.zls[0] + self.zls[1] if self.depth is not None else self.zls[3] + self.zls[4]) < formats.SUBRANGE_LIMIT
        self.zrole, self.zoff = (L.CONST_TABLE, L.small_alloc_offset(self.zls[0] + self.zls[1] if self.depth is not None else self.zls[3] + self.zls[4], _inline_bytes(d, 'inline'), (self.zls[1] if self.depth is not None else self.zls[4]) > 0)) if self.zsub else ('RT_MS0' if self.zms else 'RT_DEPTH', 0)


    def _check_sampled(self, d, dr, tb_, sb_, c):
        """rule sampled_texture (H): one 2-D / array / 3-D / cube texture and one sampler bound to the fragment stage at slot 0, one pipeline launch, no blend constant, no sub-range colour target"""
        if len(tb_) != 1 or len(sb_) != 1 or tb_[0].slot != 0 or sb_[0].slot != 0 or tb_[0].stage != 'fragment' or sb_[0].stage != 'fragment':
            raise texstate.Unsupported('texture / sampler binding layout', 'only one texture and one sampler at slot 0 of the fragment stage are known (%d / %d)' % (len(tb_), len(sb_)))
        if tb_[0].resource is None or sb_[0].resource is None or tb_[0].unknown or sb_[0].unknown:
            raise KeyError('nil')
        tex = [x for x in d.resources.textures if x.name == tb_[0].resource][0]
        smp = [x for x in d.resources.samplers if x.name == sb_[0].resource][0]
        texstate.check(tex)
        texstate.sampler_spec(smp)
        texstate.memory(tex)
        if blobstore.buffer_regime(scenedesc.to_dict(d), self.policy_hint) == 'inline':
            texstate.sampler_record(smp)
        if any(x.pipeline != dr.pipeline for x in d.draws):
            raise texstate.Unsupported('textures with several pipelines', 'texture binding with several pipeline launches: the D5 slots per launch are not known')
        if dr.blend_constant and any(dr.blend_constant):
            raise texstate.Unsupported('textures with blend constants', 'texture binding together with blend constants: D5 slot not known')
        if c is not None and formats.is_subrange(c.format, d.targets.width, d.targets.height, c.texture is None or bool(c.texture.allow_gpu_optimized_contents)):
            raise texstate.Unsupported('textures with a sub-range colour target', 'the sub-range colour target and the texture would share the constants pool')
        self.tex, self.smp = tex, smp


# ---------------------------------------------------------------- blob store access, by key
def default_slots(ctx, n):
    """one trailer slot id per entry for the default context: entry i gets slot_id + (n - 1 - i) (depth first: slot + 1 then slot, as in the captures; four targets: slot + 3 .. slot)"""
    return tuple(ctx.slot_id + n - 1 - i for i in range(n))


_GENERATED = []


def generated_scenes():
    """names of the scenes the builder reproduces (the committed scoreboard snapshot tests/data/m3_generated.txt): the preferred donors.  A name list, not a capture"""
    if not _GENERATED:
        p = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'tests', 'data', 'm3_generated.txt')
        _GENERATED.append(frozenset(open(p).read().split()) if os.path.exists(p) else frozenset())
    return _GENERATED[0]


def select_donor(store, d, exclude=(), policy=None):
    """the CONTEXT donor of a description (compose.select_context): the store scene whose key equals the description's (blobstore.scene_key: samples, per-target format / load / store / resolve,
    "an earlier render pass wrote the target", pipelines, draws), else the one with the same key without draw count and per-draw kinds; preferably the same size, then by name.  Raises NeedsRule when no
    scene has the key.  The items of the pass are NOT all taken from this scene any more: `compose_bundle`."""
    try:
        return compose.select_context(store, scenedesc.to_dict(d), exclude, policy, generated_scenes())
    except compose.ComposeError as e:
        raise _compose_refusal(e)


def _compose_refusal(e):
    return (NeedsRule if e.needs_rule else NotSupported)(e.reason, e.features) if not e.needs_rule else NeedsRule(e.reason)


def compose_bundle(store, d, exclude=(), policy=None, join=None, context=None, depth_free=False):
    """the Bundle the builders take their items from, assembled per item (compose.py): the context donor's items, a pipeline launch of another scene where the context donor lacks the launch's key"""
    try:
        return compose.compose(store, scenedesc.to_dict(d), exclude, policy, generated_scenes(), join, context, depth_free)
    except compose.ComposeError as e:
        raise _compose_refusal(e)


# ---------------------------------------------------------------- the builder
class Region(object):
    """bytes of the pass image that are not a typed object: heap records, constant tables, vertex data.  sites: [desc.Site] with symbolic targets"""
    def __init__(self, role, offset, data, sites, how, tag='blob'):
        self.role, self.offset, self.data, self.sites, self.how, self.tag = role, offset, bytes(data), list(sites), how, tag

    @property
    def length(self):
        return len(self.data)


class Built(object):
    """pass_: the Pass; regions: [Region]; layout: layout.Layout; prov: Prov; donor / candidates: store scenes; props_used: {group: key entry}; rt: render target facts;
    placed: {item local name: (role, offset)} (two pipelines with equal code have two items with one store name: each is its own copy, as in the capture); placed_by_name: {store name: [local name]}; overrides_applied: [(path, field)]"""
    def __init__(self):
        self.pass_ = None
        self.regions = []
        self.layout = None
        self.prov = Prov()
        self.donor = None
        self.bundle = None
        self.composition = None
        self.candidates = []
        self.props_used = {}
        self.props_values = {}                                 # {group: {field: value}} the program-property words the pass took (blobpack: they travel in the pack)
        self.used_items = []                                   # local names of the bundle items the builder took (blobpack writes exactly these)
        self.fills = {}                                        # {item local name: [(offset, length, kind)]} ranges of a used item the builder writes itself (VA-0 table entries, the sampler record)
        self.item_places = {}                                  # {item local name: (layout role, offset)} where the pass put each used item (ESL blocks and region items)
        self.rt = None
        self.depth_rt = None
        self.placed = {}
        self.placed_by_name = {}
        self.carried = []                                      # [(program item, object.field, value, source)] fields copied WITH a compiled program (PipelineState / PassProgramProps)
        self.overrides_applied = []
        self.plan = None

    def field_counts(self):
        """Counter of leaf fields of the typed objects by source kind: default, rule, layout, blob, props, ctx, override"""
        c = collections.Counter()
        for path, obj in iter_objects(self.pass_):
            for nm, owner, fname, idx, v in iter_leaves(obj):
                c[self.prov.get(owner, fname).split(':')[0]] += 1
        return c

    def carried_counts(self):
        """Counter of the carried fields by program kind: pipeline (PipelineState: the fragment record and vertex launch words of a pipeline) / pass (PassProgramProps: user-block words of the pass programs)"""
        c = collections.Counter()
        for item, fld, v, src in self.carried:
            c['pipeline' if item.startswith('pipeline') else 'pass'] += 1
        return c

    def lookup_counts(self):
        """{rule id: number of typed leaves} of the leaves that a LOOKUP rule (rules.LOOKUPS: one scene or a table) set to a value other than the XML default of the field (a rule that sets a field to its
        default says nothing about the lookup: the pass does not depend on it)"""
        c = collections.Counter()
        for path, obj in iter_objects(self.pass_):
            try:
                base = type(obj)()
            except Exception:
                base = None
            for nm, owner, fname, idx, v in iter_leaves(obj):
                t = self.prov.get(owner, fname)
                if not (t.startswith('rule:') and t[5:] in rules.LOOKUPS):
                    continue
                if base is not None:
                    try:
                        o2, n2, i2 = _walk_to(base, nm)
                        dv = getattr(o2, n2) if i2 is None else getattr(o2, n2)[i2]
                        if dv == v:
                            continue
                    except Exception:
                        pass
                c[t[5:]] += 1
        return dict(c)

    def field_classes(self):
        """the typed leaves of the Pass by origin, in the words of the fix pass: by rule (rule + default; the leaves of lookup rules are counted apart), by lookup (rules.LOOKUPS), by layout, carried with a program
        (blob + props), context (ctx + override)"""
        c = self.field_counts()
        lk = sum(self.lookup_counts().values())
        return {'rule': c['rule'] + c['default'] - lk, 'lookup': lk, 'layout': c['layout'], 'carried': c['blob'] + c['props'], 'context': c['ctx'] + c['override']}

    def tags_of(self):
        """{(object path, dotted field): tag} for every non-default leaf"""
        out = {}
        for path, obj in iter_objects(self.pass_):
            for nm, owner, fname, idx, v in iter_leaves(obj):
                t = self.prov.get(owner, fname)
                if t != 'default':
                    out[(path, nm)] = t
        return out

    def addr_map(self):
        return self.layout.addr_map()


ESL_F_ORDER = ('partial_background', 'background_args', 'eot_a', 'eot_b', 'partial_eot_a', 'partial_eot_b')
USER_PROGRAM_FIELDS = ('background_args_va', 'eot_a_va', 'eot_b_va', 'partial_background_va', 'partial_eot_a_va', 'partial_eot_b_va')
BLOCK_ALIGN = 0x40          # M3c: 0x40 (r2_clrsz_dcs_1920x1080: a 0x110-byte kernel is followed by the next at +0x30); all earlier layouts are consistent with it
REGION_RECORD = 0x2d00
REGION_TABLES = 0x2000          # bytes of the driver tables at the start of the record; the vertex data starts at +0x2000 (CONST+0x4d00, rule const_region, H)


class _Builder(object):
    va0_base = 0x1c0                                             # first VA-0 table slot of a pipeline of this pass: after the driver's own program entries (a pass after an earlier pass: after the earlier pass's table, prefill.py)

    def __init__(self, d, store, lay, props, overrides, ctx, exclude, policy=None):
        self.d, self.store, self.props, self.ctx = d, store, props, ctx
        self.policy = policy
        if self.policy is not None and self.policy not in blobstore.POLICIES:
            raise ValueError('unknown vertex-data placement policy %r' % (policy,))
        self.overrides = dict(overrides or {})
        self.exclude = exclude
        self.B = Built()
        self.prov = self.B.prov
        self.plan = Plan(d, self.policy)
        self.B.plan = self.plan
        self.lay = lay

    # -- helpers
    def _take_items(self):
        """the items of the pass: compose.compose (per-item donors); Built.donor is the context donor, Built.bundle the assembled bundle, Built.composition what it is made of"""
        B = self.B
        if getattr(self, 'bundle', None) is not None:           # blobpack: the composed bundle comes from a program pack, nothing from the blob store
            self.bun = self.bundle
            B.donor, B.candidates, B.bundle, B.composition = self.bun.donor_name, [], self.bun, None
            self.donor_desc = self.bun.passinfo
        else:
            self.bun = compose_bundle(self.store, self.d, self.exclude, self.policy, getattr(self, 'join', None), getattr(self, 'context', None), getattr(self, 'depth_free', False))
            c = self.bun.composition
            B.donor, B.candidates, B.bundle, B.composition = c.context, c.candidates, self.bun, c
            self.donor_desc = self.bun.passinfo
        self.pool_extra = compose.pool_sizes(self.bun, rules.program_heap_size(self.plan.samples))

    def u(self, obj, name, value, tag):
        setf(self.prov, obj, name, value, tag)

    def run(self):
        pl = self.plan
        B = self.B
        self._take_items()
        if len(self.bun.pipelines) != len(pl.launches):
            raise NeedsRule('the donor has %d pipeline launches, the description needs %d' % (len(self.bun.pipelines), len(pl.launches)))
        self.pipe = self.bun.pipelines[0]
        if self.lay is None:
            self.lay = L.Layout(([] if (pl.subrange or pl.color is None or pl.ms_only) else [('RT_COLOR%d' % i, pl.rt_alloc) for i in range(pl.ncolor)]) + ([('RT_COLOR0', pl.rt_alloc)] if pl.ms_only else []) + ([(pl.ms_role, pl.ms_data)] if pl.ms else []) + ([('RT_MS0', pl.zms_seg)] if pl.zms else []) + ([('RT_DEPTH', pl.depth_alloc[2])] if pl.zls is not None and not pl.zsub and not pl.zms else []), extra_pools=self.pool_extra)
        B.layout = self.lay
        B.depth_rt = None
        if pl.zls is not None and not pl.zms:
            z = pl.zls
            if pl.zsub and pl.subrange:
                raise NotSupported('colour and depth targets both sub-ranges of the constants pool', ['sub-range colour and depth targets'])
            fillz = formats.FORMATS['depth32_float' if pl.zattach.format == 'depth32_float_stencil8' else pl.zattach.format].tag_fill
            runs = ([(z[0], z[1], fillz)] if pl.depth is not None else []) + ([(z[2] + z[3], z[4], 0x1f)] if z[2] is not None else [])
            B.depth_rt = {'role': pl.zrole, 'offset': pl.zoff, 'subrange': pl.zsub, 'format': pl.zattach.format, 'width': pl.width, 'height': pl.height,
                          'alloc': (z[0] + z[1] if pl.depth is not None else z[3] + z[4]) if pl.zsub else z[5], 'runs': runs}
        B.rt = None if pl.color is None else {'role': pl.rt_role, 'offset': pl.rt_off, 'subrange': pl.subrange, 'compressed': pl.compressed, 'format': pl.color.format, 'width': pl.width, 'height': pl.height, 'data': pl.data_bytes, 'tag': pl.tag_bytes, 'alloc': pl.rt_alloc}
        self._place_items()
        self._attach_objects()
        self._state_records()
        self._stream()
        self._submit()
        self._objects_list()
        self._apply_overrides()
        return B

    # -- items of the donor: where they go, with symbolic sites
    def _items(self):
        """donor items the builder takes from the store, by (local name, item).  Scene data that the description generates (inline buffer bytes) is not taken."""
        out = []
        self.region_table = None
        self.B.used_items = []
        for local, it in self.bun.items.items():
            if it.role == 'CONST' and it.kind in ('scene', 'template') and it.family == 'ctable' and it.offset < self._donor_inline_end():          # buffer data of the donor (an indirect-argument buffer is classified as a table by the store)
                continue
            if it.role == 'CONST' and self.plan.tex is not None and it.offset >= texstate.TEX_PLAIN_OFFSET and it.offset != REGION_RECORD:
                continue                                              # the sampled texture's memory (data / tag plane) was classified as table items of the donor: the builder generates it
            if it.role == 'CONST' and it.offset >= REGION_RECORD:     # the constants-heap record at +0x2d00: driver tables (+0x2000) followed by the vertex data of the 'region' regime
                if blobstore.buffer_regime(scenedesc.to_dict(self.d), self.policy) == 'region':
                    if it.offset == REGION_RECORD:
                        self.region_table = it
                        self.B.used_items.append(local)
                    continue                                          # later runs (index data at +0x4f00) are scene data: generated
            out.append((local, it))
            self.B.used_items.append(local)
        return out

    def _donor_inline_end(self):
        """end of the inline buffer data of the donor in the constants heap: the buffers the donor description binds, rounded up to 0x100 (rule const_inline)"""
        if getattr(self.bun, 'inline_end', None) is not None:    # a program pack carries the number (rule const_inline: the donor's bound buffers rounded up to 0x100)
            return self.bun.inline_end
        dj = blobstore._scene_json(self.B.donor)               # the description of the donor scene (synthetic s1 scenes answer through the overlay, s1.descriptions_visible)
        if dj is None:
            return 0
        try:
            dd = scenedesc.from_dict(dj)
        except ValueError:
            return 0
        return _inline_bytes(dd, None)

    def _scene_block_offset(self):
        """offset of the constants scene block (user vertex_buffer_va): 0x500 + the inline buffer data of the donor (r_tri 0x600, r_tex_* 0x700, r_indirect_idx 0x800, region regime 0x500); H, rule const_inline"""
        return 0x500 + self._donor_inline_end()

    def _place_items(self):
        B, lay = self.B, self.lay
        self.const_shift = _inline_bytes(self.d, self.policy) - self._donor_inline_end()
        B.donor_inline_end = self._donor_inline_end()
        self.items = self._items()
        self.local_of = {}
        self.esl_place = {}                                    # local name -> (role, offset): two ESL items may share one store item (equal bytes) and still be two blocks
        esl_f, esl_v = {}, []
        self.vs_esl, self.fs_esl = {}, {}
        self.kernels, self.extras = [], []
        self.region_items = []                                 # (store role, donor offset, length, placed offset) of every heap / table record of the donor
        for local, it in self.items:
            self.local_of[local] = it
            if it.family == 'esl':
                if it.tag in ('vs_esl', 'kernel'):
                    esl_v.append((local, it))
                elif it.tag == 'extra':                              # the two ESL pairs of the TA clear (one per attachment set), in D3 before the end-of-tile programs (rule ta_clear_programs)
                    esl_f.setdefault('extra', []).append((local, it))
                elif it.tag in ESL_F_ORDER:
                    esl_f[it.tag] = (local, it)
                elif it.tag == 'fs_esl':
                    esl_f.setdefault('fs_esl', []).append((local, it))
                else:
                    raise NotSupported('ESL item %s (%s) of the donor is not a plain triangle program' % (local, it.tag))
                continue
            role = L.store_role(it.role)
            off = it.offset + (self.const_shift if role == L.CONST_TABLE else 0)       # rule const_inline: the driver tables follow the inline data, shifted by the difference of the inline sizes
            B.placed[local] = (role, off)
            B.placed_by_name.setdefault(it.name, []).append(local)
            self.region_items.append((it.role, it.offset, it.length, off))
            lay.fixed(role, off, it.length, key=local, rule='C donor offset of a heap / table record (CONST: shifted by the inline data)')
        # ESL pools: bump allocation with 0x80 alignment, in a fixed order (rule esl_order)
        for local, it in esl_v:
            off = lay.reserve(L.ESL_V, it.length, BLOCK_ALIGN, key=local, rule='R esl bump 0x80')
            self.esl_place[local] = (L.ESL_V, off)
            if it.tag == 'vs_esl':
                self.vs_esl[_pipe_index(local)] = (local, it, off)
            else:
                self.kernels.append((local, it, off))
        for local, it in esl_f.get('extra', []):
            off = lay.reserve(L.ESL_F, it.length, BLOCK_ALIGN, key=local, rule='R esl bump 0x80')
            self.esl_place[local] = (L.ESL_F, off)
            self.extras.append((local, it, off))
        order = sorted([t for t in ESL_F_ORDER if t in esl_f], key=lambda t: esl_f[t][1].offset)       # the driver compiles the pass programs in an order that depends on the pass key (MSAA: partial_eot_a before eot_a): the donor's order
        for t in order:
            local, it = esl_f[t]
            off = lay.reserve(L.ESL_F, it.length, BLOCK_ALIGN, key=local, rule='R esl bump 0x80')
            self.esl_place[local] = (L.ESL_F, off)
        for local, it in esl_f.get('fs_esl', []):
            off = lay.reserve(L.ESL_F, it.length, BLOCK_ALIGN, key=local, rule='R esl bump 0x80')
            self.esl_place[local] = (L.ESL_F, off)
            self.fs_esl[_pipe_index(local)] = (local, it, off)
        self.esl_f = esl_f
        for local, it in self.items:
            if it.family == 'esl':
                self.B.item_places[local] = self.esl_place[local]
            else:
                self.B.item_places[local] = B.placed[local]

    def _role_off(self, local):
        return self.esl_place[local]

    def _site_sym(self, local, s):
        """symbol of a store site: a record item placed by us, a fixed device offset, or a parameter site resolved against our own layout"""
        B = self.B
        if s.item is not None:
            t = self.bun.site_targets.get(local, {}).get(s.offset)
            if t is not None:                                       # records with equal bytes share one store item: the target is resolved against the donor's record that holds it
                for x in self.region_items:
                    if x[0] == s.role and x[1] <= t < x[1] + x[2]:
                        return Sym(L.store_role(s.role), x[3] + (t - x[1]))
            who = B.placed_by_name.get(s.item, [])
            if len(who) != 1:                                       # equal records are separate copies in the capture: only the site target (donor offset) says which one
                raise NotSupported('pointer to a record item with %d copies and no donor target' % len(who))
            role, off = B.placed[who[0]]
            return Sym(role, off + s.item_off)
        if s.role.startswith('GAP'):                                # a page after a pool that no allocation maps (an ESL target without memory): relative to the pool below it
            pg = self.bun.roles[s.role]['gpu']
            below = [(r, v) for r, v in self.bun.roles.items() if v['gpu'] + v['size'] <= pg and not r.startswith('GAP')]
            r, v = max(below, key=lambda x: x[1]['gpu'] + x[1]['size'])
            return Sym(L.store_role(r), pg - v['gpu'] + s.target)
        if blobstore.is_static(s.role):
            return Sym(L.store_role(s.role), s.target)
        t = self.bun.site_targets[local][s.offset]
        role = L.store_role(s.role)
        if role not in (L.ATTACH, L.DESC, L.ESL_F, L.ESL_V, L.SCISSOR, L.BIND, L.DEPTHBIAS):
            raise NotSupported('parameter site into %s' % s.role)
        self.param_sites.append((local, s.offset, role, t))
        return Sym(role, t)

    def _blob(self, local, it, how):
        role, off = self._role_off(local)
        sites = [desc.Site(s.offset, s.kind, None, self._site_sym(local, s)) for s in it.sites]
        return decode.PassBlob(role, off, it.payload, sites, how)

    # -- descriptor objects
    def _attach_objects(self):
        pl, lay, prov = self.plan, self.lay, self.prov
        self.param_sites = []
        self.objs = []                                          # DescObject list, in decode order
        if pl.color is None:
            self._attach_sets_nocolour()
        else:
            self._attach_sets_colour()
        self._d0_and_d5()

    def _attach_sets_nocolour(self):
        """a pass without colour attachment (rule nocolour_attach, H: r2_t_depthonly, r3_d*_only, r3_s8_only): ONE attachment set (AttachSet0, no texture state) at D1+0, no second set, no store set,
        no attachment tail blocks"""
        lay = self.lay
        off = lay.reserve(L.ATTACH, 0x300, 1, key='attach set 0', rule='C attachment set at +0')
        assert off == 0
        s = D.AttachSet0()
        self.u(s, 'tex_list_va', Sym(L.ATTACH, 0x20), 'layout')
        self.u(s, 'second_list_va', Sym(L.ATTACH, 0x120), 'layout')
        for k, v in rules.ATTACH_SAMPLERS.items():
            self.u(s, k, v, 'rule:attach_template')
        self.u(s, 'unk_160', Sym(L.ATTACH, 0x168), 'layout')
        for k, v in rules.NOCOLOUR_ATTACH_SET.items():
            self.u(s, k, v, 'rule:nocolour_attach')
        self.objs.append(desc.DescObject('AttachSet0', L.ATTACH, 0, 0x300, s, 'D1 set at +0x0'))
        self.attach_tail = rules.nocolour_attach_tail()
        for (o, data, sites) in self.attach_tail:
            lay.fixed(L.ATTACH, o, len(data), key='attach tail block +0x%x' % o, rule='C descriptor template block')
        self.store_off = None

    def _attach_sets_colour(self):
        pl, lay, prov = self.plan, self.lay, self.prov
        f = pl.fmt
        c = pl.color
        tex = c.texture
        compressed = tex.allow_gpu_optimized_contents and tex.compression in ('lossless', 'lossy') and not (pl.width == 1 and pl.height == 1)
        self.attach_off = [lay.reserve(L.ATTACH, 0x300, 1, key='attach set %d' % i, rule='C attachment sets at +0 and +0x300') for i in (0, 1)]
        assert self.attach_off == [0, 0x300], self.attach_off
        self.store_off = lay.reserve(L.ATTACH, 0x20 + 0x20 * pl.ncolor, 1, key='store set', rule='C store set at +0x600')
        assert self.store_off == 0x600
        tail = rules.attach_tail(c.format, pl.ncolor, pl.samples if pl.ms_only else 1, pl.layers)
        if pl.ms and not pl.ms_only:                                                   # MSAA: the blocks of the end-of-tile descriptors (texture states of the multisample surface and the resolve target, rule msaa_surface)
            sms, srs = D.TexStateWrite(), D.TexStateWrite()                  # the copies are PBE write states (8-bit swizzle, width in bits 24..): the store set's state
            for x_, typ, sc in ((sms, 'Tex2DMS', pl.samples.bit_length() - 2 if pl.samples > 2 else 0), (srs, 'Tex2D', 0)):
                for k, v in rules.write_state(f, pl.width, pl.height, compressed, pl.lossy, pl.layers).items():
                    self.u(x_, k, v, 'rule:msaa_surface')
                self.u(x_, 'type', typ, 'rule:msaa_surface')
                self.u(x_, 'sample_code', sc, 'rule:msaa_surface')
            tail = rules.msaa_attach_tail(pl.samples, pl.ms_data, sms.pack(), srs.pack(), pl.data_bytes, c.store == 'store_and_resolve', pl.ms_role)
        rtsym, tagsym = Sym(pl.rt_role, pl.rt_off), Sym(pl.rt_role, pl.rt_off + pl.data_bytes)
        if 'int' in c.format:                                       # rule integer_tail
            wsi = D.TexStateWrite()
            for k, v in rules.write_state(f, pl.width, pl.height, compressed, pl.lossy, pl.layers).items():
                self.u(wsi, k, v, 'rule:integer_tail')
            tail = rules.integer_attach_tail(c.format, pl.ncolor, pl.data_bytes, wsi.pack(), rtsym, tagsym)
        for (o, data, sites) in tail:
            lay.fixed(L.ATTACH, o, len(data), key='attach tail block +0x%x' % o, rule='C descriptor template block')
        if pl.ms:                                                 # D1 sets and PBE store state describe the private multisample surface (rule msaa_surface)
            rtsym, tagsym = Sym(pl.ms_role, 0), Sym(pl.ms_role, pl.ms_data)
        clear = rules.attach_clear(c.format, c.clear)

        def texstate(cls_spec):
            return cls_spec
        sets = []
        nc = pl.ncolor
        for i, base in enumerate(self.attach_off):
            s = {1: D.AttachSet1, 4: D.AttachSet4}[nc]()
            self.u(s, 'tex_list_va', Sym(L.ATTACH, base + 0x20), 'layout')
            self.u(s, 'second_list_va', Sym(L.ATTACH, base + 0x120), 'layout')
            for ti in range(nc):
                ts = s.tex[ti]
                for k, v in rules.read_state(f, pl.width, pl.height, compressed, pl.lossy, pl.layers).items():
                    if k == 'srgb':                                       # D1 sets: sRGB is word 3 bit 12 (reference 5.9: bit 29 in texture states)
                        self.u(ts, 'unk_00c_b12', int(v), 'rule:ta_clear_d0')
                        continue
                    self.u(ts, k, v, 'rule:read_state')
                if nc > 1:                                                # rule mrt_attachments (H, r_mrt4): tex[i] = colour attachment i, tile slot 0x40 + i
                    self.u(ts, 'base', Sym('RT_COLOR%d' % ti, 0), 'layout')
                    self.u(ts, 'tag', Sym('RT_COLOR%d' % ti, pl.data_bytes), 'layout')
                else:
                    self.u(ts, 'base', rtsym, 'layout')
                    if compressed:
                        self.u(ts, 'tag', tagsym, 'layout')
            ts = s.tex[0]
            if pl.ms:
                self.u(ts, 'type', 'Tex2DMS', 'rule:msaa_surface')
                self.u(ts, 'sample_code', pl.samples.bit_length() - 2 if pl.samples > 2 else 0, 'rule:msaa_surface')
            for k, v in rules.ATTACH_SAMPLERS.items():
                self.u(s, k, v, 'rule:attach_template')
            self.u(s, 'unk_160', Sym(L.ATTACH, base + 0x168), 'layout')
            for k, v in rules.ATTACH_SET[i].items():
                if k == 'target_mask_copy':
                    v = (1 << nc) - 1
                elif k == 'unk_168':                                      # 2 per target in 2-bit fields (r_mrt4: 0xaa for four targets), the second set adds the target mask at bit 24
                    v = (((1 << nc) - 1) << 24 if i == 1 else 0) | sum(2 << (2 * ti) for ti in range(nc))
                if k == 'unk_168' and pl.layers > 1:
                    v |= 0x10000                                              # rule layered_target (H): bit 16 of both sets' +0x168 word
                self.u(s, k, v, 'rule:attach_template')
            for ti in range(nc):
                clr = rules.attach_clear(c.format, pl.desc.targets.color[ti].clear)
                for j in range(4):
                    self.u(s, 'clear_colour[%d]' % (4 * ti + j), clr[j], 'rule:attach_clear_integer' if 'int' in c.format else 'rule:clear_colour')
            for k, v in rules.ATTACH_COMMON.items():
                if k.startswith('unk_1f0'):
                    continue
                self.u(s, k, ((1 << nc) - 1) if k == 'target_mask_word.target_mask' else v, 'rule:attach_template')
            for ti in range(nc):                                          # rule mrt_attachments: 1.0 at unk_1f0[6 * i] and [6 * i + 3] (one pair per target; r_mrt4)
                self.u(s, 'unk_1f0[%d]' % (6 * ti), 1.0, 'rule:mrt_attachments')
                self.u(s, 'unk_1f0[%d]' % (6 * ti + 3), 1.0, 'rule:mrt_attachments')
            tfw = formats.TILE_FORMAT_WORD[c.format]
            for ti in range(nc):
                self.u(s, 'tile_format[%d].tile_format' % ti, tfw & 0xff, 'rule:ta_clear_formats')
                self.u(s, 'tile_format[%d].tile_slot' % ti, 0x40 + ti * pl.fmt.bpp // 4, 'rule:mrt_attachments')
                if tfw >> 8:
                    self.u(s, 'tile_format[%d].unk_000_b8' % ti, tfw >> 8, 'rule:ta_clear_formats')
            if pl.fmt.bpp * nc >= 16:
                self.u(s, 'target_mask_word.size_class', rules.size_class(pl.fmt.bpp * nc), 'rule:ta_clear_formats')
            if pl.ms:
                self.u(s, 'target_mask_word.msaa_code', rules.msaa_target_mask(pl.samples) >> 4, 'rule:msaa_surface')
            sets.append(s)
            self.objs.append(desc.DescObject('AttachSet%d' % nc, L.ATTACH, base, 0x300, s, 'D1 set at +0x%x' % base))
        ss = {1: D.StoreSet1, 4: D.StoreSet4}[nc]()
        self.u(ss, 'write_list_va', Sym(L.ATTACH, self.store_off + 0x20), 'layout')
        for ti in range(nc):
            ws = ss.write_state[ti]
            for k, v in rules.write_state(f, pl.width, pl.height, compressed, pl.lossy, pl.layers).items():
                self.u(ws, k, v, 'rule:write_state')
            if nc > 1:
                self.u(ws, 'base', Sym('RT_COLOR%d' % ti, 0), 'layout')
                self.u(ws, 'tag', Sym('RT_COLOR%d' % ti, pl.data_bytes), 'layout')
            else:
                self.u(ws, 'base', rtsym, 'layout')
                if compressed:
                    self.u(ws, 'tag', tagsym, 'layout')
        ws = ss.write_state[0]
        if pl.ms:
            self.u(ws, 'type', 'Tex2DMS', 'rule:msaa_surface')
            self.u(ws, 'sample_code', pl.samples.bit_length() - 2 if pl.samples > 2 else 0, 'rule:msaa_surface')
        self.objs.append(desc.DescObject('StoreSet%d' % nc, L.ATTACH, self.store_off, 0x20 + 0x20 * nc, ss, 'D1 store set'))
        self.attach_tail = tail

    def _d0_and_d5(self):
        pl, lay, prov = self.plan, self.lay, self.prov
        # D0 draw descriptor
        d0 = D.D0Draw()
        self.d0 = d0
        self.d0_off = lay.reserve(L.DESC, 0x100, 1, key='D0 descriptor pool', rule='R first object of its pool')
        for k in ('l5_base_008', 'l5_base_00c', 'l5_base_018'):
            self.u(d0, k, Sym(L.CTXSW, 0), 'layout')
        sp = rules.sample_positions(pl.samples)
        for i, (x, y) in enumerate(sp):
            self.u(d0, 'sample_pos_f[%d]' % (2 * i), x / 16.0, 'rule:sample_positions')
            self.u(d0, 'sample_pos_f[%d]' % (2 * i + 1), y / 16.0, 'rule:sample_positions')
        ct = sorted([(it.offset, self.B.placed[local]) for local, it in self.items if it.kind == 'template' and it.tag == 'const_table' and it.offset < REGION_RECORD and it.offset != self._scene_block_offset()])
        if len(ct) != 2:
            raise NeedsRule('the donor holds %d constants-heap tables reached by D0 (expected 2)' % len(ct))
        self.u(d0, 'unk_038_b', Sym(*ct[0][1]), 'layout')
        self.u(d0, 'unk_030_a', Sym(*ct[1][1]), 'layout')
        if self.d.draws[0].base_instance:                       # D0 +0x8c = the base instance of the draws (rule base_instance, H: one scene)
            self.u(d0, 'unk_08c', self.d.draws[0].base_instance, 'rule:base_instance')
        self.vb = self._vertex_data()
        if self.vb and self.vb[0][0] is not None:
            self.u(d0, 'vertex_buffer_va', Sym(L.CONST_TABLE, self.vb[0][1]), 'layout')
        if len(self.vb) > 1 and self.vb[1][0] is not None and self.vb[1][0].resource is not None:       # buffer slot 1 at D0 +0xa8 (rule vertex_buffer_slots, H: r3_vattr16)
            self.u(d0, 'unk_0a8', Sym(L.CONST_TABLE, self.vb[1][1]), 'rule:vertex_buffer_slots')
        if self.inline_word is not None:                         # setVertexBytes of one 4-byte constant: the word sits in D0 at +0x90 and D0 points at itself (r2_geo_*; H)
            self.u(d0, 'unk_090', self.inline_word, 'rule:inline_vertex_constant')
            self.u(d0, 'vertex_buffer_va', Sym(L.DESC, self.d0_off + 0x90), 'layout')
        self.objs.append(desc.DescObject('D0Draw', L.DESC, self.d0_off, 0x100, d0, 'D0 descriptor pool'))
        # D5: default sampler
        self.bind_off = lay.reserve(L.BIND, 0xc00, 1, key='fragment data pool', rule='R first object of its pool')
        if pl.color is None:                                    # no fragment stage: the D5 pool exists (user +0x6c0 names it) and holds nothing (rule nocolour_attach)
            self.sampler_regions = []
            return
        smp = P.Sampler()
        for k, v in rules.DEFAULT_SAMPLER.items():
            self.u(smp, k, v, 'rule:attach_template')
        if pl.tex is not None:
            self._sampled_texture(smp)
            return
        if rules.writes_depth(pl) and len(pl.launches) == 1:      # rule depth_output (H, r_depth_out): the word at D5+0xb80 points into a block of the attachment pool
            dp = D.D5Pointer()
            self.u(dp, 'target_va', Sym(L.ATTACH, 0xbb0), 'rule:depth_output')
            self.objs.append(desc.DescObject('D5Pointer', L.BIND, 0xb80, 8, dp, 'D5 pointer word'))
            blk = D.DepthOutBlock()
            lay.fixed(L.ATTACH, 0xbb0, 0x90, key='depth output block', rule='H rule depth_output')
            self.objs.append(desc.DescObject('DepthOutBlock', L.ATTACH, 0xbb0, 0x90, blk, 'depth output block'))
            self.objs.append(desc.DescObject('Sampler', L.BIND, 0xba0, 8, smp, 'D5 default sampler'))
            self.sampler_regions = []
            return
        smp_off = 0xb80 + 0x20 * (len(pl.launches) - 1)               # H: 0xb80 / 0xba0 / 0xbc0 for 1 / 2 / 3 pipeline launches (r2_t0, r2_t_2pso_both, r2_t_2pso_aba)
        self.objs.append(desc.DescObject('Sampler', L.BIND, smp_off, 8, smp, 'D5 default sampler'))
        bc = self.d.draws[0].blend_constant
        if bc and any(bc):                                      # blend constant: four f32 right after the per-launch default samplers (r_bl_const, H)
            bco = D.BlendConstants()
            for nm, v in zip(('red', 'green', 'blue', 'alpha'), bc):
                self.u(bco, nm, v, 'rule:blend_constant')
            self.objs.append(desc.DescObject('BlendConstants', L.BIND, 0xb80 + 0x20 * len(pl.launches), 16, bco, 'D5 blend constants'))
        self.sampler_regions = [Region(L.BIND, 0xb80 + 0x20 * k, smp.pack(), [], 'default sampler of launch %d' % k, 'rule:attach_template') for k in range(len(pl.launches) - 1)]    # one per launch; the decoder types the last

    def _sampled_texture(self, default_smp):
        """D5 with one sampled texture (rule sampled_texture, H; 31 textured scenes): binding table at +0xb80 {texture array +0xba0, sampler array +0xbc0}, the texture state at +0xba0, the user sampler
        at +0xbc0 and the driver's default sampler at +0xbe0; the texture memory (data plane then tag plane) in the constants pool (rule texture_placement)"""
        pl, prov = self.plan, self.prov
        tex, smp = pl.tex, pl.smp
        data, tag, comp = texstate.texture_memory(tex)
        off = texstate.placement(tex, _inline_bytes(self.d, 'inline'))
        bt = D.D5BindTable()
        self.u(bt, 'tex_array_va', Sym(L.BIND, 0xba0), 'layout')
        self.u(bt, 'sampler_array_va', Sym(L.BIND, 0xbc0), 'layout')
        self.objs.append(desc.DescObject('D5BindTable', L.BIND, 0xb80, 16, bt, 'D5 binding table'))
        ts = D.TexStateRead()
        for k, v in texstate.state_spec(tex, len(data)).items():
            self.u(ts, k, v, 'rule:sampled_texture')
        self.u(ts, 'base', Sym(L.CONST_TABLE, off), 'layout')
        if comp:
            self.u(ts, 'tag', Sym(L.CONST_TABLE, off + len(data)), 'layout')
        self.objs.append(desc.DescObject('TexStateRead', L.BIND, 0xba0, 32, ts, 'D5 texture 0'))
        s0 = P.Sampler()
        for k, v in texstate.sampler_spec(smp).items():
            self.u(s0, k, v, 'rule:sampler_state')
        self.objs.append(desc.DescObject('Sampler', L.BIND, 0xbc0, 8, s0, 'D5 sampler 0'))
        self.objs.append(desc.DescObject('Sampler', L.BIND, 0xbe0, 8, default_smp, 'D5 sampler 1'))
        self.sampler_regions = []
        self.tex_region = Region(L.CONST_TABLE, off, data + tag, [], 'texture memory of %s' % tex.name, 'rule:texture_memory')

    def _vertex_data(self):
        """[(binding, offset in the constants heap, bytes)] of the buffers the draw binds: the first buffer at the start of the heap (rule const_inline), each rounded up to 0x100; the index
        buffer of an indexed draw follows the vertex buffers (r_idx16: 0x100 after a 192-byte vertex buffer).  self.index_off = its offset"""
        region = blobstore.buffer_regime(scenedesc.to_dict(self.d), self.policy) == 'region'
        out, off = [], (REGION_RECORD + REGION_TABLES if region else 0)
        res = {b.name: b for b in self.d.resources.buffers}
        self.index_off = None
        self.inline_word = None
        for b in self.plan.draw.bindings:
            if b.kind == 'buffer' and b.stage == 'vertex' and b.resource is None:        # a nil binding (r3_vbuf_multi slot 1): no memory, no pointer
                out.append((b, 0, b'', 0))
            elif b.kind == 'buffer' and b.stage == 'vertex':
                buf = res[b.resource]
                data = scenedesc.buffer_bytes(buf)
                out.append((b, off + (b.offset or 0), data, off))
                off = (off + len(data) + 0xff) & ~0xff
            elif b.kind == 'bytes':
                data = scenedesc.segment_bytes(b.data)
                if len(data) != 4 or b.stage != 'vertex':
                    raise NotSupported('inline bytes binding of %d bytes (only one 4-byte vertex constant is known)' % len(data))
                self.inline_word = struct.unpack('<I', data)[0]
            elif b.kind in ('texture', 'sampler'):
                continue
            else:
                raise NotSupported('%s binding' % b.kind)
        ix = self.plan.draw.index
        if ix is not None:
            data = scenedesc.buffer_bytes(res[ix.buffer])
            out.append((None, off, data, off))
            self.index_off = off + (ix.offset or 0)
            self.index_extent = len(data) - (ix.offset or 0)            # index buffer bytes after the index buffer address (rule indexed_draw: trailer of an indirect draw)
            off = (off + len(data) + 0xff) & ~0xff
        self.indirect_off = None
        ind = self.plan.draw.indirect
        if ind is not None:                                          # rule indirect_draw (H, r_indirect, r_indirect_idx): the argument buffer follows the vertex and index buffers, rounded to 0x100
            data = scenedesc.buffer_bytes(res[ind.buffer])
            out.append((None, off, data, off))
            self.indirect_off = off + (ind.offset or 0)
            off = (off + len(data) + 0xff) & ~0xff
        return out

    # -- the pipeline's fragment-shader record (words from the blob-store manifest)
    def _state_records(self):
        prov = self.prov
        self.fs_recs = {}
        for k, pipe in enumerate(self.bun.pipelines):
            fr = pipe.get('fragment_record')
            if fr is None:                                              # a pipeline without a fragment function (no FS record in the stream, no fragment ESL)
                continue
            fs = P.PppFs.unpack(struct.pack('<7I', *fr['words']))
            for f in P.PppFs.fields():                                  # every field of the pipeline's fragment record comes from the donor manifest: PipelineState of pipeline k
                if f['kind'] != 'address' and not f['name'].startswith(('zero', 'header')):
                    prov.put(fs, f['name'], 'blob:pipeline fragment_record')
                    self.B.carried.append(('pipeline%d.fs_esl' % k, 'PppFs.' + f['name'], getattr(fs, f['name']), 'the compiled fragment program (its record words in the control stream)'))
            if fr['has_cf_bindings']:                                   # the varying-binding record is a code record of the pipeline in the USC heap (placed like the other records of the donor)
                self.u(fs, 'cf_bindings', Sym(L.USC_HEAP, fr['cf_binding_va_low']), 'layout')
            self.fs_recs[k] = fs

    def _stream(self):
        pl, lay, prov, B = self.plan, self.lay, self.prov, self.B
        blocks = []
        off = [0]
        self.block_off = {}

        def add(kind, parts, record=None, name=None):
            b = _mkblock(kind, parts, record)
            if name:
                self.block_off[name] = off[0]
            off[0] += sum(type(x).SIZE for x in parts)
            blocks.append(b)
            return b

        def ppp(record, where, name, spec=None, tag='rule:ppp_records', fixed_off=None):
            cls = type(record)
            size = cls.SIZE
            if where == 'state':
                o = lay.reserve(L.STATE, size, 1, key=name, rule='R bump in stream order')
                sym = Sym(L.STATE, o)
            elif where == 'va0':
                o = fixed_off if fixed_off is not None else 0x1c0              # C: entry of pipeline 0 in the VA-0 table (+0x80 per further pipeline); the bytes belong to the table region
                sym = Sym(L.VA0, o)
                self.va0_records[o] = record
            elif where == 'ctxsw':
                o = 0x1e80
                lay.fixed(L.CTXSW, o, size, key=name, rule='C fixed offset in the context-switch pool')
                sym = Sym(L.CTXSW, o)
            else:
                o = lay.reserve(L.DRAWREC, size, 1, key=name, rule='R first object of its pool')
                sym = Sym(L.DRAWREC, o)
            pair = P.PppPair()
            self.u(pair, 'size_words', size // 4, 'rule:ppp_records')
            self.u(pair, 'record', sym, 'layout')
            return add('ppp', [pair], record, name)
        # 0..2: pass init and two zero full-state records (Q2, Q6)
        pi = mk(prov, P.PppPassInit, {}, 'rule:pass_init')
        ppp(pi, 'state', 'pass init 1')
        fs1 = mk(prov, P.PppFullState, {'header': 'First'}, 'rule:full_state')
        ppp(fs1, 'state', 'full state 1')
        fs2 = mk(prov, P.PppFullState, {}, 'rule:full_state')
        ppp(fs2, 'state', 'full state 2')
        self.va0_records = {}
        self.block_off_launch = {}
        launch_of = {}
        for k, i in enumerate(pl.launches):
            launch_of[i] = k
        for i, d in enumerate(pl.draws):
            if i in launch_of:
                k = launch_of[i]
                lp = copy.copy(pl)
                lp.draw = d
                lp.ds = pl.desc.depth_stencil_states[d.depth_stencil]
                lp.raster = pl.desc.raster_states[d.raster]
                lp.pipeline = [p for p in pl.desc.pipelines if p.name == d.pipeline][0]
                vl = self.bun.pipelines[k]['vertex_launch']
                self.block_off_launch[k] = {}
                # vertex launch
                vh = mk(prov, P.VdmStateHeader, {'vs_b1': True, 'vs_b2': True, 'vs_b3': True, 'vs_b5': True}, 'rule:vertex_launch')
                vsw = struct.pack('<6I', vl['flag_word'], vl['word2'], 0, vl['outputs_word'], vl['tail_word'], 0)
                vs = P.VdmVertexShader.unpack(vsw)
                for f in P.VdmVertexShader.fields():
                    if not f['name'].startswith('zero') and f['kind'] != 'address':
                        prov.put(vs, f['name'], 'blob:pipeline vertex_launch')
                        B.carried.append(('pipeline%d.vs_esl' % k, 'VdmVertexShader.' + f['name'], getattr(vs, f['name']), 'the compiled vertex program (its launch words in the control stream)'))
                self.u(vs, 'shader', Sym(L.ESL_V, self.vs_esl[k][2]), 'layout')
                self.block_off_launch[k]['vs_launch'] = off[0]
                add('vdm_state', [vh, vs], None, None)
                # varying counts (VA0 table record of the pipeline's slot)
                outputs = vl['outputs_word'] & 0xff
                nvary = outputs - 4 - (1 if d.primitive == 'points' else 0) - (1 if (rules.uses_viewport_array(lp) or rules.uses_layer_index(lp)) else 0)          # a point-size output is no varying (r_points: 9 outputs, smooth 4)
                kind = rules.interpolation(lp)
                if nvary and rules.writes_depth(lp):                     # rule depth_output (H, r_depth_out): one component of the five is flat
                    vspec = {kind: (nvary - 1, 'rule:depth_output'), 'flat': (1, 'rule:depth_output')}
                else:
                    vspec = {kind: (nvary, 'rule:interpolation')} if nvary else {}
                vc = mk(prov, P.PppVaryingCounts, vspec, 'rule:varying_counts')
                slot = self.va0_base + 0x80 * pl.pipelines.index(d.pipeline)
                ppp(vc, 'va0', 'varying counts', fixed_off=slot)
                # fragment shader record (a pipeline without a fragment function has none: rule nocolour_attach)
                if k in self.fs_recs:
                    fs = self.fs_recs[k]
                    cnt = rules.cf_binding_count(vc.smooth, vc.flat, vc.noperspective, lp)             # derived from the varyings (static analysis), no longer carried with the program
                    if (cnt > 0) != bool(fs.has_cf_bindings) and not self.bun.pipelines[k]['fragment_record']['has_cf_bindings'] == (cnt > 0):
                        raise NeedsRule('the pipeline %d has varyings that give %d cf bindings but the donor record says %s' % (k, cnt, self.bun.pipelines[k]['fragment_record']['has_cf_bindings']))
                    self.u(fs, 'cf_binding_count', cnt, 'rule:cf_bindings')
                    self.u(fs, 'has_cf_bindings', cnt > 0, 'rule:cf_bindings')
                    self.B.carried = [c_ for c_ in self.B.carried if not (c_[0] == 'pipeline%d.fs_esl' % k and c_[1] in ('PppFs.cf_binding_count', 'PppFs.has_cf_bindings'))]
                    self.u(fs, 'shader', Sym(L.ESL_F, self.fs_esl[k][2]), 'layout')
                    self.block_off_launch[k]['fs_record'] = off[0]
                    ppp(fs, 'state', 'fs record')
                if k == 0:
                    pi2 = mk(prov, P.PppPassInit, {}, 'rule:pass_init')
                    ppp(pi2, 'state', 'pass init 2')
                os_ = mk(prov, P.PppOs, {'vertex_outputs': (outputs, 'blob:pipeline vertex_launch'), 'output_select.varyings': (rules.output_select_varyings(outputs - (1 if (rules.uses_viewport_array(lp) or rules.uses_layer_index(lp)) else 0)) or rules.uses_barycentric(lp), 'rule:output_select_varyings'), 'output_select.barycentric': (rules.uses_barycentric(lp), 'rule:barycentric'),
                                         'output_select.point_size': (d.primitive == 'points', 'rule:primitive_class'), 'output_select.unk_19': ((1 if rules.uses_viewport_array(lp) else 3 if rules.uses_layer_index(lp) else 0), 'rule:viewport_array' if rules.uses_viewport_array(lp) else 'rule:layered_target')}, 'rule:ppp_records')
                ppp(os_, 'state', 'output select')
                # fragment control / faces
                fr = mk(prov, P.PppFr, rules.fragment_record(lp), 'rule:fragment_control')
                ppp(fr, 'state', 'fragment control')
                fr2 = mk(prov, P.PppFr2, rules.fragment_record2(lp), 'rule:fragment_control2')
                ppp(fr2, 'state', 'fragment control 2')
                if k == 0:
                    if rules.n_viewports(pl) > 1:
                        vpr = mk(prov, P.PppViewportArray2, rules.viewport_array_record(pl), 'rule:viewport_array')
                    else:
                        vpr = mk(prov, P.PppViewport, rules.viewport_record(pl), 'rule:viewport')
                    ppp(vpr, 'ctxsw', 'viewport')
                    r840 = mk(prov, P.PppRec00840002, {}, 'rule:ppp_records')
                    ppp(r840, 'state', 'record 0x00840002')
                    cull = mk(prov, P.PppCull, rules.cull_record(pl), 'rule:cull')
                    ppp(cull, 'state', 'cull')
                    # per-draw record: depth-bias entry 0 always selected, scissor entry when the clip rectangle is not tile-aligned (rule scissor_region_clip)
                    self.scissor = rules.scissor_entries(pl)
                    ipf_spec = {'depth_bias_valid': True, 'depth_bias_entry': Sym(L.DEPTHBIAS, 12 * pl.rasters.index(d.raster))}
                    self.sc_off = None
                    if self.scissor:
                        self.sc_off = 16
                        ipf_spec.update({'scissor_valid': True, 'scissor_entry': Sym(L.SCISSOR, 16)})
                    ipf = P.PppIpf()
                    for kk, v in ipf_spec.items():
                        self.u(ipf, kk, v, 'layout' if kk.endswith('entry') else 'rule:per_draw_record')
                    ppp(ipf, 'drawrec', 'per-draw record')
                    r400 = mk(prov, P.PppRec00000400, {}, 'rule:ppp_records')
                    ppp(r400, 'state', 'record 0x00000400')
            elif (d.raster, d.depth_stencil, d.stencil_ref) != (pl.draws[i - 1].raster, pl.draws[i - 1].depth_stencil, pl.draws[i - 1].stencil_ref):
                # a change of depth-stencil state between draws re-emits the fragment control records (r_dep_d32, r_depth_*); a change of raster state (depth bias) also pass init and the
                # per-draw record with the other depth-bias entry (r_depth_bias; H, one scene)
                lp = copy.copy(pl)
                lp.draw = d
                lp.ds = pl.desc.depth_stencil_states[d.depth_stencil]
                lp.raster = pl.desc.raster_states[d.raster]
                newrs = d.raster != pl.draws[i - 1].raster
                if newrs:
                    ppp(mk(prov, P.PppPassInit, {}, 'rule:pass_init'), 'state', 'pass init')
                fr = mk(prov, P.PppFr, rules.fragment_record(lp), 'rule:fragment_control')
                ppp(fr, 'state', 'fragment control')
                fr2 = mk(prov, P.PppFr2, rules.fragment_record2(lp), 'rule:fragment_control2')
                ppp(fr2, 'state', 'fragment control 2')
                if newrs:
                    ipf = P.PppIpf()
                    self.u(ipf, 'depth_bias_valid', True, 'rule:per_draw_record')
                    self.u(ipf, 'depth_bias_entry', Sym(L.DEPTHBIAS, 12 * pl.rasters.index(d.raster)), 'layout')
                    if self.scissor:
                        raise NotSupported('raster change between draws with a scissor entry')
                    ppp(ipf, 'drawrec', 'per-draw record')
            # draw
            ix = d.index if d.kind == 'draw_indexed' else None
            strip = d.primitive in ('line_strip', 'triangle_strip')
            ispec = {'primitive': (rules.PRIMITIVE_ENUM[d.primitive], 'rule:primitive_class'), 'has_count': True, 'has_instances': True, 'has_start': True}
            if ix is not None:
                rh = mk(prov, P.VdmStateHeader, {'restart_index': True}, 'rule:indexed_draw')
                ri = mk(prov, P.VdmRestartIndex, {'index': 0xffff if ix.type == 'u16' else 0xffffffff}, 'rule:indexed_draw')
                add('vdm_state', [rh, ri], None, None)
                ispec.update({'index_size': ('U16' if ix.type == 'u16' else 'U32', 'rule:indexed_draw'), 'has_index_trailer': True, 'has_index_buffer': True, 'restart_enable': strip})
            if d.indirect is not None:                                  # rule indirect_draw: no count / instances / start words, an indirect block with the argument buffer address
                ispec.pop('has_count'), ispec.pop('has_instances'), ispec.pop('has_start')
                ispec['has_indirect'] = (True, 'rule:indirect_draw')
            ih = mk(prov, P.IndexListHeader, ispec, 'rule:draw')
            parts = [ih]
            if ix is not None:
                ib = P.IndexBuffer()
                self.u(ib, 'lo', Sym(L.CONST_TABLE, self.index_off), 'layout')
                parts.append(ib)
            ie = mk(prov, P.IndexExtra, {'output_class': (rules.output_class(outputs), 'rule:output_class')}, 'rule:draw')
            if d.indirect is not None:
                ii_ = P.IndexIndirect()
                self.u(ii_, 'buffer', Sym(L.CONST_TABLE, self.indirect_off), 'layout')
                parts += [ii_, ie]
            else:
                ic = mk(prov, P.IndexCount, {'count': ix.count if ix is not None else d.vertex_count}, 'rule:draw')
                ii = mk(prov, P.IndexInstances, {'instances': d.instance_count}, 'rule:draw')
                ist = mk(prov, P.IndexStart, {'start': d.base_vertex if ix is not None else d.first_vertex}, 'rule:draw')
                parts += [ic, ii, ist, ie]
            if ix is not None:
                # trailer = index buffer size from the index buffer address, in words - 1 (DB render_state "indexed draw words": buffer size in words - 1).  Direct draw: count x size (the
                # address carries the first index; equal to the buffer bytes after the offset in every capture).  Indirect draw: the device fetches [first_index, first_index + count) from the
                # buffer start and the driver cannot know the count at encode time: the buffer bytes after the offset (a14-report.md: a count-sized extent left one triangle of set 302 inside)
                nbytes = self.index_extent if d.indirect is not None else ix.count * (2 if ix.type == 'u16' else 4)
                parts.append(mk(prov, P.IndexTrailer, {'buffer_words_m1': (nbytes + 3) // 4 - 1, 'unk_1': 1}, 'rule:indexed_draw'))
            add('index_list', parts)
        add('end', [P.Terminator()])
        stream_off = lay.reserve(L.STREAM, off[0], 1, key='control stream', rule='R first object of its pool')
        assert stream_off == 0
        self.stream = _mkstream(Sym(L.STREAM, stream_off), blocks)

    # -- submit header, user block, trailer
    def _submit(self):
        pl, lay, prov, B = self.plan, self.lay, self.prov, self.B
        hd, ub = U.SubmitHeader(), U.UserBlock()
        ctx = self.ctx
        n = (0 if pl.ms_only else pl.ncolor) + (1 if pl.zls is not None else 0) + (1 if pl.ms else 0)
        self.u(hd, 'cmd_size', 8 + 0xc0 + userblock.USER_SIZE + 16 + 24 * n, 'rule:submit_size')
        self.u(hd, 'trailer_bytes', 24 * n, 'rule:submit_size')
        for k, v in rules.SUBMIT_HEADER.items():
            self.u(hd, k, v, 'rule:pass_class')
        # user block: layout words
        u = self.u
        u(ub, 'stream_va', Sym(L.STREAM, 0), 'layout')
        u(ub, 'ctxsw_base_va', Sym(L.CTXSW, 0), 'layout')
        u(ub, 'ctxsw_second_va', Sym(L.CTXSW, 0xc0), 'layout')
        u(ub, 'ctxsw_state_va', Sym(L.CTXSW, 0x980), 'layout')
        u(ub, 'scissor_array_va', Sym(L.SCISSOR, 0), 'layout')
        u(ub, 'depth_bias_array_va', Sym(L.DEPTHBIAS, 0), 'layout')
        u(ub, 'd5_fragment_data_va', Sym(L.BIND, 0), 'layout')
        for k, v in rules.USER_DRAW_PASS.items():
            u(ub, k, v, 'rule:pass_class')
        vl0 = self.bun.pipelines[0]['vertex_launch']
        u(ub, 'tile_bg_program_flag', rules.tile_bg_program_flag(self.d, vl0['outputs_word'] & 0xff, P.VdmVertexShader.unpack(struct.pack('<6I', vl0['flag_word'], vl0['word2'], 0, vl0['outputs_word'], vl0['tail_word'], 0)).loads_via_buffer_6), 'rule:tile_bg_program_flag')
        u(ub, 'render_width', pl.width, 'rule:target_size')
        u(ub, 'render_height', pl.height, 'rule:target_size')
        u(ub, 'target_width', pl.width, 'rule:target_size')
        u(ub, 'target_height', pl.height, 'rule:target_size')
        u(ub, 'sample_count', pl.samples, 'rule:target_size')
        for k, v in rules.MSAA_USER.get(pl.samples, {}).items():
            u(ub, k, v, 'rule:msaa_pass')
        if pl.ms:
            u(ub, 'unk_57c', 1, 'rule:msaa_pass')
            u(ub, 'pass_flag_7d8_b1', 0 if pl.ms_only else 1, 'rule:msaa_store_only' if pl.ms_only else 'rule:msaa_pass')
        for i, (x, y) in enumerate(rules.sample_positions(pl.samples)):
            u(ub, 'sample_pos[%d].x' % i, x, 'rule:sample_positions')
            u(ub, 'sample_pos[%d].y' % i, y, 'rule:sample_positions')
        u(ub, 'tile_bytes_per_pixel', max(8, (pl.fmt.bpp * pl.ncolor) if pl.fmt is not None else 0), 'rule:tile_bytes_per_pixel')
        u(ub, 'pass_id', ctx.pass_id, 'ctx')
        u(ub, 'f247_flag', rules.f247_flag(self.d), 'rule:f247_flag')
        u(ub, 'load_store_flag_645', rules.flag_645(self.d), 'rule:flag_bytes_64x')
        u(ub, 'ta_kernel_clear_646', rules.flag_646(self.d), 'rule:flag_bytes_64x')
        u(ub, 'integer_colour_64d', rules.flag_64d(self.d), 'rule:flag_bytes_64x')
        u(ub, 'd16_64e', rules.flag_64e(self.d), 'rule:flag_bytes_64x')
        if pl.layers > 1:
            u(ub, 'layer_count', pl.layers, 'rule:layered_target')
        if pl.zls is not None:
            for k, v in rules.depth_user(pl).items():
                u(ub, k, v, 'rule:depth_attachment')
            zr, zo = pl.zrole, pl.zoff
            if pl.depth is not None:
                for k in ('depth_load_va', 'depth_store_va', 'depth_copy_va'):
                    u(ub, k, Sym(zr, zo), 'layout')
                for k in ('depth_load_tag_va', 'depth_store_tag_va', 'depth_copy_tag_va'):
                    u(ub, k, Sym(zr, zo + pl.depth_alloc[0]), 'layout')
            if pl.zls[2] is not None:
                for k in ('stencil_load_va', 'stencil_store_va', 'stencil_copy_va'):
                    u(ub, k, Sym(zr, zo + pl.zls[2]), 'layout')
                for k in ('stencil_load_tag_va', 'stencil_store_tag_va', 'stencil_copy_tag_va'):
                    u(ub, k, Sym(zr, zo + pl.zls[2] + pl.zls[3]), 'layout')
        # program pointers
        esl = {t: self.esl_place[v[0]] for t, v in self.esl_f.items() if t != 'fs_esl'}
        ptr = {}
        ptr['background_args_va'] = esl.get('background_args')
        ptr['partial_background_va'] = esl.get('partial_background') or esl.get('background_args')          # no separate partial background program (depth-only passes): the word names the background program (rule nocolour_attach, H)
        ptr['eot_a_va'] = esl.get('eot_a')
        ptr['eot_b_va'] = esl.get('eot_b') or esl.get('eot_a')
        ptr['partial_eot_a_va'] = esl.get('partial_eot_a') or esl.get('eot_a')
        ptr['partial_eot_b_va'] = esl.get('partial_eot_b') or esl.get('eot_b')              # a pass with one end-of-tile pair (the integer formats) names it in both words (rule attach_tail_format family, H)
        for k, v in ptr.items():
            if v is None:
                raise NeedsRule('no program for user word %s' % k)
            u(ub, k, Sym(*v), 'layout')
        self.user_ptr = ptr
        # vertex_buffer_va (+0x830): the 64-byte scene block of the constants heap
        sc = [(local, it) for local, it in self.items if it.role == 'CONST' and it.offset == self._scene_block_offset()]
        if len(sc) != 1:
            raise NeedsRule('%d scene constants blocks in the donor (expected 1: user +0x830)' % len(sc))
        u(ub, 'vertex_buffer_va', Sym(*B.placed[sc[0][0]]), 'layout')
        # program properties
        g = self.props.get
        names = lambda locs: progprops.item_names(self.bun, locs)
        for grp, (locs, fields) in progprops.GROUPS.items():
            vals = g(grp, names(locs))
            B.props_used[grp] = progprops.keyname(names(locs))
            B.props_values[grp] = dict(vals)
            for k in fields:
                u(ub, k, vals[k], 'props:' + grp)
                B.carried.append(('+'.join(n for n in names(locs) if n) and grp, 'UserBlock.' + k, vals[k], 'program property group %s (blobs/props.json, voters %s)' % (grp, len(self.props.voters(grp, names(locs))) if hasattr(self.props, 'voters') else '?')))
        if pl.color is None:                                     # rule nocolour_attach (H): no colour attachment -> background program words 0x40, ZLS flag bit 0 with a depth plane, pass flag 7d8 bit 2
            u(ub, 'background_program_word', 0x40, 'rule:nocolour_attach')
            u(ub, 'partial_background_word', 0x40, 'rule:nocolour_attach')
            u(ub, 'zls_no_colour_with_depth', pl.depth is not None, 'rule:nocolour_attach')
            u(ub, 'pass_flag_7d8_b2', 1, 'rule:nocolour_attach')
        # trailer
        th = U.TrailerHeader()
        self.u(th, 'count', n, 'rule:submit_size')
        entries = []
        slots = ctx.slot_ids or default_slots(ctx, n)
        zdata = pl.depth_alloc[0] if pl.depth is not None else pl.zls[3] if pl.zls is not None else 0
        targets = ([(pl.zrole, pl.zoff, zdata)] if pl.zls is not None else []) + ([(('RT_COLOR%d' % i) if pl.ncolor > 1 else pl.rt_role, pl.rt_off, pl.data_bytes) for i in reversed(range(pl.ncolor))] if (pl.color is not None and not pl.ms_only) else [])
        targets = [(r_, o_, (n_ // pl.layers if r_ == pl.rt_role and pl.layers > 1 else n_)) for (r_, o_, n_) in targets]       # the depth entry comes first (r2_t_depth0); MRT: last target first (r_mrt4)
        if pl.ms:
            targets.append((pl.ms_role, 0, pl.ms_data))                # the private multisample surface is the last trailer entry (r_ms4: resolve target, then the surface)
        total = sum(t_[2] for t_ in targets)
        for (role, roff, data), slot in zip(targets, slots):
            te = U.TrailerEntry()
            self.u(te, 'va', Sym(role, roff), 'layout')
            self.u(te, 'slot_id', slot, 'ctx')
            self.u(te, 'size_128b', data // 128, 'rule:trailer_entry')
            for k, v in rules.TRAILER_ENTRY.items():
                self.u(te, k, v, 'rule:trailer_entry')
            self.u(te, 'share_pct', (200 * data + total) // (2 * total) if len(targets) > 1 else 100, 'rule:trailer_entry')     # H: proportional to the plane size (r_dep_d16 33 / 67, r_dep_s8 20 / 80; equal planes 50 / 50)
            entries.append(te)
        self.sub = userblock.Submit(hd, ub, th, entries)

    def _objects_list(self):
        pl, B = self.plan, self.B
        objs = list(self.objs)
        # scissor array (entry 0 = the whole target, then the selected one), depth-bias array entry 0
        e0 = P.ScissorEntry()
        self.u(e0, 'max_x', pl.width, 'rule:scissor_array')
        self.u(e0, 'max_y', pl.height, 'rule:scissor_array')
        self.lay.reserve(L.SCISSOR, 16, 16, key='scissor entry 0', rule='R array entries in order')
        objs.append(desc.DescObject('ScissorEntry', L.SCISSOR, 0, 16, e0, 'array entry 0'))
        for i, sspec in enumerate(self.scissor or []):
            e1 = mk(self.prov, P.ScissorEntry, sspec, 'rule:scissor_from_viewport')
            self.lay.reserve(L.SCISSOR, 16, 16, key='scissor entry %d' % (i + 1), rule='R array entries in order')
            objs.append(desc.DescObject('ScissorEntry', L.SCISSOR, 16 * (i + 1), 16, e1, 'array entry %d' % (i + 1)))
        for k, rname in enumerate(pl.rasters):
            db = P.DepthBiasEntry()
            bias = self.d.raster_states[rname].depth_bias
            if pl.depth is not None and pl.depth.format == 'depth16_unorm':      # rule d16_depth_bias (H, r_dep_d16 / r3_d16_only): entry constant = one D16 step 1/65535 (f32) when no bias is set
                if bias is not None:
                    raise NotSupported('depth bias with a depth16 attachment', ['depth bias with depth16'])
                self.u(db, 'constant', struct.unpack('<f', struct.pack('<f', 1.0 / 65535.0))[0], 'rule:d16_pass')
            elif bias is not None:
                for nm in ('constant', 'slope', 'clamp'):
                    self.u(db, nm, getattr(bias, nm), 'rule:depth_bias')
            self.lay.reserve(L.DEPTHBIAS, 12, 4, key='depth bias entry %d' % k, rule='R array entries in order')
            objs.append(desc.DescObject('DepthBiasEntry', L.DEPTHBIAS, 12 * k, 12, db, 'array entry %d' % k))
        # order of the decoder: scissor, depth bias, attach sets, store set, D0, sampler
        order = {'ScissorEntry': 0, 'DepthBiasEntry': 1, 'AttachSet0': 2, 'AttachSet1': 2, 'AttachSet4': 2, 'CompactSetA': 2, 'CompactSetB': 2, 'StoreSet1': 3, 'StoreSet4': 3, 'D0Draw': 4, 'D5BindTable': 5, 'TexStateRead': 5, 'Sampler': 5, 'D5Pointer': 5, 'DepthOutBlock': 5, 'BlendConstants': 6}
        objs.sort(key=lambda o: (order[o.kind], o.offset))
        # blobs
        blobs = []
        for local, it in self.items:
            if it.family != 'esl':
                continue
            if it.tag == 'vs_esl':
                how = 'stream launch @0x%x' % self.block_off_launch[_pipe_index(local)]['vs_launch']
            elif it.tag == 'fs_esl':
                how = 'FS record @0x%x' % self.block_off_launch[_pipe_index(local)]['fs_record']
            else:
                how = None
                for f in USER_PROGRAM_FIELDS:
                    if self.user_ptr[f] == self.esl_place[local] and self._first(f, local):
                        how = 'user.' + f
                        break
                if how is None:
                    raise NeedsRule('no user word names the program %s' % local)
            blobs.append(self._blob(local, it, how))
        blobs.sort(key=lambda b: (b.role, b.offset))
        self._regions(B)
        stream = self.stream
        B.pass_ = decode.Pass(self.sub, stream, objs, blobs, self.d.name, 0, rolemap=None)
        self._check_param_sites()
        finish_regions(B)

    def _check_param_sites(self):
        for local, off, role, t in self.param_sites:
            if not any(o.role == role and o.offset <= t < o.offset + o.size for o in self.lay.objects):
                raise NeedsRule('a program site targets %s+0x%x where the layout has no object' % (role, t))

    def _first(self, f, local):
        """f is the first user word (in decode order) that points at the block"""
        for g in USER_PROGRAM_FIELDS:
            if self.user_ptr[g] == self.esl_place[local]:
                return g == f
        return False

    def _regions(self, B):
        out = []
        for local, it in self.items:
            if it.family == 'esl':
                continue
            role, off = B.placed[local]
            data = it.payload
            sites = [desc.Site(s.offset, s.kind, None, self._site_sym(local, s)) for s in it.sites]
            if it.family == 'va0':
                buf = bytearray(data)
                for h, n in it.holes:
                    buf[h:h + n] = bytes(n)
                for o, rec in sorted(self.va0_records.items()):             # the typed record is the bytes of its table entry (Q6: word 1 = varying components)
                    rb = rec.pack()
                    assert bytes(buf[o:o + len(rb)])[:4] == rb[:4] and not any(buf[o + 4:o + len(rb)]), 'VA-0 table entry does not hold the record header'
                    buf[o:o + len(rb)] = rb
                    self.B.fills.setdefault(local, []).append((o, len(rb), 'va0.entry_record'))
                data = bytes(buf)
            if self.plan.smp is not None and it.role == 'CONST' and it.offset == self._scene_block_offset() and blobstore.buffer_regime(scenedesc.to_dict(self.d), self.policy) == 'inline':
                buf = bytearray(data)                                      # rule sampler_record (H): the driver's sampler record at +0x40 of the scene block, inline regime only
                buf[0x40:0x48] = texstate.sampler_record(self.plan.smp)
                self.B.fills.setdefault(local, []).append((0x40, 8, 'sampler_record'))
                data = bytes(buf)
            out.append(Region(role, off, data, sites, 'item %s' % local))
        if self.region_table is not None:                    # donor's driver tables + our buffers in one record
            if len(self.region_table.payload) < REGION_TABLES:
                raise NeedsRule('constants-heap record at +0x2d00 is shorter than its table part')
            out.append(Region(L.CONST_TABLE, REGION_RECORD, self.region_table.payload[:REGION_TABLES], [], 'driver tables of the donor record at +0x2d00', 'blob'))
        for b, o, data, base in self.vb:
            out.append(Region(L.CONST_TABLE, base, data, [], 'buffer %s' % (b.resource if b is not None else 'index'), 'rule:const_region' if self.region_table is not None else 'rule:const_inline'))
        for (o, data, sites) in self.attach_tail:
            out.append(Region(L.ATTACH, o, data, [desc.Site(so, form, None, tgt if isinstance(tgt, Sym) else Sym(L.ATTACH, tgt)) for (so, form, tgt) in sites], 'attachment descriptor template', 'rule:attach_tail'))
        out += self.sampler_regions
        if getattr(self, 'tex_region', None) is not None:
            out.append(self.tex_region)
        B.regions = out

    # -- overrides
    def _apply_overrides(self):
        if not self.overrides:
            return
        objs = dict(iter_objects(self.B.pass_))
        for (path, dotted), v in sorted(self.overrides.items()):
            if path not in objs:
                raise NeedsRule('override of an object the builder did not make: %s' % path)
            setf(self.prov, objs[path], dotted, v, 'override')
            self.B.overrides_applied.append((path, dotted))


class OverlapError(L.LayoutError):
    pass


def _is_donor_item(r):
    return r.how.startswith(('item ', 'driver tables of the donor'))


def finish_regions(B):
    """the last step of every build (review B2 / A4): (1) the content the builder GENERATES from the description (buffers, texture memory, the sub-range target's tag plane, descriptors) wins over a donor item
    that was captured around it: a donor record that runs into generated bytes (the store joins adjacent runs of the constants heap: a table at CONST+0x2f00 up to the texture at +0x4f00) is clipped to the part
    before / after; (2) no two placed pieces of one pool may overlap at all (regions, typed objects, ESL blocks): an overlap raises OverlapError instead of being silent when the bytes happen to agree
    (own-capture donors) and wrong when they do not (another donor)"""
    gen = [(r.role, r.offset, r.offset + len(r.data)) for r in B.regions if not _is_donor_item(r)]
    out = []
    for r in B.regions:
        if not _is_donor_item(r):
            out.append(r)
            continue
        cuts = sorted((max(lo, r.offset), min(hi, r.offset + len(r.data))) for role, lo, hi in gen if role == r.role and lo < r.offset + len(r.data) and r.offset < hi)
        if not cuts:
            out.append(r)
            continue
        pos = 0
        pieces = []
        for lo, hi in cuts:
            if lo - r.offset > pos:
                pieces.append((pos, lo - r.offset))
            pos = max(pos, hi - r.offset)
        if pos < len(r.data):
            pieces.append((pos, len(r.data)))
        for a, b in pieces:
            sites = []
            for x in r.sites:
                if a <= x.offset and x.offset < b:
                    sites.append(desc.Site(x.offset - a, x.form, x.va, x.sym))
            nr = Region(r.role, r.offset + a, r.data[a:b], sites, r.how if (a, b) == (0, len(r.data)) else '%s (clipped to +0x%x..+0x%x)' % (r.how, a, b), r.tag)
            out.append(nr)
        B.clipped = getattr(B, 'clipped', []) + [(r.how, r.role, r.offset, len(r.data), pieces)]
    B.regions = out
    spans = [(r.role, r.offset, r.offset + len(r.data), 'region ' + r.how) for r in B.regions]
    spans += [(o.role, o.offset, o.offset + o.size, 'object ' + o.kind) for o in B.pass_.objects]
    spans += [(b.role, b.offset, b.offset + len(b.data), 'blob ' + b.how) for b in B.pass_.blobs]
    by = collections.defaultdict(list)
    for sp in spans:
        by[sp[0]].append(sp)
    for role, lst in by.items():
        lst.sort(key=lambda x: (x[1], x[2]))
        hi_end, hi_who = -1, None
        for sp in lst:
            if sp[1] < hi_end and not (sp[3].startswith('object ') and hi_who.startswith('object ')):          # typed objects may share bytes with each other (a sampler inside a set): the encoder checks them
                raise OverlapError('%s: %s [0x%x, 0x%x) overlaps %s' % (role, sp[3], sp[1], sp[2], hi_who))
            if sp[2] > hi_end:
                hi_end, hi_who = sp[2], sp[3]


def _inline_bytes(dd, policy=None):
    """bytes of the inline buffer data in the constants heap for a description: each bound buffer rounded up to 0x100 (rule const_inline, H); 0 when the driver put the vertex data in the
    constants-heap record at +0x2d00 instead (blobstore.buffer_regime)"""
    if blobstore.buffer_regime(scenedesc.to_dict(dd), policy) != 'inline':
        return 0
    n = 0
    res = {b.name: b for b in dd.resources.buffers}
    seen = set()
    for dr in dd.draws:
        for b in dr.bindings:
            if b.kind == 'buffer' and b.stage == 'vertex' and b.resource is not None and b.resource not in seen:
                seen.add(b.resource)
                n += (len(scenedesc.buffer_bytes(res[b.resource])) + 0xff) & ~0xff
    for dr in dd.draws:
        if dr.index is not None and dr.index.buffer not in seen:
            seen.add(dr.index.buffer)
            n += (len(scenedesc.buffer_bytes(res[dr.index.buffer])) + 0xff) & ~0xff
    for dr in dd.draws:
        if dr.indirect is not None and dr.indirect.buffer not in seen:
            seen.add(dr.indirect.buffer)
            n += (len(scenedesc.buffer_bytes(res[dr.indirect.buffer])) + 0xff) & ~0xff
    return n


def _pipe_index(local):
    """pipeline (launch) index of a donor item name 'pipeline<k>.fs_esl'"""
    return int(local.split('.')[0][len('pipeline'):])


def _mkstream(sym, blocks):
    try:
        from . import stream
    except ImportError:
        import stream
    return stream.PassStream(sym, blocks)


def _mkblock(kind, parts, record):
    try:
        from . import stream
    except ImportError:
        import stream
    return stream.Block(kind, parts, record)


def build(d, store, layout=None, props=None, overrides=None, ctx=None, exclude=(), policy=None, join=None, context=None, depth_free=False, bundle=None):
    """join = {launch index: scene name}: take the pipeline launch's items from that scene (compose.py; the scene must have a launch with the description's instance key).
    context = scene name: the context donor is that scene (compose.check_context) although its pipelines differ from the description's (M4b)"""
    if props is None:
        props = progprops.Props()
    if d.setup and all(x.kind == 'prefill_pass' for x in d.setup) and d.targets.color and not d.targets.depth and not d.targets.stencil:          # a pass after an earlier render pass (M3e): the earlier pass's pools are written over, prefill.py
        try:
            from . import prefill
        except ImportError:
            import prefill
        return prefill.build(d, store, layout, props, overrides, ctx or DEFAULT_CTX, exclude, policy)
    if len(d.draws) == 0 and not d.setup and d.targets.color and d.targets.color[0].width * d.targets.color[0].height == 1:          # a 1x1 target is not compressed: no TA clear, the background programs run (M3e): buildbg.py
        try:
            from . import buildbg
        except ImportError:
            import buildbg
        return buildbg.build(d, store, layout, props, overrides, ctx or DEFAULT_CTX, exclude, policy)
    if len(d.draws) == 0:                                      # clears run as TA kernels (reference 5.8): buildclear.py
        try:
            from . import buildclear
        except ImportError:
            import buildclear
        return buildclear.ClearBuilder(d, store, layout, props, overrides, ctx or DEFAULT_CTX, exclude, policy).run()
    b = _Builder(d, store, layout, props, overrides, ctx or DEFAULT_CTX, exclude, policy)
    b.join = join
    b.context = context
    b.bundle = bundle
    b.depth_free = depth_free
    return b.run()


def build_pass(d, store, layout=None, props=None, overrides=None, ctx=None, exclude=(), policy=None):
    return build(d, store, layout, props, overrides, ctx, exclude, policy).pass_
