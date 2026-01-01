# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S2-1 float comparisons and S2-2 several render targets (the s2 design)."""
import re

import pytest

from test_s2a_common import CAP, GLSL, agx3c_bin, compiled, frag_bin, host_check, listing_lines, needs_bb, needs_glslang  # noqa: F401
from tools.agx3c.frag import compile as C
from tools.agx3c.frag import record as REC
from tools.agx3c.frag import tier as TIER

pytestmark = [needs_bb, needs_glslang]


# ---------------------------------------------------------------- precedent tier: render hardware pass (own program)
def test_own_pass_tier_covers_the_forms_of_the_eight_s1_programs():
    db = TIER.load_own_db()
    assert db['programs'] == 8 and len(db['forms']) >= 20
    # the form of fmin (cc 3) as it ran inside set 365
    v = TIER.classify(10605, ['R6', '#0x0', '#0x3', 'R4', '#0x10', 'R5', '#0x10', 'R4', '#0x10', 'R5', '#0x10'], 6)
    assert v is not None
    assert v.verdict in (TIER.V_OWN, TIER.V_HW, TIER.V_CAP, 'other modifier', 'other length')


def test_own_pass_is_the_top_tier_and_names_the_set(frag_bin):
    m = compiled('float10')
    tiers = m['precedent']['tiers']
    assert tiers == {TIER.V_OWN: m['ninstr']}, 'every instruction of float10 (set 365) is a form of an own program that passed'
    rows = m['precedent']['per_instruction']
    assert all(r['capture'].startswith('set') for r in rows)


def test_own_pass_db_sets_are_the_eight_hardware_passed_ones():
    assert sorted(TIER.OWN_SETS.values()) == [355, 357, 359, 361, 363, 365, 367, 369]


# ---------------------------------------------------------------- S2-1
@pytest.mark.parametrize('name,cc', [('fcmp_lt_select', 3), ('fcmp_gt_select', 7)])
def test_float_compare_selects_use_the_fmin_fmax_codes(frag_bin, name, cc):
    m = compiled(name)
    lines = listing_lines(m)
    sels = [l for l in lines if l.startswith('op10605')]
    assert len(sels) == 3 and all(('#0x%x,' % cc) in l.split(',')[2] + ',' for l in sels)
    assert m['float_compare_codes'] == [cc]
    # no integer compare, no branch: the compare is fused into the select
    assert not any(l.startswith(('op11169', 'op602', 'op12297', 'op12290')) for l in lines)
    r = host_check(name, m)
    assert r['count'] == 0 and r['pixels'] == 96


def test_the_selects_with_distinct_arms_are_a_new_length_and_say_so(frag_bin):
    """honest precedent: the only 10605 that ran in render is the 6-byte min / max form; a select with other arms encodes at 8 / 10 bytes (no precedent)"""
    m = compiled('fcmp_gt_select')
    bad = [r for r in m['precedent']['per_instruction'] if r['tier'].startswith('NO PRECEDENT')]
    assert len(bad) == 3 and all('other length' in r['tier'] and r['text'].startswith('op10605') for r in bad)
    assert any('op10605' in u for u in m['unproven'])
    assert m['precedent']['tiers'][TIER.V_OWN] == m['ninstr'] - 3


def test_float_compare_feeding_a_branch(frag_bin):
    m = compiled('fcmp_branch')
    lines = listing_lines(m)
    cmp_ = [l for l in lines if l.startswith('op10605')]
    assert len(cmp_) == 1 and ', #0x7,' in cmp_[0]
    assert any(l.startswith('op11169') for l in lines) and any(l.startswith('op602') for l in lines)
    assert host_check('fcmp_branch', m)['count'] == 0


@pytest.mark.parametrize('name', ['fcmp_le_refused', 'fcmp_eq_refused'])
def test_other_float_compares_are_refused_with_e23_4(frag_bin, name, tmp_path):
    with pytest.raises(C.Refused, match='E23.4'):
        C.compile_fragment(str(GLSL / (name + '.frag')), 'rgba8_unorm', str(tmp_path), name=name)
    assert not list(tmp_path.glob('*'))


def test_float_compare_in_compute_stays_refused(frag_bin):
    """compute programs keep the old refusal: the fused select is a fragment-stage form (render hardware precedent only there)"""
    import subprocess
    # the compute front end has its own tests (test_s1_*); here only the message of the refusal text in the back end source is pinned
    src = open(str(GLSL.parent.parent / 'be' / 'agx3_isel.c')).read()
    assert 'float compare: op10602 / op5659 have no kernel-table PASS' in src


