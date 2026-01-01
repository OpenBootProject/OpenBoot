#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen s3 batch (slice S0 of the driver-night plan, DESIGN-3.md): render sets with OUR OWN vertex and fragment shaders and new geometry, for the rungs of the user-mode driver generator.

    python3 -m tools.agxgen.s3 build --out ./scratch/agxgen/s3 [--scratch DIR] [--only key,key]

Every rung is a control / own pair like the s2 batch (s2b.py does the building, checking and judging; this module only holds the rung table and the geometry):
  s3_two_tris   two draws of two different triangles from one vertex buffer, one pipeline (base scene r_vary, pair_vs / pair_fs of s2 rung 6), depth test off: the draw order shows in the overlap
  s3_idx16      an indexed draw, u16 indices, a quad from 4 vertices / 6 indices, shuffled vertex order, colour per vertex (base r_idx16)
  s3_depth_a/b  depth32f target, depth test LESS, two overlapping triangles at constant depth: far then near (a), near then far (b) (base r_dep_d32)
  s3_tex        one textured quad, rgba8 texture + nearest sampler, own vertex (xy scaled by z) and own fragment (bgra, rgb * 0.5) (base r_tex_nearest)
  s3_mrt4       NOT built: identical to s2 rungs r5_mrt (set ids 374..377 are the own sets of the four targets)
