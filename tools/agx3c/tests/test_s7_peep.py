# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S7 peepholes (be/agx3_peep.c), each behind a switch, default OFF:
  --peephole=cmp,imm,cse|all           shapes with a hardware-passed precedent (census below: id + operand kinds, and the condition code of the flag compares)
  --peephole-unproven=imm,mod|all      shapes WITHOUT precedent (op17165, op12591, fneg / fabs as source modifiers of fmul / ffma): never on by default
Not done (docs/BACKEND.md S7): skip jumps (op482 after a push), op595 early return: no switch exists, see the S7 report.
Every kernel under every switch set is compared with the C reference on the strict interpreter; the instruction-count table is pinned."""
import json
import subprocess
from collections import defaultdict
from pathlib import Path

import pytest

from test_s1_common import ENV, agx3c_bin, run_bin  # noqa: F401
from tools.agx3c import fuzz7
from tools.agx3c.interp import decoder, ktab, textasm

SCRATCH = Path('./scratch/agx3c-scratch-s7/pytest/peep')
K = ['k%02d' % i for i in list(range(1, 12)) + list(range(13, 31))]       # k12 is refused by default (loop in a loop: no precedent)
SETS = {'base': [], 'proven': ['--peephole=all'], 'all': ['--peephole=all', '--peephole-unproven=all'],
        'off_base': ['--precedent=off'], 'off_proven': ['--precedent=off', '--peephole=all'], 'off_all': ['--precedent=off', '--peephole=all', '--peephole-unproven=all']}
_cache = {}


def compile_set(binary, k, name):
    key = (k, name)
    if key not in _cache:
        d = SCRATCH / name
        d.mkdir(parents=True, exist_ok=True)
        r = run_bin(binary, 'compile', k, '--out', d, '--seeds', 6, *SETS[name])
        if r.returncode:
            _cache[key] = (None, r)
        else:
            _cache[key] = (d / (k + '.agx3s'), r)
    return _cache[key]


def count(path):
    return sum(1 for ln in path.read_text().splitlines() if ln.startswith('op'))


# instruction counts of k01..k11 (compact policy): base, with the proven peepholes, with everything. TABLE = the default (--precedent=strict, fix pass 1): k03 keeps its `op15311` shift only
# behind the unproven switch (the amount 7 is not 24), k10 has the carrier in front of its push. TABLE_OFF = the numbers of stages S1..S7 (`--precedent=off`).
TABLE = {
    'k01': (4, 4, 4), 'k02': (6, 6, 6), 'k03': (13, 13, 11), 'k04': (20, 16, 16), 'k05': (13, 13, 13), 'k06': (11, 11, 11), 'k07': (11, 11, 11),
    'k08': (10, 8, 8), 'k09': (20, 18, 18), 'k10': (19, 17, 17), 'k11': (24, 21, 21),
}
TABLE_OFF = {
    'k01': (4, 4, 4), 'k02': (6, 6, 6), 'k03': (13, 12, 11), 'k04': (20, 16, 16), 'k05': (13, 13, 13), 'k06': (11, 11, 11), 'k07': (11, 11, 11),
    'k08': (10, 8, 8), 'k09': (20, 18, 18), 'k10': (18, 16, 16), 'k11': (24, 21, 21),
}


@pytest.mark.parametrize('k', sorted(TABLE))
def test_instruction_counts(agx3c_bin, k):
    got = tuple(count(compile_set(agx3c_bin, k, n)[0]) for n in ('base', 'proven', 'all'))
    print('\n%s: base %d, proven peepholes %d, all %d' % ((k,) + got))
    assert got == TABLE[k]


@pytest.mark.parametrize('k', sorted(TABLE_OFF))
def test_instruction_counts_precedent_off(agx3c_bin, k):
    got = tuple(count(compile_set(agx3c_bin, k, n)[0]) for n in ('off_base', 'off_proven', 'off_all'))
    assert got == TABLE_OFF[k]


@pytest.mark.parametrize('name', ['proven', 'all', 'off_proven'])
@pytest.mark.parametrize('k', K)
def test_every_kernel_matches_the_reference_under_the_peepholes(agx3c_bin, k, name):
    p, r = compile_set(agx3c_bin, k, name)
    assert p is not None, r.stderr
    assert fuzz7.check_one(str(p)[:-6] + '.json', nseeds=6) is None


KP = ['k%02d' % i for i in list(range(1, 12)) + list(range(13, 23))]       # S1..S5 kernels


def verdicts(binary, name, kernels=KP):
    """{kernel: [(Ins, Verdict)]} from the strict precedent database (black box dis of the bytes of the listing)"""
    from tools.agx3c.asm import blackbox as B
    from tools.agx3c.asm import precedent as P
    ok, why = B.available()
    if not ok:
        pytest.skip(why)
    return {k: P.classify_bytes(P.listing_bytes(compile_set(binary, k, name)[0].read_text())) for k in kernels}


def test_proven_peepholes_emit_only_forms_with_a_precedent_of_id_and_kinds_and_immediates(agx3c_bin):
    """(rewritten, fix pass 1: the old test compared id + operand kinds + cc of a census that came from our own decoder) every instruction under --peephole=all has a precedent of its
    id and kinds, and no semantic immediate (condition codes, shift amounts, result immediates) that no passed kernel has"""
    vs = verdicts(agx3c_bin, 'proven')
    seen = set()
    for k, rows in vs.items():
        for x, v in rows:
            seen.add(x.op)
            assert v.verdict != 'no precedent', (k, x, v)
            assert not v.also_immediate and v.verdict != 'other immediate', (k, x, v)
    assert 11169 in seen
    assert not any(x.op in (15311, 16957) for x, _ in vs['k03'])          # k03's amount is 7: only behind the unproven switch (the sign extensions of k18 use the amount 24: exact precedent)


def test_unproven_forms_exist_only_behind_their_switch(agx3c_bin):
    vp, vb, va = verdicts(agx3c_bin, 'proven'), verdicts(agx3c_bin, 'base'), verdicts(agx3c_bin, 'all')
    ops = lambda vs: {x.op for rows in vs.values() for x, _ in rows}
    none_all = sorted({x.op for rows in va.values() for x, v in rows if v.verdict == 'no precedent'})
    print('\nNO HARDWARE PRECEDENT (only with --peephole-unproven): ids %s' % none_all)
    assert not (ops(vb) | ops(vp)) & {17165, 12591}
    assert 17165 in none_all                                     # k03's `a >> 3` becomes an immediate shift
    assert set(none_all) <= {17165, 12591}
    assert 15311 in ops(va)                                      # the amount 7 of k03 appears only with the unproven switch
    # with the old behaviour the proven switch emits it
    assert 15311 in ops(verdicts(agx3c_bin, 'off_proven'))


def test_defaults_are_off_and_the_switch_names_are_checked(agx3c_bin):
    p, _ = compile_set(agx3c_bin, 'k03', 'base')
    assert 'op15311' not in p.read_text() and 'op17165' not in p.read_text()
    r = run_bin(agx3c_bin, 'compile', 'k03', '--peephole=bogus')
    assert r.returncode == 2 and 'unknown peephole' in r.stderr
    r = run_bin(agx3c_bin, 'compile', 'k03', '--peephole=mod')                 # a no-precedent peephole cannot be switched on through the proven switch
    assert r.returncode == 2


def test_fuzz_corpus_under_the_peepholes(agx3c_bin):
    for flags in (['--peephole=all'], ['--peephole=all', '--peephole-unproven=all']):
        t = fuzz7.run(0, 150, str(SCRATCH / ('fz_' + '_'.join(f.strip('-') for f in flags).replace('=', ''))), jobs=8, flags=flags)
        print('\nfuzz7 150 programs under %s: %d compiled, %d refused, %d mismatches' % (flags, t['ok'], t['refused_total'], len(t['mismatch'])))
        assert t['mismatch'] == [] and t['ok'] >= 120 and t['abort'] == 0


def test_register_register_flag_compare_is_emitted_with_hardware_condition_codes(agx3c_bin):
    """no kernel k01..k30 has a compare of two registers feeding a flag; the fuzz corpus does: op11170 with cc c / d / e only (the codes cf_cmp_*, cf_loop_* show)"""
    ccs = {11170: {0xc, 0xd, 0xe}}
    d = SCRATCH / 'fz11170'
    fuzz7.run_range(0, 200, str(d), 4, flags=['--peephole=all'])
    seen = defaultdict(int)
    for p in d.glob('*.agx3s'):
        for ins in textasm.load(p.read_text()):
            if ins.op == 11170:
                seen[ins.ops[2][1]] += 1
    print('\nop11170 in 200 fuzz programs, by cc: %s (hardware: %s)' % (dict(seen), sorted(ccs[11170])))
    assert sum(seen.values()) > 0 and set(seen) <= ccs[11170]
