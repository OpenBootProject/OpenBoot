#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""M4b checks: fix-pass-1 checks of a built pass (reachability / dangling pointers, overlap, shifted round trip) and the footprint check (a) of M4 extended by the footprint of a PIPELINE change.

Footprint of 'pipeline' = the typed-field groups that differ between the builds of CAPTURED scene pairs whose descriptions differ in the pipeline of one launch only (vertex data may differ):
single-launch pairs r2_t0 / r2_t_fs2 (fragment program), r2_t_fspos (fragment program reading the position), r2_t_vs2 (vertex program), r2_t_wmask0 (colour write mask); two-launch pairs
r2_t_2pso_same / _fs, _vs, _both (the second launch's programs).  Those builds equal the captures (every scene is GENERATED), so the groups are what the real driver changed.
"""
from tools.agxgen import build as B, decode as DEC, pack, reach as RCH, shifted as SH
from tools.agxgen.m4 import checks as M4C, footprint, probe

PIPELINE_PAIRS = [('r2_t0', 'r2_t_fs2'), ('r2_t0', 'r2_t_fspos'), ('r2_t0', 'r2_t_vs2'), ('r2_t0', 'r2_t_wmask0'), ('r2_t_2pso_same', 'r2_t_2pso_fs'), ('r2_t_2pso_same', 'r2_t_2pso_vs'),
                  ('r2_t_2pso_same', 'r2_t_2pso_both'), ('r_bl_off', 'r_bl_alpha')]
_C = {}


def pass_of(scene):
    if scene not in _C:
        _C[scene] = probe.build_dict(probe.scene_dict(scene), exclude=M4C.exclude_nongenerated())
    return _C[scene]


def pipelines_of(d):
    return [(p['vs'], p['fs'], [(c['format'], c['write_mask'], (c.get('blend') or {}).get('enabled')) for c in p['color_attachments']], p['depth_format'], p['sample_count']) for p in d['pipelines']]


# footprints of the properties M4 round 1 had no name for: the number of draws and the primitive type (captured pairs of one loose donor class that differ in that only; vertex data may differ)
NUMBER_PAIRS = [('r2_t0', 'r2_t_2draw'), ('r2_t_2pso_fs', 'r2_t_2pso_aba')]                 # 1 -> 2 draws, 2 -> 3 launches / draws
PRIMITIVE_PAIRS = [('r_bl_off', 'r_tstrip'), ('r_bl_off', 'r_lines'), ('r_bl_off', 'r_lstrip')]


def _pair_groups(pairs):
    gs = set()
    for a, b in pairs:
        gs.update(footprint.groups(M4C.redecoded(pass_of(a)), M4C.redecoded(pass_of(b))))
    return sorted(gs)


def number_footprint():
    """({captured groups}, {builder-only groups}): the third draw of a depth pass shifts the stream by one record: the builder's own pair (r_dep_d32 with a copy of its second draw appended) adds what the
    captured one-to-two draw pairs do not show"""
    if 'number_fp' not in _C:
        cap = set(_pair_groups(NUMBER_PAIRS))
        d = probe.scene_dict('r_dep_d32')
        import copy
        d3 = copy.deepcopy(d)
        d3['draws'].append(copy.deepcopy(d3['draws'][-1]))
        d3['name'] = 'r_dep_d32_3'
        from tools.agxgen import scenedesc
        b3 = probe.build_dict(d3, exclude=M4C.exclude_nongenerated())
        bld = set(footprint.groups(M4C.redecoded(b3), M4C.redecoded(pass_of('r_dep_d32')))) - cap
        _C['number_fp'] = (sorted(cap), sorted(bld))
    return _C['number_fp']


def props_vs(d, nearest, declared=()):
    """property groups the check allows: the declared ones of the spec plus what the description shows against the nearest scene (pipeline, number of draws, primitive types)"""
    nd = probe.scene_dict(nearest)
    p = set(declared)
    if pipelines_of(d) != pipelines_of(nd):
        p.add('pipeline')
    if len(d['draws']) != len(nd['draws']):
        p.add('draw.number')
    if [x['primitive'] for x in d['draws']] != [x['primitive'] for x in nd['draws']][:len(d['draws'])] or len(set(x['primitive'] for x in d['draws'])) > 1:
        if set(x['primitive'] for x in d['draws']) != set(x['primitive'] for x in nd['draws']):
            p.add('draw.primitive')
    return sorted(p)


STREAM_SHIFT = {'stream[].part[].size_words', 'stream[].part[].block_type', 'stream[].part[].<object>', 'stream[].record.<object>', 'stream[].part[].record', 'stream[].part[].count', 'stream[].part[].primitive',
                'stream[].part[].start', 'stream[].part[].unk_0'}


def check_a(sp, d, built):
    """dict(props, observed, allowed, unexplained, builder_only, weak, n_fields)"""
    fp = footprint.load()
    base = pass_of(sp.nearest)
    diffs = B.leaf_diff(M4C.redecoded(built), M4C.redecoded(base))
    from tools.agxgen import scoreboard as SB
    observed = sorted({SB.group_of(p, f) for p, f, a, b in diffs})
    props = props_vs(d, sp.nearest, sp.props)
    allowed_c, allowed_all, weak = set(), set(), []
    for p in props:
        if p == 'pipeline':
            gs = _pair_groups(PIPELINE_PAIRS)
            allowed_c.update(gs)
            allowed_all.update(gs)
            continue
        if p == 'draw.number':
            cap, bld = number_footprint()
            allowed_c.update(cap)
            allowed_all.update(cap)
            allowed_all.update(bld)
            if bld:
                weak.append('draw.number (groups %s only from the builder)' % ', '.join(bld))
            continue
        if p == 'draw.primitive':
            gs = _pair_groups(PRIMITIVE_PAIRS)
            allowed_c.update(gs)
            allowed_all.update(gs)
            continue
        e = fp.get('draw.counts' if p == 'vertex_data' else p)
        if e is None:
            weak.append(p + ' (no footprint)')
            continue
        allowed_c.update(e['captured_groups'])
        allowed_all.update(e['groups'])
        if not e['captured_npairs']:
            weak.append(p)
    allowed_all.update(sp.allow)
    if set(props) & M4C.PRIMITIVE_COUNT_PROPS:
        allowed_all.add(M4C.FLAG_GROUP)          # rule tile_bg_program_flag (hardware fact): follows the primitive count (builder-derived, not in a captured footprint)
    shift = []
    pc, pb = M4C.redecoded(built), M4C.redecoded(base)
    if len(pc.stream.blocks) != len(pb.stream.blocks) or any(len(a.parts) != len(b.parts) for a, b in zip(pc.stream.blocks, pb.stream.blocks)):
        # the stream has more / fewer elements than the nearest capture's: the leaf compare is by position, so every element behind the first inserted one is compared with another kind of element.  Those
        # groups say "shifted", not "wrong"; they are listed per set and the non-stream fields are still held to the footprints
        shift = sorted(g for g in observed if g in STREAM_SHIFT and g not in allowed_all)
        allowed_all.update(shift)
    unexplained = sorted(g for g in observed if g not in allowed_all)
    by_builder = sorted(g for g in observed if g not in allowed_c and g in allowed_all)
    return dict(props=props, observed=observed, allowed=sorted(allowed_all), unexplained=unexplained, builder_only=by_builder, weak=weak, n_fields=len(diffs), shift=shift)


def fix1_checks(built, name, nearest):
    """(dangling [str], shifted_ok, shifted_diff [str], container): the reachability closure of the built image and of the packed container against the nearest capture's build (pointers into unused
    heap tails exist in the capture too), the shifted-address round trip.  Overlap: build.finish_regions raised nothing (the build completed); the packing refuses overlapping segments"""
    pk = pack.make_container(built, name)
    pk0 = pack.make_container(pass_of(nearest), nearest)
    R, R0 = RCH.built_reach(built, pk.pools), RCH.built_reach(pass_of(nearest), pk0.pools)
    dang = RCH.new_dangling(R, R0) + RCH.container_dangling(pk.container, pk0.container, RCH.runtime_ranges(built))
    img, p2, amap = SH.built_roundtrip(built)
    sd = DEC.diff_pass(SH.masked(built.pass_), SH.masked(p2), ignore=())
    return [str(x) for x in dang], not sd, [str(x)[:100] for x in sd[:5]], pk
