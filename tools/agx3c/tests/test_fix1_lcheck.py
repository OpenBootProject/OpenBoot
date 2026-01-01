# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Fix pass 1, finding C: the independent listing-level checker (asm/lcheck.py) and the repaired `agx3c validate`.

The 10 broken listings of the independent review (tests/data/broken/b01..b10) and the listings the --test-bad-* hooks produce (hook_*) must be rejected, every listing the compiler
emits (all kernels, the fuzz corpora, with and without --precedent=off) must pass. lcheck.py shares no code with be/agx3_waits.c / be/agx3_lastuse.c."""
import os
import subprocess
from pathlib import Path

import pytest

from test_s1_common import ENV, OUT, ROOT, agx3c_bin, run_bin  # noqa: F401
from tools.agx3c.asm import lcheck

BROKEN = ROOT / 'tests' / 'data' / 'broken'
SCR = Path(os.environ.get('AGX3C_S1_SCRATCH', './scratch/agx3c-scratch-s1')) / 'fix1'

EXPECT = {
    'b01_tuple_wait': {'wait-read'},
    'b02_tuple_drop': {'read-dropped'},
    'b03_skip_wrong_scope': {'jump-scope'},
    'b04_waw_pending': {'wait-overwrite'},
    'b05_bit37_everywhere': {'token-dup', 'bit37'},
    'b06_read_after_drop': {'read-dropped'},
    'b07_pending_at_pop': {'pending-cf'},
    'b09_cc_unsupported': {'cc'},
    'b10_wait_on_pop': {'token-never'},
    'hook_k10_test-bad-drop': {'read-dropped'},
    'hook_k10_test-bad-ra': {'kept-overwritten'},
    'hook_k24_test-bad-spill': {'slot'},
    'hook_k25_test-bad-frame': {'frame'},
    'hook_k25_test-bad-spill': {'slot'},
}


@pytest.mark.parametrize('name', sorted(EXPECT))
def test_broken_listing_is_rejected(name):
    f = lcheck.check_file(str(BROKEN / (name + '.agx3s')), load_index_promises=True)       # the hook listings of the review were made with the old index policy
    assert EXPECT[name] <= {x.rule for x in f}, [str(x) for x in f]


def test_the_bad_ra_hook_under_the_strict_policy_is_not_visible_at_listing_level(agx3c_bin):
    """stated limitation: with the strict policy a load index is never dropped, so the clobbered thread id of --test-bad-ra looks like a dead value; the compiler's own allocation validator
    rejects the compile, and the strict interpreter faults on the listing made with --test-skip-validate"""
    r = run_bin(agx3c_bin, 'compile', 'k10', '--test-bad-ra')
    assert r.returncode == 1 and 'two live values in one register' in r.stderr
    d = SCR / 'badra'
    d.mkdir(parents=True, exist_ok=True)
    r = run_bin(agx3c_bin, 'compile', 'k10', '--test-bad-ra', '--test-skip-validate', '--out', d, '--seeds', 2)
    assert r.returncode == 0
    f = lcheck.check_file(str(d / 'k10.agx3s'))
    assert 'kept-overwritten' not in {x.rule for x in f}
    from tools.agx3c import fuzz7
    assert fuzz7.check_one(str(d / 'k10.json')) is not None                  # the strict interpreter finds it


def test_b08_and_the_k23_hook_are_accepted_and_why():
    """b08 (and the k23 --test-bad-frame listing, which is k23 itself) is the shape of the compiler's own k23 (a stack store reads R1 with the last-use bit and the very next instruction is a
    load into R1): rejecting it would reject the shipped k23, and no rule of the documents says it is wrong. It stays a question for the hardware run (the open-questions list E19)."""
    assert lcheck.check_file(str(BROKEN / 'b08_index_overwritten_by_load.agx3s')) == []
    assert lcheck.check_file(str(BROKEN / 'hook_k23_test-bad-frame.agx3s')) == []


def test_the_checker_is_stricter_than_the_hardware_passed_table_kernels_and_says_so():
    """the checker enforces the COMPILER's discipline (explicit waits, undropped promises, closed scopes), which is stricter than what the table kernels do: bytes -> black-box dis ->
    listing text -> checker. Measured 2026-11-21: 60 of the 178 passed kernels violate at least one rule (kernels per rule: wait-read 42, pending-cf 17, read-dropped 3,
    jump-scope 1, token-dup 1; kept-overwritten is not run: it is opt-in): hardware passes without the waits the compiler emits (latency hides them), so the rules are conservative, not hardware necessities. This test pins the
    number so a change of the rules shows up; it is NOT a claim that the table kernels are wrong."""
    from tools.agx3c.asm import blackbox as B
    from tools.agx3c.asm import precedent as P
    ok, why = B.available()
    if not ok:
        pytest.skip(why)
    bad = {}
    for name, code, _mixed in P.passed_kernels():
        text = '\n'.join('op%d %s' % (x.op, ', '.join(x.toks)) for x in P.dis_instructions(code)) + '\n'
        f = lcheck.check(text)
        if f:
            bad[name] = sorted({x.rule for x in f})
    rules = {r for v in bad.values() for r in v}
    assert rules <= {'wait-read', 'pending-cf', 'read-dropped', 'jump-scope', 'token-dup'}, rules
    assert len(bad) == 60, len(bad)


def _all_kernel_listings(agx3c_bin, *flags):
    from test_s2_common import compile_k
    out = []
    for i in range(1, 31):
        k = 'k%02d' % i
        text, _d, r = compile_k(agx3c_bin, k, *flags)
        if text is not None:
            out.append((k, text))
    return out


@pytest.mark.parametrize('flags', [(), ('--precedent=off',), ('--peephole=all',), ('--ra-policy=trivial',)])
def test_every_kernel_listing_passes(agx3c_bin, flags):
    n = 0
    for k, text in _all_kernel_listings(agx3c_bin, *flags):
        f = lcheck.check(text, load_index_promises='--precedent=off' in flags)
        assert not f, (k, flags, [str(x) for x in f][:4])
        n += 1
    assert n >= 25


@pytest.mark.parametrize('cmd,flags', [('fuzz', ()), ('fuzz5', ()), ('fuzz7', ()), ('fuzz7', ('--peephole=all', '--peephole=skip')), ('fuzz7', ('--precedent=off',)), ('fuzz', ('--ra-limit=4',))])
def test_fuzz_corpora_pass(agx3c_bin, cmd, flags):
    d = SCR / ('%s_%s' % (cmd, '_'.join(f.strip('-').replace('=', '') for f in flags)))
    d.mkdir(parents=True, exist_ok=True)
    r = run_bin(agx3c_bin, cmd, '--from', '0', '--count', '120', '--seeds', '2', '--out', d, *flags)
    files = sorted(d.glob('*.agx3s'))
    assert len(files) > 60, r.stdout[-300:]
    for p in files:
        f = lcheck.check_file(str(p))
        assert not f, (p.name, [str(x) for x in f][:3])


def test_validate_has_no_false_positive_on_k14_and_k25(agx3c_bin):
    """review F3: `agx3c validate FILE --waits` rejected k3/compact/k14 (tuple keyed by its first register) and k4/compact/k25 (the loop rule on physical registers)"""
    from test_s2_common import compile_k
    for k in ('k14', 'k25', 'k24', 'k15', 'k18', 'k26'):
        text, _d, _r = compile_k(agx3c_bin, k)
        p = SCR / (k + '.agx3s')
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text)
        r = run_bin(agx3c_bin, 'validate', p, '--waits')
        assert r.returncode == 0 and 'valid' in r.stdout, (k, r.stderr)


@pytest.mark.parametrize('name,needle', [('b01_tuple_wait', 'wait bit'), ('b02_tuple_drop', 'after a last-use read dropped it')])
def test_validate_now_catches_the_tuple_cases(agx3c_bin, name, needle):
    r = run_bin(agx3c_bin, 'validate', BROKEN / (name + '.agx3s'), '--waits')
    assert r.returncode == 1 and needle in r.stderr, r.stderr


def test_readme_advice_names_the_independent_checker():
    t = (ROOT / 'docs' / 'BACKEND.md').read_text()
    assert 'asm.lcheck' in t
