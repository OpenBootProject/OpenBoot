#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""tier C: for every combination the builder cannot build, the exact blob keys the store lacks (inventory/m4-missing-blobs.tsv), and the classification of the six refrast combinations.

    python3 -m tools.agxgen.m4.missing [--out DIR]

A description is buildable only when a captured scene has the same `blobstore.scene_key` (the donor).  The key is the join of
  pass-program key  (`blobstore.pass_program_key`: samples, per-target (format, load, store, resolve), earlier pass, has draws)   -> background_args, partial_background, eot_a, eot_b, partial_eot_a, partial_eot_b, kernel items
  pipeline keys     (kind, vs / fs source, colour formats + blend + write mask, depth / stencil format, samples, a2c, vertex layout)  -> vs_esl, vs_code, vs_const, fs_esl, fs_code, fs_const, cf_table items
  draw structure    (draw count, per-draw kind / indirect / index type / primitive, vertex-data regime)
Each part is looked up on its own so the report says WHICH part is missing, and the builder's own refusal (a rule, not a blob) is listed as well.
"""
import argparse
import collections
import json
import os
import sys

from tools.agxgen import blobstore, build as B, scenedesc
from tools.agxgen.m4 import checks, make, probe, reach

PASS_TAGS = 'background_args, partial_background, eot_a, eot_b, partial_eot_a, partial_eot_b, kernel launches (the items of the pass-program key)'
PIPE_TAGS = 'vs_esl, vs_code, vs_const, fs_esl, fs_code, fs_const, cf_table (the items of the pipeline key)'


def store_parts():
    names = sorted(f[:-5] for f in os.listdir(probe.SCENES) if f.endswith('.json'))
    passes, pipes, structs, skeys = collections.defaultdict(set), collections.defaultdict(set), collections.defaultdict(set), set()
    for n in names:
        d = probe.scene_dict(n)
        pol = None
        k = json.loads(blobstore.scene_key(d, pol))
        passes[blobstore.pass_program_key(d)].add(n)
        info = blobstore.passinfo_of(d)
        for p in info['pipelines']:
            if p['name'] in info['used_pipelines']:
                pipes[_ident(p)].add(n)
        structs[json.dumps([k['ndraws'], k['dkinds'], k['used']])].add(n)
        skeys.add(blobstore.scene_key(d, pol))
    return dict(passes=passes, pipes=pipes, structs=structs, skeys=skeys)


def _ident(p):
    return json.dumps({k: p.get(k) for k in ('kind', 'vs', 'fs', 'sample_count', 'a2c', 'vertex_layout', 'mesh', 'tess', 'colors', 'depth_format', 'stencil_format')}, sort_keys=True)


def _pipe_text(p):
    cs = ', '.join('%s%s%s' % (c['format'], ' blend(%s/%s %s/%s)' % (c['blend']['src_rgb'], c['blend']['dst_rgb'], c['blend']['rgb_op'], c['blend']['alpha_op']) if (c.get('blend') or {}).get('enabled') else '', ' mask=' + c['write_mask'] if c.get('write_mask') not in ('rgba', None) else '') for c in p['colors'])
    return '%s + %s, colour [%s], depth %s, stencil %s, %d samples%s' % (p['vs_name'], p['fs_name'], cs, p['depth_format'], p['stencil_format'], p['sample_count'], ', alpha-to-coverage' if p['a2c'] else '')


def analyse(name, parts, desc=None):
    c = make.COMBOS[name]
    d = desc or make.description(name)
    pol = None
    key = json.loads(blobstore.scene_key(d, pol))
    pk = blobstore.pass_program_key(d)
    info = blobstore.passinfo_of(d)
    row = dict(name=name, tier=c.tier, new=c.new, base=c.base)
    row['pass_missing'] = pk not in parts['passes']
    row['pass_key'] = json.dumps(json.loads(pk), sort_keys=True)
    miss = [p for p in info['pipelines'] if p['name'] in info['used_pipelines'] and _ident(p) not in parts['pipes']]
    row['pipes_missing'] = [_pipe_text(p) for p in miss]
    row['struct_missing'] = json.dumps([key['ndraws'], key['dkinds'], key['used']]) not in parts['structs']
    row['struct'] = '%d draws: %s' % (key['ndraws'], ' '.join('%s%s%s' % (k[0], '/' + k[2] if k[2] else '', '/' + str(k[3])) for k in key['dkinds']))
    row['key_in_store'] = blobstore.scene_key(d, pol) in parts['skeys']
    try:
        checks.build_combo(name, d)
        row['builder'] = 'BUILT'
        row['features'] = ''
    except B.NotSupported as e:
        row['builder'] = ('NeedsRule: ' if isinstance(e, B.NeedsRule) else 'NotSupported: ') + e.reason[:160].replace('\t', ' ')
        row['features'] = ','.join(e.features)
    except Exception as e:
        row['builder'] = 'ERROR %s: %s' % (type(e).__name__, str(e)[:100])
        row['features'] = ''
    # nearest store keys: same pipelines but another structure / pass key
    row['nearest'] = sorted({n for ident in (_ident(p) for p in info['pipelines']) for n in parts['pipes'].get(ident, ())})[:6]
    return row


def blobs_text(r):
    out = []
    if r['pass_missing']:
        out.append('PASS PROGRAMS for key %s: %s' % (r['pass_key'], PASS_TAGS))
    for t in r['pipes_missing']:
        out.append('PIPELINE (%s): %s' % (t, PIPE_TAGS))
    if r['struct_missing'] and not r['pass_missing'] and not r['pipes_missing']:
        out.append('DRAW STRUCTURE %s with the existing pipeline and pass keys (a captured pass of that shape; the donor must have the same draw count / kinds)' % r['struct'])
    elif r['struct_missing']:
        out.append('DRAW STRUCTURE %s (also not in any captured pass)' % r['struct'])
    if not out and r['builder'] == 'BUILT':
        out.append('BUILT since M3f: every part exists and the context key (blobstore.scene_key loose: no draw count, no per-draw kind / primitive) has a donor; the draw count and primitive kind are no properties of a compiled program')
    elif not out and not r['key_in_store']:
        out.append('JOIN ONLY: the pipeline items, the pass-program items and the draw structure each exist in the store, but no single captured scene has all three (the builder takes every item from ONE donor): '
                   'a captured pass of this shape, or a builder that takes pipeline items and pass-program items from different donors (the draw count and primitive kind are in the key but are not properties of a compiled program)')
    return ' || '.join(out) or 'none missing by key (the builder refuses for a rule)'


REFRAST_SIX = ['combo_depth_blend_2draw', 'combo_scissor_cull_viewport', 'combo_stencil_mask_then_draw', 'combo_msaa4_depth', 'combo_mrt_writemask', 'combo_bias_equal']
CLASS_OF_SIX = {'combo_depth_blend_2draw': 'C = c01_depth_blend_2draw', 'combo_scissor_cull_viewport': 'A (reproduced as a01_depth_zrange_cull_scissor with depth; the original is the r_bl_off key: tier A as is)',
                'combo_stencil_mask_then_draw': 'C = c09_stencil_nocolour_mask (colour write mask none + d32s8)', 'combo_msaa4_depth': 'C = c03_msaa4_depth',
                'combo_mrt_writemask': 'C = c04_mrt4_writemasks (two targets: the builder only has the four-equal-target rule)', 'combo_bias_equal': 'C = c08_bias_equal3 (three draws); a02 is the buildable two-draw relative'}


def classify_six(parts):
    out = []
    here = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'refrast', 'combos')
    for n in REFRAST_SIX:
        d = json.load(open(os.path.join(here, n + '.json')))
        st, det, donor, sig = probe.try_build(d)
        pol = None
        key_ok = blobstore.scene_key(d, pol) in parts['skeys']
        out.append((n, 'A' if st in ('OK', 'OK_OTHER_ITEMS') else 'C', st, donor, det[:140]))
    return out


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', default=reach.INV)
    a = ap.parse_args(argv)
    parts = store_parts()
    rows = [analyse(n, parts) for n, c in make.COMBOS.items() if c.tier == 'C']
    p = os.path.join(a.out, 'm4-missing-blobs.tsv')
    with open(p, 'w') as f:
        f.write('combination\twhat no capture has\tpass-program key missing\tpipeline key(s) missing\tdraw structure missing\tfull scene key in store\tblobs to compile / capture\tbuilder refusal (rule, besides the blobs)\tfeature keys\tcaptured scenes with the same pipeline(s)\n')
        for r in rows:
            f.write('\t'.join([r['name'], r['new'], 'yes' if r['pass_missing'] else 'no', ' | '.join(r['pipes_missing']) or 'no', ('yes: ' + r['struct']) if r['struct_missing'] else 'no', str(r['key_in_store']), blobs_text(r), r['builder'], r['features'],
                               ','.join(r['nearest']) or '-']) + '\n')
        f.write('\n# the six refrast/combos descriptions\n')
        f.write('# file\ttier\tbuilder (probe)\tdonor\tdetail\tmapped to\n')
        for n, t, st, donor, det in classify_six(parts):
            f.write('# %s\t%s\t%s\t%s\t%s\t%s\n' % (n, t, st, donor, det.replace('\t', ' '), CLASS_OF_SIX[n]))
    print(p)
    for r in rows:
        print(r['name'], '| pass', r['pass_missing'], '| pipes', len(r['pipes_missing']), '| struct', r['struct_missing'], '|', r['builder'][:90])


if __name__ == '__main__':
    main()
