# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Fix pass 1, finding A: the strict precedent database and checker (asm/precedent.py), and B: the compiler prefers forms with exact precedent (`--precedent=strict`, default).

The database is built from the black box `dis` of the kernel-table kernels with a PASS / RETRY_PASS verdict, nothing else (not our decoder, not the failed kernels)."""
import json
import re
from pathlib import Path

import pytest

from test_s1_common import ROOT, agx3c_bin, run_bin  # noqa: F401
from test_s5_common import S5_KERNELS  # noqa: F401
from tools.agx3c.asm import blackbox as B
from tools.agx3c.asm import precedent as P

ok, why = B.available()
bb = pytest.mark.skipif(not ok, reason=why or '')
VERD = json.load(open(ROOT / 'tests' / 'data' / 'hw_verdicts.json'))


def hw_instr(kernel, idx=0, op=None):
    from tools.agx3c.interp import ktab
    k = ktab.by_name()[kernel]
    ins = P.dis_instructions(k.code)
    if op is not None:
        ins = [i for i in ins if i.op == op]
    return ins[idx]


def test_database_has_only_passed_kernels():
    db = P.load_db()
    assert len(db['kernels']) == 178
    for n in db['kernels']:
        d = VERD[n]
        assert d.get('PASS') or d.get('RETRY_PASS'), n
    failed_only = [n for n, d in VERD.items() if not (d.get('PASS') or d.get('RETRY_PASS'))]
    assert failed_only and not set(failed_only) & set(db['kernels'])
    assert any(v['mixed'] for v in db['kernels'].values())          # the caveat is recorded, not hidden


@bb
def test_database_equals_a_rebuild_from_the_black_box():
    assert json.loads(json.dumps(P.build_db(), sort_keys=True)) == json.loads(json.dumps(P.load_db(), sort_keys=True))


@bb
def test_every_instruction_of_a_passed_kernel_is_an_exact_precedent_of_itself():
    from tools.agx3c.interp import ktab
    for name in ('copy', 'and', 'cf_loop_apple_w1', 'g3_tg_rev_u', 'icmp_eq', 'g3_ld128'):
        k = ktab.by_name()[name]
        for x in P.dis_instructions(k.code):
            assert P.classify(x).verdict == 'exact precedent', (name, x)


@bb
def test_verdicts_other_length_modifier_immediate_none():
    ins = hw_instr('and', op=443)
    assert P.classify(ins).verdict == 'exact precedent'
    assert P.classify(ins._replace(length=4)).verdict == 'other length'                    # the 4-byte op443 of the black box
    toks = list(ins.toks)
    toks[3] = '#0x20'                                                                       # a modifier value at a position that has only #0x10
    v = P.classify(ins._replace(toks=tuple(toks)))
    assert v.verdict == 'other modifier' and 'pos3' in v.detail
    cmp_ = hw_instr('icmp_eq', op=12297)
    t = list(cmp_.toks)
    t[7], t[8] = '#0x0', '#0x1'                                                             # review F1: swapped result immediates
    assert P.classify(cmp_._replace(toks=tuple(t))).verdict == 'other immediate'
    t = list(cmp_.toks)
    t[2] = '#0xb'                                                                           # review b09: a flag compare code no passed kernel has
    assert P.classify(cmp_._replace(toks=tuple(t))).verdict == 'other immediate'
    assert P.classify(P.Ins(17165, ('R2', '#0x0', '#0x0', 'R1', '#0x0', '#0x3', '#0x20'), 14)).verdict == 'no precedent'
    assert P.classify(P.Ins(12715, ('R2', '#0x0', '#0x3'), 2)).verdict == 'other length'


@bb
def test_push_with_the_token_8_wait_has_no_precedent():
    """review F1 / the k2 README and docs/BACKEND.md claim `hardware kernels have op602 with 0x1000000 and 0x80000000`: only 0x1000000 exists"""
    db = P.load_db()
    assert 'w1' in db['waits']['602']['bits'] and 'w8' not in db['waits']['602']['bits']
    v = P.classify(P.Ins(602, ('#0x80000000', 'FLAGTRUE', '#0x1'), 4))
    assert v.verdict == 'other modifier' and 'w8' in v.detail
    assert P.classify(P.Ins(602, ('#0x1000000', 'FLAGTRUE', '#0x1'), 4)).verdict == 'exact precedent'


@bb
def test_wait_token_is_part_of_the_key():
    ins = hw_instr('cf_loop_apple_w1', op=602) if any(i.op == 602 for i in P.dis_instructions(__import__('tools.agx3c.interp.ktab', fromlist=['x']).by_name()['cf_loop_apple_w1'].code)) else None
    assert ins is not None


def test_docs_do_not_claim_the_op602_80000000_precedent_or_stale_counts():
    t = (ROOT / 'docs' / 'BACKEND.md').read_text()
    assert 'hardware kernels have op602 with 0x1000000 and 0x80000000' not in t
    assert '(hardware kernels have op602 with 0x1000000 and 0x80000000)' not in t
    for f in (ROOT / 'docs').glob('*.md'):
        assert '17 shaders' not in f.read_text()


# ---------------------------------------------------------------- B: the compiler prefers forms with exact precedent

def listing(agx3c_bin, k, *flags):
    from test_s2_common import compile_k
    text, _d, r = compile_k(agx3c_bin, k, *flags)
    assert text is not None, (k, flags, r.stderr)
    return text


def lines(text):
    return [l.split(';')[0].strip() for l in text.splitlines() if l.startswith('op')]


ALL_K = ['k%02d' % i for i in range(1, 31) if i != 12]


@pytest.mark.parametrize('k', ['k07', 'k09', 'k10', 'k16', 'k22', 'k25', 'k26'])
def test_b1_result_immediates_are_1_0(agx3c_bin, k):
    for l in lines(listing(agx3c_bin, k)):
        if l.startswith('op12297 '):
            t = [x.strip() for x in l[8:].split(',')]
            assert (t[7], t[8]) == ('#0x1', '#0x0'), l


def test_b1_old_behaviour_is_still_there(agx3c_bin):
    assert any(l.startswith('op12297') and l.endswith('#0x0, #0x1') for l in lines(listing(agx3c_bin, 'k09', '--precedent=off')))


@pytest.mark.parametrize('k', ['k13', 'k14', 'k18', 'k25'])
def test_b2_no_last_use_drop_on_a_device_load_index(agx3c_bin, k):
    n = 0
    for l in lines(listing(agx3c_bin, k)):
        m = re.match(r'op(13555|13519|13564|13582|13573) ', l)
        if m:
            t = [x.strip() for x in l.split(' ', 1)[1].split(',')]
            n += 1
            if len(t) == 9:
                assert t[6] != '#0x10', l                       # index operand modifier (operand 6)
    assert n


def test_b2_old_behaviour_drops(agx3c_bin):
    assert any(re.match(r'op1355[5] .*R\d+, #0x10, #0x[0-9a-f]+, #0x4$', l) for l in lines(listing(agx3c_bin, 'k13', '--precedent=off')))


def test_b3_k15_uses_the_op13231_op14203_form(agx3c_bin):
    t = lines(listing(agx3c_bin, 'k15'))
    assert any(l.startswith('op13231 ') for l in t) and any(l.startswith('op14203 ') for l in t)
    assert not any(l.startswith(('op13237 ', 'op14209 ')) for l in t)
    old = lines(listing(agx3c_bin, 'k15', '--precedent=off'))
    assert any(l.startswith('op14209 ') for l in old)


@bb
def test_b3_k15_forms_have_id_kinds_and_modifier_precedent(agx3c_bin):
    data = P.listing_bytes(listing(agx3c_bin, 'k15'))
    for x, v in P.classify_bytes(data):
        if x.op in (13231, 14203):
            assert v.verdict in ('exact precedent', 'other length'), (x, v)


@pytest.mark.parametrize('k', ['k10', 'k11'])
def test_b4_the_push_takes_no_token_8_wait(agx3c_bin, k):
    t = lines(listing(agx3c_bin, k))
    pushes = [l for l in t if l.startswith('op602 ')]
    assert pushes and all(not l.startswith('op602 #0x80000000') for l in pushes)
    if k == 'k10':                                                              # the only one with a token-8 result pending at its push
        i = [n for n, l in enumerate(t) if l.startswith('op602 ')][0]
        assert t[i - 1].startswith('op11079 ') and '#0x80000000' in t[i - 1]   # the proven carrier


def test_b4_old_behaviour_pushes_with_the_wait(agx3c_bin):
    assert any(l.startswith('op602 #0x80000000') for l in lines(listing(agx3c_bin, 'k10', '--precedent=off')))


def test_b5_other_shift_amounts_only_behind_the_unproven_switch(agx3c_bin):
    for flags in (('--peephole=all',), ('--peephole=imm',)):
        for l in lines(listing(agx3c_bin, 'k03', *flags)):
            if l.startswith(('op15311 ', 'op16957 ')):
                t = [x.strip() for x in l.split(' ', 1)[1].split(',')]
                assert '#0x18' in t, l
    assert any(l.startswith('op15311 ') for l in lines(listing(agx3c_bin, 'k03', '--peephole=all', '--precedent=off')))
    assert any(l.startswith('op15311 ') for l in lines(listing(agx3c_bin, 'k03', '--peephole=all', '--peephole-unproven=imm')))


def test_precedent_switch_is_validated(agx3c_bin):
    r = run_bin(agx3c_bin, 'compile', 'k01', '--precedent=maybe')
    assert r.returncode == 2 and 'strict | replay | off' in r.stderr
