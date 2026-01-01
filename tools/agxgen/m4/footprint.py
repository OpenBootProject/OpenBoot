#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""footprint: which typed fields of the built pass a property of the description touches, measured on CAPTURED scene pairs.

    python3 -m tools.agxgen.m4.footprint            writes m4/footprints.json (committed; the tests read it)

For two captured scenes of one donor class (same `blobstore.scene_key`) whose descriptions differ in exactly ONE property (props_diff; vertex data may differ besides), the typed-field
difference of their builds `build.leaf_diff(build(a).pass_, build(b).pass_)` is the footprint of that property.  The M3 scoreboard guarantees that those builds equal the captures
(leaf_diff against the capture decode is empty for every GENERATED scene), so the footprints are what the REAL driver changed between the two captures, not what our builder assumes.
Properties without a captured pair get a builder-derived footprint (single-property mutation of a captured base) and are marked as such: for those the check of a combination is weaker.
"""
import collections
import itertools
import json
import os
import re
import sys

from tools.agxgen import blobstore, build as B, scoreboard as SB
from tools.agxgen.m4 import mutate, probe

HERE = os.path.dirname(os.path.abspath(__file__))
FOOTPRINTS = os.path.join(HERE, 'footprints.json')
# the properties the combinations name (make.py) -> what changes
KNOWN = ['raster.cull', 'raster.fill', 'raster.depth_clip', 'raster.viewport', 'raster.depth_range', 'raster.scissor', 'raster.depth_bias', 'ds.depth_compare', 'ds.stencil',
         'draw.stencil_ref', 'draw.counts', 'draw.instances', 'draw.base_vertex', 'draw.index_offset', 'draw.indirect_args', 'draw.blend_constant', 'target.clear_color',
         'target.clear_depth', 'target.clear_stencil', 'target.size', 'vertex_data', 'texture.sampler']


def _flat_raster(d, x):
    rs = d['raster_states'][x['raster']]
    return rs


def props_of(d):
    """{property: comparable value} of a description dict, one entry per property of the taxonomy"""
    draws = d.get('draws') or []
    out = {}
    rs = [d['raster_states'][x['raster']] for x in draws]
    out['raster.cull'] = [(r['cull'], r['front_face']) for r in rs]
    out['raster.fill'] = [r['fill'] for r in rs]
    out['raster.depth_clip'] = [r['depth_clip'] for r in rs]
    out['raster.viewport'] = [[(v['x'], v['y'], v['w'], v['h']) for v in r['viewports']] for r in rs]
    out['raster.depth_range'] = [[(v['znear'], v['zfar']) for v in r['viewports']] for r in rs]
    out['raster.scissor'] = [r['scissors'] for r in rs]
    out['raster.depth_bias'] = [r['depth_bias'] for r in rs]
    dss = [d['depth_stencil_states'][x['depth_stencil']] for x in draws]
    out['ds.depth_compare'] = [(s['depth_compare'], s['depth_write']) for s in dss]
    out['ds.stencil'] = [(s['front_stencil'], s['back_stencil']) for s in dss]
    out['draw.stencil_ref'] = [x['stencil_ref'] for x in draws]
    out['draw.counts'] = [(x['kind'], x['vertex_count'], x['first_vertex'], (x.get('index') or {}).get('count')) for x in draws]
    out['draw.instances'] = [(x['instance_count'], x['base_instance']) for x in draws]
    out['draw.base_vertex'] = [x['base_vertex'] for x in draws]
    out['draw.index_offset'] = [(x.get('index') or {}).get('offset') for x in draws]
    out['draw.indirect_args'] = [(x.get('indirect') or {}).get('arguments') for x in draws]
    out['draw.blend_constant'] = [x['blend_constant'] for x in draws]
    t = d['targets']
    out['target.clear_color'] = [c['clear'] for c in t.get('color') or []]
    out['target.clear_depth'] = (t.get('depth') or {}).get('clear')
    out['target.clear_stencil'] = (t.get('stencil') or {}).get('clear')
    out['target.size'] = (t['width'], t['height'])
    out['vertex_data'] = [(b['name'], b['contents']) for b in d['resources']['buffers'] if b['name'] != 'indirect-args']
    out['texture.sampler'] = (d['resources']['samplers'], [(x['format'], x['width'], x['height'], x['mip_levels']) for x in d['resources']['textures']])
    return out


def props_diff(da, db):
    pa, pb = props_of(da), props_of(db)
    return {k for k in pa if pa[k] != pb[k]}


def groups(pa, pb):
    return sorted({SB.group_of(path, dotted) for path, dotted, a, b in B.leaf_diff(pa, pb)})


def compute(progress=False):
    st = probe.store()
    names = [n for n in probe.generated_scenes() if probe.scene_dict(n).get('draws')]
    descs = {n: probe.scene_dict(n) for n in names}
    cls = collections.defaultdict(list)
    for n in names:
        cls[blobstore.scene_key(descs[n], None)].append(n)
    built = {}

    def pas(n):
        if n not in built:
            built[n] = probe.build_dict(descs[n]).pass_
        return built[n]
    fp = collections.defaultdict(lambda: {'groups': set(), 'pairs': []})
    for key, scs in cls.items():
        for a, b in itertools.combinations(sorted(scs), 2):
            pd = props_diff(descs[a], descs[b]) - {'vertex_data'}
            if len(pd) == 1:
                p = next(iter(pd))
                fp[p]['groups'].update(groups(pas(a), pas(b)))
                fp[p]['pairs'].append([a, b])
    out = {}
    for p in KNOWN:
        if p in fp:
            out[p] = {'source': 'captured pairs', 'groups': sorted(fp[p]['groups']), 'pairs': fp[p]['pairs'][:8], 'npairs': len(fp[p]['pairs'])}
    return out


MUTATION_OF = {'raster.depth_range': ['viewport_depth_range'], 'raster.viewport': ['viewport_offset'], 'raster.scissor': ['scissor_unaligned', 'scissor_aligned'], 'raster.cull': ['cull_back_ccw', 'cull_front_cw'],
               'raster.fill': ['fill_lines'], 'raster.depth_clip': ['depth_clip_clamp'], 'raster.depth_bias': ['depth_bias'], 'ds.depth_compare': ['depth_compare_greater', 'depth_compare_never', 'depth_write_off'],
               'ds.stencil': ['stencil_ops_incr', 'stencil_masks', 'stencil_compare_equal'], 'draw.stencil_ref': ['stencil_ref_5'], 'draw.counts': ['vertex_count_6', 'first_vertex_3', 'index_count_6', 'primitives_66'],
               'draw.instances': ['instance_count_2', 'base_instance_1'], 'draw.base_vertex': ['base_vertex_1'], 'draw.index_offset': ['index_first_offset'], 'target.clear_color': ['clear_color'],
               'target.clear_depth': ['clear_depth'], 'target.clear_stencil': ['clear_stencil'], 'target.size': ['size_96x80'], 'vertex_data': ['vertex_data'], 'draw.blend_constant': ['blend_constant'],
               'draw.indirect_args': ['indirect_instances']}
EXTRA_PROPS = {'target.size': {'raster.viewport'}}


def builder_derived(props=None):
    """{property: groups}: single-property mutations of captured bases (mutate.py), leaf_diff of the two builds, union over the mutations of MUTATION_OF and up to 6 bases each"""
    out = {}
    for p in props or MUTATION_OF:
        gs, used = set(), []
        for m in MUTATION_OF.get(p, []):
            k = 0
            for n in sorted(probe.generated_scenes(), key=lambda n: (-len(probe.scene_dict(n).get('draws') or []), n)):      # bases with several draws first (the primitive total of the flag byte +0x247 needs two)
                d0 = probe.scene_dict(n)
                if not d0.get('draws'):
                    continue
                x = mutate.apply(d0, m)
                if x is None:
                    continue
                if props_diff(d0, x) - {'vertex_data'} != {p} | EXTRA_PROPS.get(p, set()):
                    continue
                try:
                    a, b = probe.build_dict(d0).pass_, probe.build_dict(x).pass_
                except Exception:
                    continue
                gs.update(groups(a, b))
                used.append(n)
                k += 1
                if k >= 6:
                    break
        if used:
            out[p] = {'groups': sorted(gs), 'bases': used[:12], 'nbases': len(used)}
    return out


def build_table():
    cap = compute()
    bd = builder_derived()
    out = {}
    for p in KNOWN:
        e = {'captured_groups': cap.get(p, {}).get('groups', []), 'captured_pairs': cap.get(p, {}).get('pairs', []), 'captured_npairs': cap.get(p, {}).get('npairs', 0),
             'builder_groups': bd.get(p, {}).get('groups', []), 'builder_bases': bd.get(p, {}).get('bases', [])}
        e['groups'] = sorted(set(e['captured_groups']) | set(e['builder_groups']))
        e['source'] = 'captured pairs' if e['captured_npairs'] else 'builder-derived (no captured pair)'
        out[p] = e
    return out


def load():
    with open(FOOTPRINTS) as f:
        return json.load(f)


def main(argv=None):
    fp = build_table()
    with open(FOOTPRINTS, 'w') as f:
        json.dump(fp, f, indent=1, sort_keys=True)
        f.write('\n')
    for p in KNOWN:
        e = fp[p]
        print('%-22s %-34s pairs %-3d captured groups %-3d builder groups %-3d' % (p, e['source'], e['captured_npairs'], len(e['captured_groups']), len(e['builder_groups'])))


if __name__ == '__main__':
    main()
