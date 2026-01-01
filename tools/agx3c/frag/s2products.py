# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The s2 products for the generator: python3 -m tools.agx3c.frag.s2products [--out ./scratch/agx3c-build/s2] [--only NAME ...]

Rows are products of the stages S2-1 .. S2-6 of the s2 design. Each product has X.{fs,vs}.s (final listing, byte-source marked), X.{fs,vs}.rec.bin, X.{fs,vs}.json, and a row of products.json:
status ok / refused (with the refusal text and the question it cites), byte-exact comparison with a capture where the product re-emits one, the byte-source counts.
"""
import argparse
import json
import os
import sys

from tools.agx3c.frag import compile as C

GLSL = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'glsl')
FMT = 'rgba8_unorm'

# (name, stage, source, consts | vertex base, capture item it must equal byte for byte | None, refusal substring | None)
FRAGMENT_PRODUCTS = [
    # S2-1 float comparisons
    ('fcmp_lt_select', 'fragment', 'fcmp_lt_select', 'ldimm', None, None),
    ('fcmp_gt_select', 'fragment', 'fcmp_gt_select', 'ldimm', None, None),
    ('fcmp_branch', 'fragment', 'fcmp_branch', 'ldimm', None, None),
    ('fcmp_le_refused', 'fragment', 'fcmp_le_refused', 'ldimm', None, 'E23.4'),
    ('fcmp_eq_refused', 'fragment', 'fcmp_eq_refused', 'ldimm', None, 'E23.4'),
    # S2-2 several render targets
    ('mrt4_ctl', 'fragment', 'fs_mrt', 'uniform', 'code/1bc338a786cde5ef', None),
    ('mrt4_own', 'fragment', 'mrt4_own', 'ldimm', None, None),
    ('mrt2_own', 'fragment', 'mrt2_own', 'ldimm', None, 'E23.5'),
]
VERTEX_PRODUCTS = [
    # S2-3 vertex stage
    ('vs_tri_ctl', 'vertex', 'vs_tri_ctl', None, 'code/8fa00e6ba853a9fe', None),
    ('vs_uv_ctl', 'vertex', 'vs_uv_ctl', None, 'code/dba086f48e3cc0ae', None),
    ('vs_col_ctl', 'vertex', 'vs_col_ctl', None, 'code/c090d9489102e05c', None),
    ('vs_coluv_ctl', 'vertex', 'vs_coluv_ctl', None, 'code/4e5e44df53aa4cdc', None),
    ('vs_tri_scale', 'vertex', 'vs_tri_scale', None, None, None),
    ('vs_col_mat2', 'vertex', 'vs_col_mat2', None, None, None),
    ('vs_col_swap', 'vertex', 'vs_col_swap', None, None, None),
    ('vs_coluv_swap', 'vertex', 'vs_coluv_swap', None, None, None),
    ('vs_ubo_refused', 'vertex', 'vs_ubo_refused', None, None, 'Q27.1'),
]
TEXTURE_PRODUCTS = [
    # S2-4 texture
    ('tex_ctl', 'fragment', 'tex_ctl', 'ldimm', 'code/a5be49b55f4dc6b1', None),
    ('tex_bgra_half', 'fragment', 'tex_bgra_half', 'ldimm', None, None),
    ('tex_mix', 'fragment', 'tex_mix', 'ldimm', None, None),
    ('tex_uv2_refused', 'fragment', 'tex_uv2_refused', 'ldimm', None, 'E23.1'),
    ('tex_vary_refused', 'fragment', 'tex_vary_refused', 'ldimm', None, 'E23.1'),
    # S2-5 discard
    ('discard_ctl', 'fragment', 'discard_ctl', 'ldimm', 'code/5a951114944f4f8a', None),
    ('discard_bit3', 'fragment', 'discard_bit3', 'ldimm', None, None),
    ('discard_cond_refused', 'fragment', 'discard_cond_refused', 'ldimm', None, 'E23.6'),
    # the fragment half of the S2-6 pair: the s1 program vary_swizzle compiled again
    ('pair_fs', 'fragment', 'vary_swizzle', 'ldimm', None, None),
]
PAIR_VERTEX = ('pair_vs', 'vertex', 'vs_col_scale', None, None, None)
PRODUCTS = FRAGMENT_PRODUCTS + VERTEX_PRODUCTS + TEXTURE_PRODUCTS + [PAIR_VERTEX]


def _row(m, name, capture_exact):
    row = {'status': 'ok', 'stage': m.get('stage'), 'source': os.path.relpath(m['source'], os.path.dirname(GLSL)) if 'source' in m else None,
           'record_size': m['record_size'], 'record_sha256_12': m['record_sha256'][:12], 'schedule': (m.get('schedule') or {}).get('adopted_from_capture'),
           'ninstr': m['ninstr'], 'outputs': m['outputs'], 'byte_sources': m['byte_sources'], 'tiers': m['precedent']['tiers'], 'unproven': m['unproven'],
           'byte_exact_vs_capture': capture_exact, 'files': m['files']}
    for k in ('varyings', 'uniforms', 'targets', 'textures', 'samplers', 'float_compare_codes', 'vertex_outputs', 'layout'):
        if k in m:
            row[k] = m[k]
    return row


def build_fragment(out, row_def):
    name, stage, src, consts, cap, refuse = row_def
    path = os.path.join(GLSL, src + '.frag')
    try:
        m = C.compile_fragment(path, FMT, out, name=name, consts=consts)
    except C.Refused as e:
        if refuse and refuse in str(e):
            return {'status': 'refused', 'stage': stage, 'source': 'frag/glsl/%s.frag' % src, 'reason': str(e), 'cites': refuse}
        raise
    if refuse:
        raise SystemExit('%s: expected a refusal citing %s but it compiled' % (name, refuse))
    exact = m.get('byte_exact_vs_capture') if cap and 'byte_exact_vs_capture' in m else None
    if cap and exact is None:
        from tools.agx3c.frag import captures as CAPS
        rec = open(m['files']['record'], 'rb').read()
        snap = CAPS.snapshot()['programs'][cap]
        from tools.agx3c.frag import record as REC
        exact = {'capture': cap, 'program_equal': None, 'record_equal': rec == REC.code_record(bytes.fromhex(snap['main']), bytes.fromhex(snap['pre'])),
                 'record_equal_blob_store_payload': (rec == CAPS.payload(cap)) if CAPS.available() else None}
    return _row(m, name, exact)


def check_pair(vmeta, fmeta):
    """the fragment reads exactly the varyings the vertex writes: (location, component) sets equal; -> list of findings"""
    vv = {(v['location'], v['component']) for v in vmeta['vertex_outputs'] if v['kind'] == 'varying'}
    ff = {(v['location'], v['component']) for v in fmeta['varyings']}
    out = []
    if vv != ff:
        out.append('vertex writes %s, fragment reads %s' % (sorted(vv), sorted(ff)))
    return out


def build_pair(out, rows):
    """S2-6: vertex pair_vs + fragment pair_fs; the layout both ways in both json files"""
    vj = json.load(open(rows['pair_vs']['files']['json']))
    fj = json.load(open(rows['pair_fs']['files']['json']))
    bad = check_pair(vj, fj)
    if bad:
        raise SystemExit('pair_vs / pair_fs are not compatible: %s' % bad)
    contract = {'pair': 'both_ours_1', 'vertex': 'pair_vs', 'fragment': 'pair_fs',
                'varyings': [{'location': v['location'], 'component': v['component'], 'vertex_output_index': v['index'], 'vertex_register': v['register'], 'fragment_slot': next(x['slot'] for x in fj['varyings'] if x['location'] == v['location'] and x['component'] == v['component'])}
                             for v in vj['vertex_outputs'] if v['kind'] == 'varying'],
                'statement': 'the fragment program reads exactly the four components of varying location 0 that the vertex program writes (col.xyzw through the captured output block of code/c090d9489102e05c); fragment slots 1..4 = vertex outputs 4..7'}
    for key, j in (('pair_vs', vj), ('pair_fs', fj)):
        j['pair'] = contract
        json.dump(j, open(rows[key]['files']['json'], 'w'), indent=1, sort_keys=True)
        rows[key]['pair'] = contract


def build(out, only=None):
    rows = {}
    os.makedirs(out, exist_ok=True)
    for d in PRODUCTS:
        if only and d[0] not in only:
            continue
        stage = d[1]
        if stage == 'fragment':
            rows[d[0]] = build_fragment(out, d)
        else:
            from tools.agx3c.frag import vertex as V
            rows[d[0]] = V.build_product(out, d)
    if 'pair_vs' in rows and 'pair_fs' in rows:
        build_pair(out, rows)
    return rows


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', default='./scratch/agx3c-build/s2')
    ap.add_argument('--only', nargs='*')
    a = ap.parse_args(argv)
    rows = build(a.out, a.only)
    path = os.path.join(a.out, 'products.json')
    old = json.load(open(path)) if os.path.exists(path) and a.only else {}
    old.update(rows)
    json.dump(old, open(path, 'w'), indent=1, sort_keys=True)
    for n, r in rows.items():
        if r['status'] == 'refused':
            print('%-20s REFUSED (%s): %s' % (n, r['cites'], r['reason'][:100]))
        else:
            bs = r['byte_sources']
            print('%-20s %-8s record %#5x  exact %-5s  bb %2s tmpl %2s verb %2s  %s' % (n, r['stage'], r['record_size'], r['byte_exact_vs_capture'] and r['byte_exact_vs_capture']['record_equal'],
                  bs.get('blackbox_instructions'), bs.get('template_instructions', 0), bs.get('capture_verbatim_instructions'), r['tiers']))
    return 0


if __name__ == '__main__':
    sys.exit(main())
