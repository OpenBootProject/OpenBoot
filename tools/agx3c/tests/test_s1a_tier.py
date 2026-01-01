# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The precedent tier "render capture" (frag/tier.py, tests/data/render_precedent_db.json) and the census facts the fragment stage rests on."""
import json
import re

import pytest

from test_s1a_common import ALL, CAP, REEMIT, agx3c_bin, compiled, frag_bin, needs_bb, needs_glslang  # noqa: F401
from tools.agx3c.frag import record as REC
from tools.agx3c.frag import roles as R
from tools.agx3c.frag import tier as T

SNAP = CAP.snapshot()['programs']


def instr(line):
    m = re.match(r'op(\d+)\s*(.*?)(?:\s*;.*)?$', line.strip())
    toks = tuple(t.strip() for t in m.group(2).split(',')) if m.group(2).strip() else ()
    return int(m.group(1)), toks


def lengths(p):
    offs, total = p['offsets'], len(p['main']) // 2
    return [(offs[k + 1] if k + 1 < len(offs) else total) - offs[k] for k in range(len(offs))]


def test_the_database_is_the_snapshot_and_every_captured_instruction_classifies_as_render_capture():
    db = T.load_db()
    assert db['programs'] == len(SNAP) == 65
    assert json.dumps(T.build_db(), sort_keys=True) == json.dumps(db, sort_keys=True), 'tests/data/render_precedent_db.json is stale: python3 -m tools.agx3c.frag.tier build'
    n = 0
    for name, p in SNAP.items():
        for line, L in zip(p['listing'], lengths(p)):
            if line.startswith('<'):
                continue                       # undecodable inside the program (E21.5: smp)
            op, toks = instr(line)
            v = T.classify(op, toks, L)
            assert v is not None and v.verdict in (T.V_OWN, T.V_HW, T.V_CAP), (name, line, v)
            assert (v.verdict == T.V_HW) == bool([c for c in db['forms']['%d|%s' % (op, ' '.join(T.kind(t) for t in toks))][str(L)]['hw']]) or v.verdict in (T.V_HW, T.V_OWN)
            n += 1
    assert n > 700


def test_hardware_replay_marks_only_the_eight_scenes_of_the_design():
    hw = {n: p['hw_replay'] for n, p in SNAP.items() if p['hw_replay']}
    assert set(sum(hw.values(), [])) <= {'gen_t0', 'g12_rtri', 'g12_depth', 'b3_front', 'b3_layered', 'g12_texnear', 'b2_discard', 'b2_dout'}
    assert hw['code/691bc61bec028d0a'] == ['g12_rtri'] or 'g12_rtri' in hw['code/691bc61bec028d0a']
    assert hw['code/e903c53751da5bb3'] == ['g12_depth'] and hw['code/4af078dad9100bc9'] == ['b3_front'] and hw['code/6a06918f9959eaaf'] == ['b3_layered']
    assert 'code/b350b6bfe17f3b02' not in hw and 'code/6126c706587cdf67' not in hw        # fs_pos / fs_min2: captured, never replayed alone


def test_unseen_forms_are_not_render_capture():
    assert T.classify(2559, ('R0', '#0x20', '#0x1'), 10).verdict in (T.V_OWN, T.V_HW, T.V_CAP)
    assert T.classify(2559, ('R0', '#0x20', '#0x1'), 4).verdict == 'other length'
    assert T.classify(10246, ('R0L', '#0x0', '#0x4', 'R0', '#0x10', 'R1', '#0x10'), 12).verdict in (T.V_OWN, T.V_HW)
    assert T.classify(10246, ('R0L', '#0x0', '#0x4', 'R0', '#0x10', 'R1', '#0x10'), 14).verdict == 'other length'
    v = T.classify(10246, ('R0L', '#0x0', '#0x4', 'R0', '#0x77', 'R1', '#0x10'), 12)
    assert v.verdict == 'other modifier'
    assert T.classify(99999, ('#0x0',), 4) is None


def test_census_first_instruction_flag_0x40():
    """every captured fragment program without derivatives / texture / tile functions has 0x40 in the flags word of its first register-writing instruction: 54 of 65 at the first one,
    the 10 others are exactly the programs with derivative (dfdx dfdy fwidth quad), texture (lod array 3d cube astc) or tile-function instructions (r2_t_wmask0 has no register write)"""
    first, other = 0, {}
    for name, p in SNAP.items():
        fi = None
        for k, line in enumerate(p['listing']):
            if line.startswith('<'):
                continue
            op, toks = instr(line)
            if len(toks) > 1 and re.match(r'^R\d', toks[0]) and toks[1].startswith('#'):
                if fi is None:
                    fi = k
                    if int(toks[1][1:], 0) & 0x40:
                        first += 1
                        break
                    other[name] = p['scenes'][0]
    assert first == 54 and len(other) == 10, (first, other)
    assert set(other.values()) == {'r2_f_dfdx', 'r2_f_dfdy', 'r2_f_fwidth', 'r2_f_quad', 'r_tex_lod', 'r_tex_array', 'r_tex_3d', 'r_tex_cube', 'r3_tex_astc_8x8', 'r2_tile_fn'}, other.values()
    # the 65th (r2_t_wmask0, write mask 0) has no register-writing instruction at all
    # the compiler puts the flag on the first instruction of every program that has neither derivatives nor textures (the only kind it can compile)
    for name in ('fs_min', 'fs_vary', 'fs_pos', 'fs_front', 'fs_layer'):
        item = REEMIT[name][0]
        op, toks = instr(SNAP[item]['listing'][0])
        assert int(toks[R.pattern(op, len(toks)).index('d') + 1][1:], 0) & 0x40


def test_record_writer_reproduces_every_captured_fragment_record():
    """frag/record.py code_record(main, pre) == the captured record, for all 65 captured fragment programs whose layout `split` accepts (the other two: a 2 KB program with a long preamble,
    a record with stale bytes: s1-design.md 1.2)"""
    if not CAP.available():
        pytest.skip('blob store absent')
    ok = 0
    for name, m in CAP.items().items():
        if 'pipeline/fs_code' in m['kinds'] and m['length'] <= 4096:
            try:
                pre, main = CAP.split(CAP.payload(name))
            except AssertionError:
                continue
            assert REC.code_record(main, pre) == CAP.payload(name), name
            ok += 1
    assert ok == 65


@needs_bb
@needs_glslang
def test_compiler_output_precedent_tiers(frag_bin):
    """re-emits: every instruction has render-capture precedent (they ARE the captures); S1b1 swizzle too; ten float ops and control flow list their unproven forms"""
    for name in REEMIT:
        t = compiled(name)['precedent']['tiers']
        assert set(t) <= {T.V_OWN, T.V_HW, T.V_CAP}, (name, t)
    assert set(compiled('vary_swizzle')['precedent']['tiers']) <= {T.V_OWN, T.V_HW, T.V_CAP}
    f10 = compiled('float10')['precedent']['tiers']
    assert sum(f10.values()) == compiled('float10')['ninstr'] and set(f10) <= {T.V_OWN} | {k for k in f10 if k.startswith('compute')}      # s2: float10 IS set 365: every form is an own program that passed
    for name in ('branch', 'loop'):
        assert any('E21.6' in u for u in compiled(name)['unproven']), 'control flow in a fragment program must be marked unproven in render'
    # fs_pos: its position forms (1028, 3320) are captures that never ran on their own
    pos = compiled('fs_pos')['precedent']['per_instruction']
    assert {r['tier'] for r in pos if r['text'].startswith(('op1028', 'op3320'))} == {T.V_CAP}
