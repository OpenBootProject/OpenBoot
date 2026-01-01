#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen batch sz: the target-size ladder for the hardware run (REQUEST-FROM-HW.md, 2026-11-21).

Every set is the scene r2_t0 (one triangle, shaders vs_min / fs_min, RGBA8, one colour target, clear + one draw) at another target size, or with the raster state of the captured 256x256
scene r2_t_scis48, or with a draw of zero primitives.  The builder is the one that reproduces the captured passes (zero overrides); this module adds

  * the set list (`SPECS`, `run_order`, `expected_id`) and the description of each set (`description`);
  * the rule table of every size-derived value (`RULES`): status `derived` (a rule tested against captures of at least three sizes), `variant` (a rule of a captured one-change pair) or
    `code` (read from the driver code in an answer of the analysis, no capture decides it; marked in the set text), `not derived` (no capture decides it: marked in the set text and the hand-over, the open-questions list Q17);
  * the machine-generated difference of each set to gen_t0 (`make` -> rows; `diff_tsv`); a difference no rule names raises `Unclassified` and the set is not written;
  * the expected pixels by the reference rasteriser (counts per colour class, `.rgba`, `.mask`), the checks of fix pass 1 (dangling pointers, overlap, shifted round trip, blobs of the donor
    unchanged) and the files (`write_set`), `sets.patch` (`patch_text`) and the hand-over (`handover_text`).

    python3 -m tools.agxgen.sz --out ./scratch/agxgen/sz
