#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Per-class value tables of the user-block words a generator does not compute (analysis answers Q5 / Q9, hardware fact).

CHANGED in M2 (answers Q10..Q12): the UMA request words (ta_uma_*, uma3d_*) are NOT class tables any more: they follow the programs and come from the blob store
(progprops.py, keyed by pipeline / pass-program items); +0x247 is rule P (rules.f247_flag, hardware fact); +0x644 / +0x64c are flag bytes (rules.flag_645 ..., hardware fact).
What stays here: flag_242, the TA clear flags, the stage mask, +0x838 and tile_bytes_per_pixel.

The words below are USC private-memory pool requests (Q5: copied 1:1 into the TA / 3D UMA descriptor by the kext, read by nothing in our driver),
pass-class counts and flag bytes.  The values follow the PROGRAM CLASS of the pass, not the target size (Q5, hardware fact); the UMD formula (sum of the private memory
needs of the pipelines) was not located (U).  So a generator emits the captured values of the same class: this module is that table, one entry per class with its
status and evidence, and `rules` / `classify` map a scene description (scenes/*.json) to the class.  tests/test_classtables.py checks every table and rule against ALL
corpus-3 scenes and reports exactly which scenes a rule fails on (the scenes it fails on are listed in KNOWN_EXCEPTIONS with the observed value; a rule is never bent
to fit).

    classify(scene_json) -> Classes(ta, d3, flags...)         the class names of one scene description
    expected(scene_json) -> {word name: value or None}         what the tables say for it (None = the answer gives no value for that class)
    python3 classtables.py [scene.json ...]                    print the classes and expected words

Word names follow agx3_user.xml: ta_uma_min_pool / ta_uma_ideal_pool / ta_uma_word2 / ta_uma_self_reserve = user[0x28] / [0x29] / [0x2a] / [0x30];
uma3d_min_pool / uma3d_ideal_pool / uma3d_word2 / uma3d_self_reserve = common+0x280 / +0x288 / +0x290 / +0x2c0.
"""
import collections
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SCENES = os.path.join(HERE, 'scenes')

Entry = collections.namedtuple('Entry', 'values status evidence note')

# user +0x838 (pipeline_class_838): 0 no draw, 2 draws, 3 in the texturing class (Q9, H)
PIPELINE_CLASS_838 = {'no_draw': 0, 'draw': 2, 'texturing': 3}
# flag bytes (Q9; P that they exist in the kext, H for the names and the rules)
FLAG_242 = {'mesh': 1, 'other': 0}                     # byte 0x242 (flag_242)
FLAG_245_249 = {'ta_clear': 1, 'other': 0}             # bytes 0x245 / 0x249 (ta_clear_flag_245 / _249)
STAGE_MASK_BC = {'draw': 0x8, 'ta_clear': 0x10, 'tile_function': 0x28, 'mesh': 0xc0, 'colour_clear_no_kernels': 0}      # header +0xbc


KNOWN_EXCEPTIONS = {      # (word, scene): observed value; the rule of the class table (expected()) does not hold for these scenes and is NOT bent to fit
    # pipeline_class_838: 4 scenes
    ('pipeline_class_838', 'r3_a2c_1x'): 0x2,
    ('pipeline_class_838', 'r3_fmt_r32uint'): 0x2,
    ('pipeline_class_838', 'r3_fmt_rgba32sint'): 0x2,
    ('pipeline_class_838', 'r3_fmt_rgba8uint'): 0x2,
    # stage_mask: 3 scenes
    ('stage_mask', 'r2_clrsz_1x1'): 0x0,
    ('stage_mask', 'r2_clrsz_ms4_1920x1080'): 0x10,
    ('stage_mask', 'r_clear_ms4'): 0x10,
    # ta_clear_flag_245: 3 scenes
    ('ta_clear_flag_245', 'r2_clrsz_1x1'): 0x0,
    ('ta_clear_flag_245', 'r2_clrsz_ms4_1920x1080'): 0x1,
    ('ta_clear_flag_245', 'r_clear_ms4'): 0x1,
    # ta_clear_flag_249: 3 scenes
    ('ta_clear_flag_249', 'r2_clrsz_1x1'): 0x0,
    ('ta_clear_flag_249', 'r2_clrsz_ms4_1920x1080'): 0x1,
    ('ta_clear_flag_249', 'r_clear_ms4'): 0x1,
}


def scene_json(name_or_path):
    p = name_or_path if os.path.isfile(name_or_path) else os.path.join(SCENES, name_or_path + '.json')
    with open(p) as f:
        return json.load(f)


def bytes_per_pixel(fmt):
    """colour bytes per pixel of a format name of the scene descriptions (tile-memory footprint, Q9 +0x88c): rgba8 / bgra8 / rgb10a2 / srgb 4, rgba16 8, rgba32 16, r32 4, rg16 4, ..."""
    f = fmt.lower()
    for key, n in (('rg11b10', 4), ('rgba32', 16), ('rgba16', 8), ('rg32', 8), ('r32', 4), ('rg16', 4), ('r16', 2), ('rg8', 2), ('r8', 1), ('rgba8', 4), ('bgra8', 4), ('rgb10a2', 4), ('srgb', 4)):
        if key in f:
            return n
    raise KeyError(fmt)


def _draws(d):
    return [x for x in d['draws'] if x['kind'] in ('draw', 'draw_indexed', 'draw_patches', 'draw_mesh')]


def features(d):
    """the facts of a scene description the tables are keyed on"""
    t = d['targets']
    colour = t['color']
    pipes = {p['name']: p for p in d['pipelines']}
    draws = _draws(d)
    used = [pipes[x['pipeline']] for x in d['draws'] if x.get('pipeline') in pipes]
    fmts = [c['format'] for c in colour]
    samples = max([c['samples'] for c in colour] + [1] + ([t['depth']['samples']] if t['depth'] else []))
    fs_src = ' '.join(d['shaders'][p['fs']]['source'] for p in used if p.get('fs') and p['fs'] in d['shaders'])
    tex_bound = any(b['kind'] == 'texture' for x in d['draws'] for b in x.get('bindings', []))
    a2c = any(p.get('alpha_to_coverage') for p in used)
    loads = [c['load'] for c in colour]
    atts = [(c['load'], c['store']) for c in colour] + [(a['load'], a['store']) for a in (t['depth'], t['stencil']) if a]
    return dict(
        ta_clear=len(draws) == 0 and not any(p['kind'] in ('mesh', 'tile') for p in d['pipelines']) and any(l == 'clear' and s in ('store', 'store_and_multisample_resolve') for l, s in atts),
        load_colour=bool(colour) and colour[0]['load'] == 'load' and colour[0]['store'] == 'store',
        integer_colour=any('sint' in f or 'uint' in f for f in fmts),
        mesh=any(p['kind'] == 'mesh' for p in d['pipelines']), tile=any(p['kind'] == 'tile' for p in d['pipelines']), ndraw=len(draws),
        no_colour=not colour, samples=samples, fmts=fmts, any_sint=any('sint' in f or 'uint' in f for f in fmts), rgba32f=any('rgba32_float' in f for f in fmts),
        tex_bound=tex_bound, a2c_1x=a2c and samples == 1, varying='[[stage_in]]' in fs_src, loads=loads, d16_only=bool(t['depth']) and 'depth16' in t['depth']['format'] and not colour,
        tiles=-(-t['width'] // 32) * -(-t['height'] // 32), width=t['width'], height=t['height'], has_depth=bool(t['depth']), has_stencil=bool(t['stencil']),
        colour_bpp=sum(bytes_per_pixel(f) for f in fmts))


def classify(d):
    """{'ta': class, 'd3': class, 'ta_clear': bool (the clear runs as TA kernels), ...} of a scene description"""
    f = features(d)
    if f['mesh']:
        ta = 'mesh'
    elif f['ndraw'] == 0 and not f['tile']:
        ta = 'clear_only'
    else:
        ta = 'draw'
    if f['no_colour']:
        d3 = 'depth_stencil_only'
    elif f['rgba32f']:
        d3 = 'rgba32f'
    elif f['samples'] == 8:
        d3 = 'msaa8'
    elif f['samples'] == 4:
        d3 = 'msaa4'
    elif f['samples'] == 2:
        d3 = 'msaa2'
    elif f['any_sint'] or f['tex_bound'] or f['a2c_1x']:
        d3 = 'texturing'
    elif f['varying']:
        d3 = 'varying'
    else:
        d3 = 'base'
    return dict(ta=ta, d3=d3, features=f)


def expected(d):
    """the table values of a scene description: {word name: value}; entries the answer does not give are left out"""
    c = classify(d)
    out = {}
    f = c['features']
    out['flag_242'] = FLAG_242['mesh' if f['mesh'] else 'other']
    out['ta_clear_flag_245'] = out['ta_clear_flag_249'] = FLAG_245_249['ta_clear' if f['ta_clear'] else 'other']
    out['stage_mask'] = (STAGE_MASK_BC['mesh'] if f['mesh'] else STAGE_MASK_BC['tile_function'] if f['tile'] else STAGE_MASK_BC['ta_clear'] if f['ta_clear']
                         else STAGE_MASK_BC['draw'] if f['ndraw'] else STAGE_MASK_BC['colour_clear_no_kernels'])
    out['pipeline_class_838'] = PIPELINE_CLASS_838['no_draw' if f['ndraw'] == 0 else ('texturing' if c['d3'] == 'texturing' else 'draw')]
    out['tile_bytes_per_pixel'] = max(8, f['colour_bpp'])
    return out


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    names = argv or sorted(os.path.splitext(x)[0] for x in os.listdir(SCENES) if x.endswith('.json'))
    for n in names:
        d = scene_json(os.path.splitext(os.path.basename(n))[0])
        c = classify(d)
        print('%-32s ta=%-10s d3=%-18s %s' % (d['name'], c['ta'], c['d3'], ' '.join('%s=%#x' % kv for kv in sorted(expected(d).items()))))
    return 0


if __name__ == '__main__':
    sys.exit(main())