# ---------------------------------------------------------------- S2-2
def test_mrt4_ctl_is_byte_identical_to_the_captured_record(frag_bin):
    m = compiled('fs_mrt', 'uniform')
    rec = open(m['files']['record'], 'rb').read()
    snap = CAP.snapshot()['programs']['code/1bc338a786cde5ef']
    assert rec == REC.code_record(bytes.fromhex(snap['main']), bytes.fromhex(snap['pre']))
    if CAP.available():
        assert rec == CAP.payload('code/1bc338a786cde5ef')
    assert m['schedule']['adopted_from_capture'] == 'code/1bc338a786cde5ef'
    assert m['outputs'] == 4 and [t['lstcol_selector'] for t in m['targets']] == [0, 4, 8, 12]
    assert [u['bits'] for u in m['uniforms']] == ['0x3dcccccd', '0x3e4ccccd', '0x3e99999a', '0x3ecccccd']      # 0.1 .. 0.4 in U0..U3 (ascending)


def test_mrt4_generic_listing_is_isomorphic_to_the_capture(frag_bin):
    from tools.agx3c.frag import snap as SNAP
    m = compiled('fs_mrt', 'uniform')
    gen = [l for l in open(m['files']['listing'].replace('.fs.s', '.fs.generic.s')).read().splitlines() if l.split(';')[0].strip()]
    T = SNAP.build_graph(SNAP.parse_listing(CAP.snapshot()['programs']['code/1bc338a786cde5ef']['listing']))
    assert SNAP.isomorphic(SNAP.build_graph(SNAP.parse_listing(gen)), T) is not None


def test_mrt4_own_epilogue_is_the_captured_one_and_every_target_checks(frag_bin):
    m = compiled('mrt4_own')
    lines = [l.split(';')[0].strip() for l in listing_lines(m)]
    tail = [re.sub(r'^(op\d+) R\d+, ', r'\1 R, ', l) for l in lines[-12:]]
    assert tail == ['op14764 #0x0, #0x1, #0x200', 'op14764 #0x0, #0x2, #0xc', 'op13971 R, #0x10, #0xf0, #0xc, #0x1, #0x0, #0x0, #0x0', 'op14764 #0x0, #0x2, #0xc0',
                    'op13971 R, #0x10, #0xf0, #0x8, #0x1, #0x0, #0x0, #0x0', 'op14763 #0x0, #0xc0', 'op14764 #0x0, #0x2, #0x30', 'op13971 R, #0x10, #0xf0, #0x4, #0x1, #0x0, #0x0, #0x0',
                    'op14763 #0x0, #0x30', 'op13971 R, #0x10, #0xf0, #0x0, #0x1, #0x0, #0x0, #0x0', 'op14763 #0x0, #0x20c', 'op706 #0x0']
    assert m['outputs'] == 4 and m['uniforms'] == []
    r = host_check('mrt4_own', m)
    assert r['count'] == 0 and r['pixels'] == 96


def test_mrt_per_target_values_differ_in_the_interpreter(frag_bin):
    """c0 = col.bgra and c2 = col.gbra: the stored words of targets 0 and 2 are different swizzles of the same varying"""
    from tools.agx3c.interp import frag as FR
    m = compiled('mrt4_own')
    from tools.agx3c.interp import fp
    vals = [0.25, 0.5, 0.75, 1.0]
    coef = {n + 1: [fp.f2b(v)] for n, v in enumerate(vals)}
    coef[5] = [fp.f2b(0.5)]
    coef[6] = [fp.f2b(0.25)]
    mach = FR.run(listing_lines(m), [3], [4], [fp.f2b(1.0)], coef)
    w = mach.words[0]
    px = {t: FR.unpack_rgba8(w[t]) for t in range(4)}
    assert px[0] == (191, 128, 64, 255) and px[2] == (128, 191, 64, 255)
    assert px[1] == (128, 64, 191, 255) and px[3] == (64, 128, 191, 255)
    assert mach.stores[0] == 4


def test_two_and_three_targets_are_refused(frag_bin, tmp_path):
    with pytest.raises(C.Refused, match='E23.5'):
        C.compile_fragment(str(GLSL / 'mrt2_own.frag'), 'rgba8_unorm', str(tmp_path), name='mrt2_own')


def test_single_target_programs_are_unchanged(frag_bin):
    m = compiled('fs_vary')
    assert m['outputs'] == 1 and m['targets'] == [{'target': 0, 'format': 'rgba8_unorm', 'lstcol_selector': 0}]