The geometry of a rung is a function on the description of its base scene (`edit`), applied to the description the set is built from; the donor's inline-buffer size (rule const_inline)
is the base scene's.  The scene descriptions of the sets in the interchange format (bscene.py) are written next to the sets as `<set>.scene.json`.
"""
import argparse
import copy
import json
import os
import shutil
import struct
import sys

try:
    from . import blobpack, blobstore, bscene, m5e, s1, s2b
except ImportError:                                   # run as a script from tools/agxgen
    import blobpack, blobstore, bscene, m5e, s1, s2b

CODE_DIR_S2 = './scratch/agx3c-build/s2'
FIRST_ID = 525                                       # PROPOSED: ids 500..507 belong to the driver bridge, 505..524 to another namespace; the hardware run assigns the rows


def f32(x):
    return struct.unpack('<f', struct.pack('<f', x))[0]


def vtx(x, y, z, col, uv=(0.0, 0.0)):
    """one Vtx record of the base scenes: pos float4, col float4, uv float2, pad float2 (12 floats, 48 bytes)"""
    return [x, y, z, 1.0] + list(col) + [uv[0], uv[1], 0.0, 0.0]


def tri(points, z, cols):
    """three vertices at constant z; the buffer holds NDC positions inside the viewport (the controls draw them as they are), the own vertex program scales xy by z"""
    out = []
    for (x, y), c in zip(points, cols):
        out += vtx(x, y, z, c)
    return out


def _fl(v):
    return [f32(x) for x in v]


def _set_vertex(d, floats):
    b = d['resources']['buffers'][0]
    b['contents'] = [{'f32': _fl(floats)}]
    b['size'] = 4 * len(floats)


RED, GREEN, BLUE, YELLOW, CYAN, MAGENTA, WHITE = (1.0, 0.0, 0.0, 1.0), (0.0, 1.0, 0.0, 1.0), (0.0, 0.0, 1.0, 1.0), (1.0, 1.0, 0.0, 1.0), (0.0, 1.0, 1.0, 1.0), (1.0, 0.0, 1.0, 1.0), (1.0, 1.0, 1.0, 1.0)

# ---- geometry (buffer positions; the own vertex program draws them scaled by z about the origin, the controls unscaled)
TWO_A = tri([(-0.9, -0.8), (0.5, -0.8), (-0.2, 0.9)], 0.8, [RED, GREEN, BLUE])
TWO_B = tri([(-0.6, -0.3), (0.9, -0.3), (0.1, 0.95)], 0.8, [YELLOW, CYAN, MAGENTA])
DEP_FAR = tri([(-0.9, -0.8), (0.6, -0.8), (-0.1, 0.9)], 0.9, [RED, GREEN, BLUE])
DEP_NEAR = tri([(-0.7, -0.9), (0.95, -0.9), (0.4, 0.95)], 0.6, [YELLOW, CYAN, MAGENTA])
IDX_Z = 0.8
IDX_BL, IDX_TR, IDX_BR, IDX_TL = (-0.8, -0.7), (0.9, 0.8), (0.9, -0.8), (-0.9, 0.9)           # the buffer order is BL, TR, BR, TL (shuffled)
IDX_VERTS = sum((vtx(x, y, IDX_Z, c) for (x, y), c in ((IDX_BL, RED), (IDX_TR, YELLOW), (IDX_BR, GREEN), (IDX_TL, BLUE))), [])
IDX_INDICES = [0, 2, 1, 0, 1, 3]                                                              # (BL, BR, TR), (BL, TR, TL)
TEX_Z = 0.8
TEX_QUAD = sum((vtx(x * 0.95, y * 0.95, TEX_Z, WHITE, (u, v)) for (x, y, u, v) in (
    (-1, -1, 0, 1), (1, -1, 1, 1), (1, 1, 1, 0), (-1, -1, 0, 1), (1, 1, 1, 0), (-1, 1, 0, 0))), [])


def edit_two_tris(d):
    d = copy.deepcopy(d)
    _set_vertex(d, TWO_A + TWO_B)
    d0 = d['draws'][0]
    d1 = copy.deepcopy(d0)
    d1['first_vertex'] = 3
    d['draws'] = [d0, d1]
    return d


def edit_idx16(d):
    d = copy.deepcopy(d)
    _set_vertex(d, IDX_VERTS)
    d['resources']['buffers'][1]['contents'] = [{'u16': list(IDX_INDICES)}]
    return d


def edit_depth_a(d):
    d = copy.deepcopy(d)
    _set_vertex(d, DEP_FAR + DEP_NEAR)               # draw 0 (first vertex 0) = far, draw 1 (first vertex 3) = near
    return d


def edit_depth_b(d):
    d = copy.deepcopy(d)
    _set_vertex(d, DEP_NEAR + DEP_FAR)
    return d


def edit_tex(d):
    d = copy.deepcopy(d)
    _set_vertex(d, TEX_QUAD)
    return d


GLSL_PASS = s2b.GLSL_PASS
RUNGS = [
    s2b.Rung('two_tris', 'two draws of two different triangles, one vertex buffer, one pipeline (own pair, depth test off)', 'r_vary', 'both', 0, (525, 526), frag_hint=('pair_fs',), vert_hint=('pair_vs',),
             ctl_glsl=GLSL_PASS, ctl_msl='in.col', prefix='s3', edit=edit_two_tris,
             note='draw 0 = vertices 0..2 (red / green / blue), draw 1 = vertices 3..5 (yellow / cyan / magenta), first_vertex 3, partly overlapping: the second draw covers the first in the overlap. Vertex buffer 288 bytes on the 144-byte base scene: '
                  'the constants-heap tables move by the inline-size difference (rule const_inline, H)'),
    s2b.Rung('idx16', 'indexed draw, u16 indices: a quad from 4 vertices / 6 indices (own pair)', 'r_idx16', 'both', 0, (527, 528), frag_hint=('pair_fs',), vert_hint=('pair_vs',),
             ctl_glsl=GLSL_PASS, ctl_msl='in.col', prefix='s3', edit=edit_idx16,
             note='vertex buffer order bottom-left, top-right, bottom-right, top-left; indices 0 2 1 0 1 3 (u16, primitive restart enabled as in the base scene); colour red / yellow / green / blue per vertex'),
    s2b.Rung('depth_a', 'depth32f, test LESS: far triangle first, near triangle second (own pair)', 'r_dep_d32', 'both', 0, (529, 530), frag_hint=('pair_fs',), vert_hint=('pair_vs',),
             ctl_glsl=GLSL_PASS, ctl_msl='in.col', prefix='s3', edit=edit_depth_a,
             note='far triangle z 0.9 (red / green / blue), near triangle z 0.6 (yellow / cyan / magenta), constant depth per triangle; depth cleared to 1.0, written; draw 1 passes the test in the overlap'),
    s2b.Rung('depth_b', 'depth32f, test LESS: near triangle first, far triangle second (own pair)', 'r_dep_d32', 'both', 0, (531, 532), frag_hint=('pair_fs',), vert_hint=('pair_vs',),
             ctl_glsl=GLSL_PASS, ctl_msl='in.col', prefix='s3', edit=edit_depth_b,
             note='the same two triangles with the draw order swapped: draw 1 (far) FAILS the depth test in the overlap; the picture equals depth_a, a missing depth test shows as the far triangle over the near one'),
    s2b.Rung('tex', 'textured quad, rgba8 texture (16x16, 5 mips) + nearest sampler (own pair: vertex xy * z, fragment bgra / rgb * 0.5)', 'r_tex_nearest', 'tex', 0, (533, 534), frag_hint=('s3_tex_bgra_half',), vert_hint=('s3_vs_uv_scale',),
             ctl_glsl=s2b.GLSL_TEX_CTL, features=('texture',), prefix='s3', edit=edit_tex,
             note='the quad covers +-0.76 of the target (own vertex program scales position.xy by position.z = 0.8; the control +-0.95); fragment staging and smp are the captured template, the code after the sample is ours'),
]
MRT_NOTE = ('s3_mrt4: NOT built. The own fragment product is mrt4_own, the same product and the same base scene (r_mrt4) as s2 rungs r5_mrt; a set here would differ from s2 `s2_r5_mrt_own` in nothing but the name. '
            'Use s2 ids 374 (target 0), 375, 376, 377 (targets 1..3), controls 370..373.')


FILE_EXTS = ('.rpl', '.crc', '.exp', '.txt', '.json', '.rgba', '.mask', '.fs.s', '.fs.rec.bin', '.frag', '.vs.s', '.vs.rec.bin', '.vert')
PRODUCTS_DIR = './scratch/agxgen/s3/products'


def build_code_dir(scratch, products=PRODUCTS_DIR):
    """a delivery directory (scratch/code): the s2 products plus the s3 products (compiled from products/glsl/*, see products/README: the compiler is run with AGX3C_BIN = the s2a binary)"""
    cd = os.path.join(scratch, 'code')
    os.makedirs(cd, exist_ok=True)
    for src in (CODE_DIR_S2, products):
        for fn in sorted(os.listdir(src)):
            if os.path.isfile(os.path.join(src, fn)):
                shutil.copy(os.path.join(src, fn), os.path.join(cd, fn))
    return cd


def shader_table(out, results):
    """shaders.json of the written sets: one entry per shader function of every set (key = the function name of the description: vs_<set>, fs_<set>)"""
    ent = {}
    for e in results:
        r = e.rung
        ent['fs_' + e.name] = {'stage': 'fragment', 'name': 'fs_' + e.name, 'source': e.fs_src, 'donor': e.donor, 'record': e.name + '.fs.rec.bin', 'glsl': e.name + '.frag',
                               'features': list(r.features), 'loc_map': dict(r.loc_map), 'origin': 'compiler product' if e.kind == 'own' and e.own and e.own['frag'] else 'capture'}
        ent['vs_' + e.name] = {'stage': 'vertex', 'name': 'vs_' + e.name, 'source': e.vs_src, 'donor': e.donor, 'record': e.name + '.vs.rec.bin', 'glsl': (e.name + '.vert') if e.vglsl else None,
                               'clone': None if e.vglsl else 'vs_main', 'origin': 'compiler product' if e.kind == 'own' and e.own and e.own['vert'] else 'capture'}
    return bscene.ShaderTable(out, ent)


S2_DIR = './scratch/agxgen/s2'
S2_EXTRA = (('s2_r6_both_own', 'r_vary'), ('s2_r5_mrt_own', 'r_mrt4'))     # hardware-passed s2 sets (397, 374) rebuilt from their scene description and written as packs: the plain tri class and the four-target class


def s2_extra(out, table):
    """scene description, shader-table entries and program pack of two s2 sets: building the description (and building through the pack) must give the hardware-passed `.rpl` of s2 byte for byte"""
    from . import build as B, scenedesc
    base = blobstore.Store().load()
    res = {}
    for name, scene in S2_EXTRA:
        desc = json.load(open(os.path.join(S2_DIR, name + '.json')))
        sd = bscene.from_desc(desc)
        donor = B.build(scenedesc.load(os.path.join(blobstore.SCENES_DIR, scene + '.json')), base).donor
        p = desc['pipelines'][0]
        rel = lambda ext: os.path.relpath(os.path.join(S2_DIR, name + ext), out)
        table.entries[p['fs']] = {'stage': 'fragment', 'name': p['fs'], 'source': desc['shaders'][p['fs']]['source'], 'donor': donor, 'record': rel('.fs.rec.bin'), 'glsl': rel('.frag'),
                                  'features': [], 'loc_map': {}, 'origin': 'compiler product (s2)'}
        own_vs = os.path.exists(os.path.join(S2_DIR, name + '.vs.rec.bin'))
        table.entries[p['vs']] = {'stage': 'vertex', 'name': p['vs'], 'source': desc['shaders'][p['vs']]['source'], 'donor': donor, 'record': rel('.vs.rec.bin') if own_vs else None,
                                  'glsl': rel('.vert') if own_vs and os.path.exists(os.path.join(S2_DIR, name + '.vert')) else None, 'clone': None, 'origin': 'compiler product (s2)' if own_vs else 'capture'}
        with open(os.path.join(out, name + '.scene.json'), 'w') as f:
            f.write(bscene.dumps(sd))
        res[name] = dict(sd=sd, donor=donor)
    return res


def run(a):
    out = a.out
    if os.path.abspath(out).startswith('/home/'):
        raise SystemExit('refused: generated outputs go under ./scratch/agxgen (captured bytes are not committed)')
    scratch = a.scratch
    os.makedirs(scratch, exist_ok=True)
    code = a.code_dir or build_code_dir(scratch)
    rungs = [r for r in RUNGS if not a.only or r.key in set(a.only.split(','))]
    res = s2b.run(code, None, scratch, None, rungs=rungs)
    pairs = res['pairs']
    if res['skipped']:
        raise SystemExit('NOT BUILT: ' + '; '.join('%s: %s' % (r.key, why) for r, why in res['skipped']))
    os.makedirs(os.path.join(out, 'pixel'), exist_ok=True)
    sets = [e for c, o in pairs for e in (c, o)]
    ids = s2b.set_ids([c.rung for c, o in pairs])
    for e in sets:
        for ext in FILE_EXTS:
            src = os.path.join(scratch, e.name + ext)
            if os.path.exists(src):
                shutil.copy(src, os.path.join(out, e.name + ext))
        for ext in ('.exp', '.rgba', '.mask'):
            shutil.copy(os.path.join(scratch, 'pixel', e.name + ext), os.path.join(out, 'pixel', e.name + ext))
    shutil.copy(os.path.join(scratch, 's2b.log'), os.path.join(out, 's3b.log'))
    table, extra = shader_table(out, sets), None
    extra = s2_extra(out, table)
    table.write()
    # the scene description of every set (the dumper), and the round trip: building the dump gives the set byte for byte
    rt = {}
    for e in sets:
        sd = bscene.from_desc(e.desc)
        with open(os.path.join(out, e.name + '.scene.json'), 'w') as f:
            f.write(bscene.dumps(sd))
        with open(os.path.join(out, e.name + '.scene.json')) as f:
            sd2 = json.load(f)
        rpl = bscene.build(sd2, table).pk.container.to_bytes()
        rt[e.name] = rpl == e.rpl
        if not rt[e.name]:
            raise SystemExit('round trip failed: build(dump(%s)) differs from the set (%d / %d bytes)' % (e.name, len(rpl), len(e.rpl)))
    # program packs (blobpack.py): one per set, written from the build of the set; building THROUGH the pack must give the set byte for byte
    os.makedirs(os.path.join(out, 'packs'), exist_ok=True)
    packs = {}
    for e in sets:
        sd = bscene.from_desc(e.desc)
        built = e.res.built
        ie = built.donor_inline_end
        data = blobpack.pack_bytes(built, blobpack.pack_key(sd, table, e.donor, ie), ie, built.donor)
        pf = os.path.join(out, 'packs', e.name + '.pack')
        with open(pf, 'wb') as f:
            f.write(data)
        got = blobpack.build_rpl(sd, table, pf)
        if got != e.rpl:
            raise SystemExit('pack %s: building through the pack differs from the set (%d / %d bytes)' % (pf, len(got), len(e.rpl)))
        packs[e.name] = len(data)
    for name, x in extra.items():
        r = bscene.build(x['sd'], table)
        same_as_s2 = r.pk.container.to_bytes() == open(os.path.join(S2_DIR, name + '.rpl'), 'rb').read()
        if not same_as_s2:
            raise SystemExit('%s: the build scene does not give the s2 set byte for byte' % name)
        built = r.built
        ie = built.donor_inline_end
        data = blobpack.pack_bytes(built, blobpack.pack_key(x['sd'], table, x['donor'], ie), ie, built.donor)
        pf = os.path.join(out, 'packs', name + '.pack')
        with open(pf, 'wb') as f:
            f.write(data)
        if blobpack.build_rpl(x['sd'], table, pf) != r.pk.container.to_bytes():
            raise SystemExit('pack %s: building through the pack differs' % pf)
        packs[name] = len(data)
    with open(os.path.join(out, 'sets-rows.txt'), 'w') as f:
        for e in sets:
            f.write('%d\t%s\tS1("%s")\ts3\n' % (ids[e.name], e.name, e.name))
    with open(os.path.join(out, 'handover-sequence.md'), 'w') as f:
        f.write(s1.sequence_markdown(s1.read_rows(os.path.join(out, 'sets-rows.txt')), 'agxgen s3 batch', pairs=True))
    with open(os.path.join(out, 'origin.tsv'), 'w') as f:
        f.write('set\tobject\tlocal\tstore_item\torigin\tdetail\n')
        for e in sets:
            for row in e.origin_rows:
                f.write('%s\t%s\n' % (e.name, '\t'.join(row)))
    with open(os.path.join(out, 'provenance.tsv'), 'w') as f:
        f.write('set\tstage\tindex\toffset\tinstruction\tsource\tdetail\tbytes\n')
        for e in sets:
            for st, item in (('frag', e.fname), ('vert', e.vname)):
                if e.kind == 'ctl' or not e.own or not e.own[st]:
                    f.write('%s\t%s\t-\t-\t(whole record)\tcapture\trecord %s of scene %s, unchanged\t-\n' % (e.name, st, item, e.donor))
                    continue
                for (i, off, text, src, det, b) in e.analysis[st][0]:
                    f.write('%s\t%s\t%d\t%#x\t%s\t%s\t%s\t%s\n' % (e.name, st, i, off, text, src, det, b.hex()))
                for what, ok in sorted(e.analysis[st][1].items()):
                    f.write('%s\t%s\t-\t-\t(%s)\t%s\t%s\t-\n' % (e.name, st, what, s2b.SRC_TPL, ok))
    with open(os.path.join(out, 'handover.md'), 'w') as f:
        f.write(handover_text(res, ids, code, rt))
    for l in res['log']:
        print(l)
    print('round trip build(dump(set)) == set: %s' % rt)
    print('packs (build through the pack == set): %s' % packs)
    return 0


def handover_text(res, ids, code_dir, rt):
    pairs, log = res['pairs'], res['log']
    px = s2b.px_text
    L = ['# agxgen s3 batch: own vertex + own fragment sets for the rungs of the user-mode driver generator (slice S0 of DESIGN-3.md)', '',
         'Ids are PROPOSED: %d..%d (ids 500..507 are the driver bridge, 505..524 are used by another namespace; rows 6..402 are taken). The hardware run assigns the rows; the files carry no id.' % (FIRST_ID, FIRST_ID + 2 * len(pairs) - 1),
         'Every rung is a control / own pair like s2: the control carries the captured fragment and vertex records of the donor scene with the SAME new geometry (so a control FAIL is the set / geometry, not our compiler); the own set carries code from our compiler.',
         'The shaders are the s2 rung 6 pair (vertex: xy scaled by z, colour passes through; fragment: col.bgra, hardware PASS in s2 as 396 / 397) except s3_tex (own vertex program s3_vs_uv_scale + the s2 texture fragment code).',
         'Generator: tools/agxgen/s3.py (+ s2b.py, bscene.py). Regenerate: `python3 -m tools.agxgen.s3 build --out ./scratch/agxgen/s3`. Scene descriptions: `<set>.scene.json` (format agxgen-buildscene/1, tools/agxgen/README.md); `python3 -m tools.agxgen build-scene <set>.scene.json out.rpl` rebuilds the set byte for byte (round trip checked at generation: %s). Program packs: packs/<set>.pack (format: tools/agxgen/BLOBPACK.md); `python3 -m tools.agxgen blobpack check packs/<set>.pack <set>.scene.json`.' % ('all %d sets identical' % len(rt) if all(rt.values()) else 'FAILED'), '',
         '## Sets in run order (ids PROPOSED)', '',
         '| set | id | rung | what it shows | rpl bytes differing from control | exact / edge / approx pixels (judged target) | required pixels a stale program gets wrong |', '|---|---|---|---|---|---|---|']
    for c, o in pairs:
        r = o.rung
        for e in (c, o):
            t = e.targets[0]
            L.append('| `%s` | %d | %s | %s | %s | %s | %s |' % (e.name, ids[e.name], r.key, r.label, '-' if e.kind == 'ctl' else (str(o.vs_ctl['n']) if o.vs_ctl['same_length'] else 'container %+d' % (o.vs_ctl['lb'] - o.vs_ctl['la'])),
                                                              px(t['stats']), '-' if e.kind == 'ctl' else t['stats']['discriminating']))
    L += ['', 'Program packs (offline, not hardware sets): `packs/<set>.pack` for every set above, and `packs/s2_r6_both_own.pack` / `packs/s2_r5_mrt_own.pack` (the plain triangle class and the four-target class): the build scenes `s2_r6_both_own.scene.json` / `s2_r5_mrt_own.scene.json` (dumped from the hardware-passed s2 sets 397 and 374) build byte-identical to the s2 `.rpl`, with and without the pack (checked at generation).', '', '`s3_mrt4`: not built. %s' % MRT_NOTE.split('NOT built. ', 1)[1] if 'NOT built. ' in MRT_NOTE else MRT_NOTE, '']
    for c, o in pairs:
        r = o.rung
        L += ['## %s: `%s` / `%s`' % (r.key, c.name, o.name), '', '* %s' % r.note, '* base scene (donor of the blob-store items): %s; the control .rpl is byte-identical to the plain generator build of the same description with the captured shaders (checked).' % o.donor]
        for s_, label in (('frag', 'fragment'), ('vert', 'vertex')):
            if o.own and o.own[s_]:
                rows, tpl = o.analysis[s_]
                n = s2b.source_counts(rows)
                L.append('* own %s record: product %s, %#x bytes; instructions: %d black box, %d verbatim captured, template blocks %s' % (label, o.own[s_]['prod']['name'], len(o.own[s_]['rec']), n[s2b.SRC_BB], n[s2b.SRC_CAP], tpl))
                for u in (o.own[s_]['meta'].get('unproven') or [])[:6]:
                    L.append('    * compiler marks unproven: %s' % u)
        if o.facts:
            L.append('* linkage: ' + '; '.join(o.facts))
        L += ['', '```glsl'] + o.glsl_frag.rstrip('\n').split('\n') + ['```']
        if o.vglsl:
            L += ['', '```glsl'] + o.vglsl.rstrip('\n').split('\n') + ['```']
        L += ['', '* .rpl own vs control: %s' % ('%d bytes differ' % o.vs_ctl['n'] if o.vs_ctl['same_length'] else 'length %d vs %d' % (o.vs_ctl['la'], o.vs_ctl['lb'])),
              '* pixels (64x64): control %s; own %s; distinct exact colours %d / %d; required pixels a stale program gets wrong: **%d** (+%d edge-only)' % (
                  px(c.targets[0]['stats']), px(o.targets[0]['stats']), c.targets[0]['distinct'], o.targets[0]['distinct'], o.targets[0]['stats']['discriminating'], o.targets[0]['stats']['differ_edge_only']),
              '* offline verdicts: self %s; cross (a stale program cannot pass): %s' % (', '.join('%s %s' % (e.name, e.targets[0]['verdict']['status']) for e in (c, o)), '; '.join('%s: %s (exact differ %d)' % (k, v[0], v[1][1]) for k, v in o.cross.items())), '']
    L += ['## Paste-ready hand-over block for HANDOVER-FOR-HW.md', '', '```',
          '## s3 READY (agxgen, <date>): %d sets, proposed ids %d..%d, control / own pairs, pixel verdict' % (2 * len(pairs), FIRST_ID, FIRST_ID + 2 * len(pairs) - 1),
          'Files: ./scratch/agxgen/s3/ (%d x .rpl .crc .exp .txt .rgba .mask; flagged .exp under pixel/); table rows: ./scratch/agxgen/s3/sets-rows.txt (positional, ids PROPOSED %d.., in this order); per-set table: ./scratch/agxgen/s3/handover.md; per-instruction origin: provenance.tsv, origin.tsv; scene descriptions: <set>.scene.json.' % (2 * len(pairs), FIRST_ID),
          'agxgen s3. Per set:  %s     (full list: ./scratch/agxgen/s3/handover-sequence.md)' % s1.run_sequence(),
          'Run each pair back to back, control first. Each *_ctl set is the captured program on the new geometry (control); *_own carries our vertex AND fragment code. A control FAIL means the set / geometry, not the compiler.']
    for c, o in pairs:
        L.append('%d..%d  %-12s %s' % (ids[c.name], ids[o.name], o.rung.key, o.rung.label))
    L += ['Expected for every set: "<set>: PASS: pixels-only set, the pixel verdict decides". On a FAIL send the "first differing required pixel" line and the exact / differ counts of BOTH sets of the pair.',
          '```', '',
          'Honest limits: (1) s3_two_tris / s3_idx16 / s3_depth_* reuse the s2 rung 6 programs unchanged (they passed as 396 / 397): the new things under test are the geometry classes (two draws with first_vertex 3, u16 indices with shuffled vertex order, depth LESS with both draw orders), not the code. '
          '(2) s3_tex uses a new own vertex program (position.xy * position.z, uv through, 6 outputs) whose record the compiler marks with one instruction without hardware precedent (see the section of the set). '
          '(3) the geometry is a function of the base scene description (new vertex data on the donor\'s buffer layout): vertex buffers keep the donor\'s size class, so the constants-heap layout is the donor\'s own. (4) s3_depth_a and s3_depth_b show the same picture: the difference is which draw FAILS the depth test.', '',
          '## Provenance (generator log)', ''] + ['    ' + l for l in log] + ['']
    return '\n'.join(L)


def main(argv=None):
    ap = argparse.ArgumentParser(prog='s3')
    ap.add_argument('cmd', choices=['build'])
    ap.add_argument('--out', required=True)
    ap.add_argument('--scratch', default='./scratch/agxgen-scratch-s3/b')
    ap.add_argument('--code-dir', default=None, help='compiler products (default: the s2 products plus the s3 products under ./scratch/agxgen/s3/products)')
    ap.add_argument('--only', default=None)
    a = ap.parse_args(argv)
    return run(a)


if __name__ == '__main__':
    sys.exit(main())