"""
import argparse
import collections
import difflib
import json
import os
import re
import struct
import sys

try:
    from . import blobstore, build as B, container as C, decode as DEC, formats, layout as L, pack, reach as RCH, scenecache, scenedesc, shifted as SH
    from .m4 import checks as M4CHECKS, mutate, probe, run as M4RUN
    from .refrast import render
except ImportError:                                   # run as a script from tools/agxgen
    import blobstore, build as B, container as C, decode as DEC, formats, layout as L, pack, reach as RCH, scenecache, scenedesc, shifted as SH
    from m4 import checks as M4CHECKS, mutate, probe, run as M4RUN
    from refrast import render

HERE = os.path.dirname(os.path.abspath(__file__))
SCENES = os.path.join(HERE, 'scenes')
BASE_SCENE = 'r2_t0'
FIRST_ID = 146                                        # after gen_t0_cc2 = 145 (a development stream 0a2396fc)
EXP_LIMIT = 0x50000                                   # the monitor loads at most this many bytes of .exp (pack.write_set)
GPU_GEN_SOURCE = '<repo>/openboot/src/agx_rplfile.c'
CARRIED_WORDS = ('uma3d_min_pool', 'uma3d_ideal_pool', 'uma3d_word2', 'uma3d_self_reserve', 'ta_uma_min_pool', 'ta_uma_ideal_pool', 'ta_uma_word2', 'ta_uma_self_reserve', 'pipeline_class_838')


class Unclassified(ValueError):
    """a field differs from gen_t0 and no rule of RULES names it: the set is not written (no guessing)"""


# ---------------------------------------------------------------- the set list
class Spec(object):
    def __init__(self, w, h, variant='', why='', skip=None):
        self.w, self.h, self.variant, self.why, self.skip = w, h, variant, why, skip
        self.name = 'gen_sz_%dx%d%s' % (w, h, '_' + variant if variant else '')
        self.scene = 'sz_%dx%d%s' % (w, h, '_' + variant if variant else '')


def _spec(w, h, variant='', why=''):
    d, t, a = formats.rt_layout('rgba8_unorm', w, h)
    skip = None
    if d + t > EXP_LIMIT:
        skip = ('the expectation (.exp = data plane %#x + tag plane %#x = %#x bytes) exceeds the monitor limit 0x50000 (pack.write_set refuses it, as for every earlier batch); '
                'there is no way to give the monitor a byte or pixel expectation for it' % (d, t, d + t))
    return Spec(w, h, variant, why, skip)


def _specs():
    out = collections.OrderedDict()
    for s in (64, 96, 128, 160, 192, 224, 256):
        sp = _spec(s, s, '', 'square %dx%d' % (s, s) + (' (control = gen_t0)' if s == 64 else ''))
        out[sp.name] = sp
    for w, h in ((256, 64), (64, 256), (128, 64), (64, 128), (512, 64), (248, 248), (255, 255), (257, 257)):
        sp = _spec(w, h, '', 'non-square / off-grid %dx%d' % (w, h))
        out[sp.name] = sp
    for v, why in (('tl64', 'triangle confined to the top-left 64x64: viewport 64x64 at the origin, no scissor'),
                   ('tl64scis', 'viewport 64x64 at the origin and scissor 64x64 at the origin (tile-aligned: the region clip alone does it, as r2_t_scis64)'),
                   ('draw0', 'clear + one draw of vertex count 0 (zero primitives)'),
                   ('scis48', 'viewport of the full target, scissor 48x48 at the origin (the raster state of g12_scis48)')):
        sp = _spec(256, 256, v, why)
        out[sp.name] = sp
    sp = _spec(128, 128, 'scis48', 'viewport of the full target, scissor 48x48 at the origin (the raster state of g12_scis48) on 128x128')
    out[sp.name] = sp
    return out


SPECS = _specs()

# run order: the hardware run's (64, 128, 256), then the interval 128..256 bisected (192, 96, 160, 224), the odd shapes, then the 256x256 variants
_ORDER = ['gen_sz_64x64', 'gen_sz_128x128', 'gen_sz_256x256', 'gen_sz_192x192', 'gen_sz_96x96', 'gen_sz_160x160', 'gen_sz_224x224',
          'gen_sz_128x64', 'gen_sz_64x128', 'gen_sz_256x64', 'gen_sz_64x256', 'gen_sz_512x64', 'gen_sz_248x248', 'gen_sz_255x255',
          'gen_sz_256x256_draw0', 'gen_sz_256x256_tl64scis', 'gen_sz_256x256_tl64', 'gen_sz_128x128_scis48', 'gen_sz_256x256_scis48']


def run_order():
    ro = [n for n in _ORDER if SPECS[n].skip is None]
    assert sorted(ro) == sorted(n for n, s in SPECS.items() if s.skip is None), 'run order and set list differ'
    return ro


def expected_id(name):
    return FIRST_ID + run_order().index(name)


def scene_size(name):
    d = json.load(open(os.path.join(SCENES, name + '.json')))
    return d['targets']['width'], d['targets']['height']


def description(spec):
    """the scene description of one set: r2_t0 with the size / raster state / draw changed"""
    d = probe.scene_dict(BASE_SCENE)
    d['name'] = spec.scene
    if (spec.w, spec.h) != (64, 64):
        mutate.set_size(spec.w, spec.h)(d)
    rs = d['raster_states']['rs0']
    if spec.variant == 'tl64':
        rs['viewports'][0].update(x=0.0, y=0.0, w=64.0, h=64.0)
    elif spec.variant == 'tl64scis':
        rs['viewports'][0].update(x=0.0, y=0.0, w=64.0, h=64.0)
        rs['scissors'] = [{'x': 0, 'y': 0, 'w': 64, 'h': 64}]
    elif spec.variant == 'scis48':
        rs['scissors'] = [{'x': 0, 'y': 0, 'w': 48, 'h': 48}]
    elif spec.variant == 'draw0':
        d['draws'][0]['vertex_count'] = 0
    elif spec.variant:
        raise ValueError(spec.variant)
    d['provenance'] = dict(d['provenance'], source_file='tools/agxgen/sz.py', source_line=0, table='agxgen batch sz (target-size ladder), base scene r2_t0', why=spec.why,
                           captured_pass='none: no capture has this pass; the description has never been run on a GPU')
    return d


# ---------------------------------------------------------------- the rules of the size-derived values
class Rule(object):
    def __init__(self, id, status, text, evidence, source):
        self.id, self.status, self.text, self.evidence, self.source = id, status, text, tuple(evidence), source


_DRAW = ('r2_t0', 'r_tri50', 'r2_t_scis256', 'r2_geo_1k', 'r2_geo_partial')                      # draw passes of 64x64, 50x37, 256x256, 2048x2048, 4096x4096
_CLEAR = ('r2_clrsz_65x65', 'r2_clrsz_100x100', 'r2_clrsz_255x255', 'r2_clrsz_256x256', 'r2_clrsz_257x257', 'r2_clrsz_1000x600', 'r2_clrsz_1920x1080', 'r2_clrsz_3840x2160')
_RULES = [
    Rule('target_size', 'derived', 'render_width / render_height / target_width / target_height of the user block = the target extent', _DRAW, 'rules.py target_size (P, Q9: 271 of 271 scenes)'),
    Rule('trailer_size', 'derived', 'trailer entry size_128b = data plane bytes / 128; data plane = fbc.Layout(w, h, 4 B/px).data = (tiles of 64x64, counts rounded up per axis) x 0x4000', _DRAW + _CLEAR,
         'formats.rt_layout, rules.py trailer_entry; clear scenes 65x65 .. 3840x2160 incl. 2x2, 4x4, 5x5, 16x10, 30x17, 60x34 tiles'),
    Rule('region_clip', 'derived', 'PppViewport region_clip.max_x / max_y = (extent - 1) // 32 over the clip rectangle (viewport, scissor and render area intersected); min = x0 // 32', _DRAW, 'rules.region_clip (P: hardware fact, census in tests/test_m5a_rules.py); r2_t_scis16..256, r_tri50, r2_geo_*'),
    Rule('viewport', 'derived', 'viewport translate = x + w/2, scale = w/2 (y: translate = y + h/2, scale = -h/2) with the viewport = the whole target', _DRAW, 'rules.viewport_record (P, reference 5.5)'),
    Rule('scissor_entry0', 'derived', 'scissor array entry 0 = the render area (min 0, max = extent)', _DRAW, 'build.py (every captured draw pass)'),
    Rule('attach_size', 'derived', 'attachment / store descriptor width_m1 = w - 1, height_m1 = h - 1', _DRAW + _CLEAR, 'rules.py tex_state (P)'),
    Rule('attach_tag', 'derived', 'attachment / store descriptor tag pointer = render target + data plane bytes (the tag plane follows the data plane)', _DRAW + _CLEAR, 'formats.rt_layout; the captured descriptors of every size above'),
    Rule('rt_alloc', 'derived', 'render target allocation = (data plane + tag plane) rounded up to 0x4000; tag plane = fbc.Layout.meta (one 8-byte record per 16x16 pair on a power-of-two grid, rounded up to 128)', _DRAW + _CLEAR,
         'formats.rt_layout, every captured allocation; the tag plane of NON-SQUARE power-of-two grids is in the not-derived list'),
    Rule('pool_va', 'derived', 'pool VAs: next = align_up(end + 0x4000, 0x8000) in the order of layout.Layout.addr_map (every pool after the render target moves with its size)', ('r2_t0', 'r2_t_scis256', 'r2_geo_1k'),
         'layout.next_va, hardware fact (4431 of 4471 neighbouring allocations of corpus 3)'),
    Rule('scissor_region', 'variant', 'scissor 48x48 at the origin: scissor_enable, scissor array entry 1 (min 0, max 48), region clip tiles 0..1 (clip rectangle in 32-pixel tiles)', ('r2_t_scis48', 'r2_t_scissor'),
         'rules.scissor_region_clip (H); captured r2_t_scis48 (256x256, the same raster state) and r2_t_scissor (64x64)'),
    Rule('scissor_aligned', 'variant', 'scissor 64x64 at the origin is tile-aligned: region clip tiles 0..1, no scissor entry, scissor_enable off', ('r2_t_scis64',), 'rules.tile_aligned; captured r2_t_scis64 (256x256)'),
    Rule('index_count', 'variant', 'a draw of vertex count 0: the index-count word is 0, nothing else of the pass changes', ('r2_t_draw0',), 'captured r2_t_draw0 against r2_t0 (one field)'),
    Rule('region_clip_viewport', 'code', 'region clip of a pass whose viewport is smaller than the render area and has no scissor: the 32-pixel tile range of the viewport rectangle (viewport intersected with the scissor, default the render area, and the render area): max 1 for a 64x64 viewport',
         ('r2_t_vp', 'r2_t_draw0'), 'answer Q17 item 1, hardware fact (driver code ClipRectContextGen3::updateClipRegions); NO capture of a viewport that narrows the tile range (r2_t_vp / r2_t_draw0 give the same two tiles either way): superseded the earlier reading "whole render area" (set gen_sz_256x256_tl64 -> _r2)'),
]
RULES = collections.OrderedDict((r.id, r) for r in _RULES)

_SIZE_USER = ('render_width', 'render_height', 'target_width', 'target_height')


def classify_size_leaf(path, field):
    """rule id of a typed leaf (leaf_diff path scheme) that is size-derived in a plain draw / clear pass at full target size, else None"""
    if path == 'submit.user' and field in _SIZE_USER:
        return 'target_size'
    if path.startswith('submit.entry[') and field == 'size_128b':
        return 'trailer_size'
    if re.match(r'stream\[\d+\]\.record$', path):
        if re.match(r'region_clip\.(min|max)_[xy]$', field):
            return 'region_clip'
        if re.match(r'viewport\.(translate|scale)_[xy]$', field):
            return 'viewport'
    if path.startswith('obj:ScissorEntry array entry 0') and field in ('max_x', 'max_y'):
        return 'scissor_entry0'
    if path.startswith('obj:D1 set at') or path == 'obj:D1 store set':
        m = re.match(r'(tex|write_state)\[0\]\.(width_m1|height_m1|tag)$', field)
        if m:
            return 'attach_tag' if m.group(2) == 'tag' else 'attach_size'
    return None


def size_leaves(p):
    """[(path, field)] of every size-derived leaf of a decoded / built pass"""
    out = []
    for path, obj in B.iter_objects(p):
        for nm, owner, fname, idx, v in B.iter_leaves(obj):
            if classify_size_leaf(path, nm) is not None:
                out.append((path, nm))
    return out


def _is_scissor_field(path, field):
    return (path.startswith('obj:ScissorEntry array entry 1')
            or (re.match(r'stream\[\d+\]\.record$', path) and field in ('fragment_control.scissor_enable', 'scissor_valid', 'scissor_entry'))
            or (re.match(r'stream\[\d+\]\.record$', path) and field.startswith('region_clip')))


def classify_rows(rows, spec):
    """fill rule / status / source of every row; raises Unclassified for a row no rule names"""
    for r in rows:
        k, path, field = r['kind'], r.get('path', ''), r['field']
        rid = None
        if k == 'typed':
            rid = classify_size_leaf(path, field)
            if spec.variant in ('scis48', 'tl64scis') and _is_scissor_field(path, field):
                rid = 'scissor_region' if spec.variant == 'scis48' else 'scissor_aligned'
            elif spec.variant == 'tl64' and rid == 'region_clip':
                rid = 'region_clip_viewport'
            elif spec.variant == 'draw0' and re.match(r'stream\[\d+\]\.part\[\d+\]$', path) and field == 'count':
                rid = 'index_count'
        elif k == 'segment':
            if field == 'size' and r['obj'].startswith('pool RT_COLOR0'):
                rid = 'rt_alloc'
            elif field == 'va':
                rid = 'pool_va'
        elif k == 'pointer':
            rid = 'pool_va' if r.get('moved') else None
        if rid is None:
            raise Unclassified('%s: %s %s %s (%s -> %s) has no rule' % (spec.name, k, r['obj'], field, r['a'], r['b']))
        rule = RULES[rid]
        r['rule'] = rid
        r['status'] = rule.status
        r['source'] = ('NOT DERIVED: ' + rule.source) if rule.status == 'not derived' else ('rule %s: %s' % (rid, rule.source)) if rule.status == 'derived' else \
            ('rule %s (driver code, no capture decides it): %s' % (rid, rule.source)) if rule.status == 'code' else 'rule %s (variant of a captured pair): %s' % (rid, rule.source)
    return rows


# ---------------------------------------------------------------- building a set
def _field_off(obj, dotted):
    """byte offset of a leaf inside its generated struct ('+0x..', plus ' bit n' when the field does not start on a byte boundary), '' when unknown"""
    try:
        bits, x = 0, obj
        for part in dotted.split('.'):
            m = re.match(r'(\w+)(?:\[(\d+)\])?$', part)
            f = [q for q in type(x).fields() if q['name'] == m.group(1)][0]
            bits += f['start']
            x = getattr(x, f['name'])
            if m.group(2) is not None:
                i = int(m.group(2))
                bits += i * (f['stride'] or f['size'])
                x = x[i]
        return '+0x%x' % (bits // 8) + (' bit %d' % (bits % 8) if bits % 8 else '')
    except Exception:
        return ''


def _obj_info(built):
    """{leaf_diff path: (printed object name, location)} for the built pass"""
    p = built.pass_
    out = {'submit.header': ('submit.header', 'command buffer +0x0'), 'submit.user': ('submit.user', 'user block'), 'submit.trailer_header': ('submit.trailer_header', 'trailer')}
    for i, e in enumerate(p.submit.entries):
        out['submit.entry[%d]' % i] = ('submit.entry[%d]' % i, 'trailer entry %d' % i)
    off = 0
    am = built.addr_map()
    for i, b in enumerate(p.stream.blocks):
        loc = 'STREAM+0x%x' % off
        for j, x in enumerate(b.parts):
            out['stream[%d].part[%d]' % (i, j)] = ('stream[%d].%s' % (i, type(x).__name__), loc)
        if b.record is not None:
            ref = getattr(b.header, 'record', None)
            out['stream[%d].record' % i] = ('stream[%d].%s' % (i, type(b.record).__name__), ('%s+0x%x' % (ref.role, ref.offset)) if hasattr(ref, 'role') else loc)
        off += len(b.pack_ex(am)[0])
    for o in p.objects:
        out['obj:%s' % B._obj_id(o)] = ('%s %s' % (o.kind, o.how), '%s+0x%x' % (o.role, o.offset))
    return out


def _seg_map(pk):
    return {role: (pk.container.segments[i].gpu, pk.container.segments[i].size) for i, role in enumerate(pk.segroles)}


def _rows(spec, built, pk, pi, base, base_pk, base_pi):
    rows = []
    info = _obj_info(built)
    objs = {path: obj for path, obj in B.iter_objects(built.pass_)}
    for path, field, a, b in B.leaf_diff(built.pass_, base.pass_):
        name, where = info.get(path, (path, ''))
        rows.append(dict(kind='typed', path=path, obj=name, at=where, field=field, off=_field_off(objs[path], field) if path in objs and field != '<object>' else '',
                         a=DEC.fmt_value(b), b=DEC.fmt_value(a)))
    sm, bm = _seg_map(pk), _seg_map(base_pk)
    moved = set()
    for role in pk.segroles:
        if role not in bm:
            raise Unclassified('%s: pool %s does not exist in gen_t0' % (spec.name, role))
        for fld, i in (('va', 0), ('size', 1)):
            if sm[role][i] != bm[role][i]:
                rows.append(dict(kind='segment', path='', obj='pool %s' % role, at='pool %s' % role, field=fld, off='', a='0x%x' % bm[role][i], b='0x%x' % sm[role][i]))
                if fld == 'va':
                    moved.add(role)
    bs = {(s.where, s.offset, s.field): s for s in base_pi.sites}
    for s in pi.sites:
        o = bs.get((s.where, s.offset, s.field))
        if o is not None and o.va != s.va and s.sym is not None and s.sym.role in moved:
            rows.append(dict(kind='pointer', path='', obj='pointer in %s' % ('the command buffer' if s.where == 'command' else s.where), at='%s+0x%x' % (s.where, s.offset), field=str(s.field), off='',
                             a='0x%x' % o.va, b='0x%x' % s.va, moved=True))
    return classify_rows(rows, spec)


def _counts(img, rgba):
    """expected pixels: classes, background (exact pixels equal to the top-left pixel, outside the triangle), triangle (other exact pixels), edge pixels; colour tallies"""
    m = img.mask_bytes()
    n = img.width * img.height
    bg = rgba[0:4]
    cols = collections.Counter()
    edge_cols = collections.Counter()
    bgn = tri = edge = 0
    for i in range(n):
        px = rgba[4 * i:4 * i + 4]
        if m[i] == 0:
            cols[px.hex()] += 1
            if px == bg:
                bgn += 1
            else:
                tri += 1
        else:
            edge += 1
            edge_cols[px.hex()] += 1
    return dict(classes=img.counts(), background=bgn, triangle=tri, edge=edge, background_colour=bg.hex(), colours=dict(cols), edge_colours=dict(edge_cols),
                background_all=bgn + edge_cols.get(bg.hex(), 0), triangle_all=tri + sum(v for k, v in edge_cols.items() if k != bg.hex()))


class Result(object):
    pass


_BASE = {}


def _store_default():
    return probe.store()


def _build(spec, store):
    d = description(spec)
    return d, probe.build_dict(d, store, exclude=M4CHECKS.exclude_nongenerated())


def make(spec, store=None, write_exp_from_capture=True):
    """build one set: description, built pass, expected image, the checks, the difference rows to gen_t0 (nothing is written).  Result fields: spec desc built pk pi imgs post exp_bytes rows not_derived
    dangling shifted_ok blob_diffs counts notes"""
    store = store or _store_default()
    key = id(store)
    if key not in _BASE:
        d0, b0 = _build(SPECS['gen_sz_64x64'], store)
        pk0 = pack.make_container(b0, 'gen_t0')
        _BASE[key] = (b0, pk0, pk0.pools)
    b0, pk0, pi0 = _BASE[key]
    r = Result()
    r.spec = spec
    r.desc, r.built = _build(spec, store)
    built = r.built
    r.pk = pack.make_container(built, spec.name)
    r.pi = r.pk.pools
    r.imgs = render(scenedesc.from_dict(r.desc))
    control = (spec.w, spec.h, spec.variant) == (64, 64, '')
    if control and write_exp_from_capture:                  # the control is gen_t0 itself: its expectation is the capture's after-pass dump (compressed records of the real GPU)
        r.post = pack.post_image(os.path.join(scenecache.ROOTS['3'], BASE_SCENE), built)
        r.exp_from = 'the after-pass dump of the capture r2_t0 (macOS, hardware-compressed records): identical to ./scratch/agxgen/m2/gen_t0.exp'
    else:
        r.post = M4RUN.post_images(built, r.imgs)
        r.exp_from = 'the reference rasteriser, encoded by our framebuffer codec (fbc.py: solid / raw records)'
    r.exp_bytes = pack.make_expected(built, r.post, r.pk.addr_map).to_bytes()
    rt = built.rt
    r.rgba = M4RUN.rgba_view(rt['format'], r.imgs['color0'].to_bytes(), spec.w, spec.h)
    r.counts = _counts(r.imgs['color0'], r.rgba)
    if r.counts['classes']['approx'] or r.counts['classes']['undef']:
        raise Unclassified('%s: approx / undefined pixels in the expectation' % spec.name)
    r.rows = _rows(spec, built, r.pk, r.pi, b0, pk0, pi0)
    r.not_derived = sorted({'%s (%s): %s' % (x['obj'], x['field'], RULES[x['rule']].text) for x in r.rows if x['status'] == 'not derived'})
    if (spec.w != spec.h) and spec.variant == '':
        r.not_derived.append('tag plane of a non-square power-of-two metadata grid (%d x %d 16-pixel units): size %#x and record order taken from fbc.Layout (the Mesa rule); no captured target has unequal PADDED grid '
                             'dimensions (Q17; answer item 2 is H: the non-pow2 captures r2_clrsz_1000x600 / 1920x1080 / 3840x2160 follow the padded square grid, test_m5a_rules); the allocation does not depend on it (checked in tests), only the tag bytes of the .exp do' % (_grid(spec.w), _grid(spec.h), formats.rt_layout('rgba8_unorm', spec.w, spec.h)[1]))
    # checks of fix pass 1
    R = RCH.built_reach(built, r.pi)
    R0 = RCH.built_reach(b0, pi0)
    r.dangling = RCH.new_dangling(R, R0) + RCH.container_dangling(r.pk.container, pk0.container, RCH.runtime_ranges(built))
    img, p2, amap = SH.built_roundtrip(built)
    r.shifted_ok = not DEC.diff_pass(SH.masked(built.pass_), SH.masked(p2), ignore=())
    r.blob_diffs = [str(x) for x in DEC.diff_pass(built.pass_, b0.pass_, normalize_blobs=True, ignore=()) if x.path.startswith('blob.')]
    r.donor = built.donor
    return r


def _grid(n):
    return (1 << (max(n, 16) - 1).bit_length()) // 16


# ---------------------------------------------------------------- files
def _notes(r):
    sp = r.spec
    c = r.counts
    L_ = ['agxgen batch sz (target-size ladder): %s' % sp.why,
          'NO CAPTURE has this pass (base scene r2_t0 at %dx%d%s). Expectation: %s' % (sp.w, sp.h, (', variant ' + sp.variant) if sp.variant else '', r.exp_from),
          'expected pixels (reference rasteriser, classes exact / edge / approx / undef): %d / %d / %d / %d; background (exact, colour %s) %d, triangle (exact) %d (%s), edge pixels %d '
          '(the rasteriser puts %d of them at the background colour and %d at the triangle colour: background %d, triangle %d over all pixels)'
          % (c['classes']['exact'], c['classes']['edge'], c['classes']['approx'], c['classes']['undef'], c['background_colour'], c['background'], c['triangle'],
             ', '.join('%s x %d' % (k, v) for k, v in sorted(c['colours'].items()) if k != c['background_colour']) or 'none', c['edge'],
             c['background_all'] - c['background'], c['triangle_all'] - c['triangle'], c['background_all'], c['triangle_all']),
          'VERDICT RULE: the pixel verdict is the one that counts (every exact pixel equal; edge pixels are reported). A BYTE verdict (render 12 against the .exp) may differ at edge subtiles with every pixel right: '
          'the GPU writes compressed records where fbc.py writes solid / raw records']
    L_ += ['fields that differ from gen_t0: %d (diff-vs-gen_t0.tsv)' % len(r.rows)]
    for nd in r.not_derived:
        L_.append('NOT DERIVED: ' + nd)
    return L_


def write_set(r, out_dir):
    """.rpl .crc .exp .txt .json .rgba .mask of one set; refuses a set with a dangling pointer"""
    if r.dangling:
        raise Unclassified('%s: dangling pointers, not written: %s' % (r.spec.name, r.dangling[:3]))
    if not r.shifted_ok or r.blob_diffs:
        raise Unclassified('%s: shifted round trip / blob check failed, not written' % r.spec.name)
    files = pack.write_set(r.built, out_dir, r.spec.name, r.post, _notes(r))
    base = os.path.join(out_dir, r.spec.name)
    with open(base + '.json', 'w') as f:
        f.write(json.dumps(r.desc, indent=1) + '\n')
    M4RUN.rgba_file(base + '.rgba', r.rgba, r.spec.w, r.spec.h)
    r.imgs['color0'].to_mask_file(base + '.mask')
    return files + [base + '.json', base + '.rgba', base + '.mask']


COLUMNS = ('set', 'kind', 'object', 'at', 'field', 'off', 'gen_t0', 'value', 'rule', 'status', 'source')


def diff_tsv(sets):
    """the machine-generated difference of every set to gen_t0 (typed fields of the decoded pass, pool VA / size of the container, address words that follow a moved pool), in run order"""
    out = ['\t'.join(COLUMNS)]
    for n in run_order():
        if n not in sets:
            continue
        for r in sets[n].rows:
            out.append('\t'.join([n, r['kind'], r['obj'], r['at'], r['field'], r['off'], r['a'], r['b'], r['rule'], r['status'], r['source']]))
    return '\n'.join(out) + '\n'


def patch_text(names, open_source=GPU_GEN_SOURCE):
    """ONE unified diff against openboot/src/agx_rplfile.c of a development stream (0a2396fc): the S1 rows of `names` after gen_t0_cc2 (ids continue at 146)"""
    old = open(open_source).read().split('\n')
    i = [k for k, l in enumerate(old) if l == '    S1("gen_t0_cc2");']
    if len(i) != 1:
        raise ValueError('the last S1 row gen_t0_cc2 is not unique in %s' % open_source)
    new = old[:i[0]] + ['    S1("gen_t0_cc2")'] + ['    S1("%s")' % n for n in names[:-1]] + ['    S1("%s");' % names[-1]] + old[i[0] + 1:]
    d = difflib.unified_diff([l + '\n' for l in old], [l + '\n' for l in new], 'a/openboot/src/agx_rplfile.c', 'b/openboot/src/agx_rplfile.c', n=3)
    return ''.join(d)


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', required=True)
    ap.add_argument('--only', default='')
    a = ap.parse_args(argv)
    os.makedirs(a.out, exist_ok=True)
    store = blobstore.Store().load()
    want = [x for x in a.only.split(',') if x]
    sets, skipped = {}, {}
    for n, sp in SPECS.items():
        if want and n not in want:
            continue
        if sp.skip:
            skipped[n] = sp.skip
            sys.stderr.write('%-28s SKIPPED: %s\n' % (n, sp.skip))
            continue
        r = make(sp, store)
        sets[n] = r
        write_set(r, a.out)
        sys.stderr.write('%-28s id %d rows %d dangling %d shifted %s blobs %d\n' % (n, expected_id(n), len(r.rows), len(r.dangling), r.shifted_ok, len(r.blob_diffs)))
    with open(os.path.join(a.out, 'diff-vs-gen_t0.tsv'), 'w') as f:
        f.write(diff_tsv(sets))
    names = [n for n in run_order() if n in sets]
    with open(os.path.join(a.out, 'sets.patch'), 'w') as f:
        f.write('# sets.patch: S1 rows of the agxgen batch sz, against openboot/src/agx_rplfile.c of a development stream 0a2396fc (ids continue after 145: first id %d); git apply / patch -p1\n' % FIRST_ID)
        f.write(patch_text(names))
    try:
        from . import sz_report
    except ImportError:
        import sz_report
    sz_report.write(a.out, sets, skipped)
    print('%d sets written to %s, %d skipped' % (len(sets), a.out, len(skipped)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
