# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S7 skip jumps (--peephole=skip): `op482 #0x0, @L` right after the push of a nest 1 if scope, the label right in front of its pop: the arm is skipped when no lane enters it.
The shape is the one of the hardware kernel cf_jnone_fwd (PASS 3x). It costs one instruction per scope (perf only), so it is not part of `--peephole=all`; arms shorter than 4 instructions get none.
op595 (early return) is NOT implemented: see docs/BACKEND.md S7."""
import json
import shutil
from collections import defaultdict
from pathlib import Path

import pytest

from test_s1_common import agx3c_bin, run_bin  # noqa: F401
from tools.agx3c import fuzz7, glsl
from tools.agx3c.interp import decoder, ktab, runner, textasm
from tools.agx3c.interp import ops  # noqa: F401

D = Path(__file__).resolve().parent.parent / 'kernels' / 'glsl'
OUT = './scratch/agx3c-scratch-s7/pytest/skip'
pytestmark = pytest.mark.skipif(shutil.which('glslangValidator') is None, reason='glslangValidator not installed')


def build(extra):
    tag = '_'.join(e.strip('-') for e in extra).replace('=', '') if extra else 'plain'
    st, msg, n = glsl.compile_glsl(str(D / 'h17_skip.comp'), OUT + '/' + tag, 8, extra=extra)
    assert st == 'ok', (st, msg)
    return Path(OUT + '/' + tag + '/h17_skip.agx3s'), json.loads(Path(OUT + '/' + tag + '/h17_skip.json').read_text())


def run_inputs(text, d, inp):
    c = d['cfg']
    cfg = ktab.Cfg(grid=tuple(c['grid']), local=tuple(c['local']), nbuf=c['nbuf'], nin=c['nin'], nout=c['nout'], slot_off={})
    exp = [ktab.SENTINEL] * c['nout']
    for i in range(64):
        a = inp[i]
        if a > 0xfffffff0:
            x = (a * 3 + 7) & 0xffffffff
            x ^= x >> 3
            x = (x * 5) & 0xffffffff
            exp[i] = (x + 1) & 0xffffffff
    k = ktab.Kernel(0, 'h17', 0, 0, b'', inp, exp, cfg)
    m = runner.setup(k, strict=True, prog=textasm.load(text))
    m.run()
    return runner.out_words(m, c['nout']), exp, m


def test_default_and_all_have_no_skip(agx3c_bin):
    for extra in ([], ['--peephole=all']):
        p, _ = build(extra)
        assert 'op482' not in p.read_text()


def test_skip_jump_shape_and_both_outcomes(agx3c_bin):
    p, d = build(['--peephole=cmp,skip'])
    t = p.read_text()
    lines = [ln for ln in t.splitlines() if ln.startswith('op') or ln.endswith(':')]
    k = next(i for i, ln in enumerate(lines) if ln.startswith('op482'))
    assert lines[k - 1].startswith('op602 #0x0, FLAG0, #0x1') and lines[k].startswith('op482 #0x0, @L')
    lab = lines[k].split('@')[1]
    assert lines[lines.index(lab + ':') + 1].startswith('op597') and lines.index(lab + ':') > k
    for inp, what in (([0] * 72, 'no lane enters: the jump is taken'), ([0xffffffff if i % 7 == 3 else i for i in range(72)], 'some lanes enter: the jump falls through'),
                      ([0xffffffff] * 72, 'every lane enters')):
        got, exp, m = run_inputs(t, d, inp)
        assert got == exp, what
        assert not m.violations
    # the shape of the hardware kernel: 602 nest 1 followed directly by 482
    hw = ktab.by_name()['cf_jnone_fwd']
    ids = [i.op for i in decoder.decode(hw.code)]
    assert ids[ids.index(482) - 1] == 602


def test_validator_refuses_a_jump_to_anywhere_else(agx3c_bin):
    p, _ = build(['--peephole=cmp,skip'])
    lines = p.read_text().splitlines()
    k = next(i for i, ln in enumerate(lines) if ln.startswith('L') and ln.endswith(':'))
    bad = lines[:k - 1] + [lines[k], lines[k - 1]] + lines[k + 1:]            # the label one instruction earlier
    f = Path(OUT) / 'bad.agx3s'
    f.write_text('\n'.join(bad) + '\n')
    r = run_bin(agx3c_bin, 'validate', f)
    assert r.returncode != 0 and 'op482' in (r.stdout + r.stderr), r.stdout + r.stderr


def test_fuzz_with_skip_jumps(agx3c_bin, monkeypatch):
    monkeypatch.setenv('AGX3C_FUZZ7_KEEP', '1')
    t = fuzz7.run(0, 300, OUT + '/fuzz', jobs=8, flags=['--peephole=all', '--peephole=skip'])
    n482 = 0
    for p in Path(OUT + '/fuzz').glob('**/*.agx3s'):
        n482 += p.read_text().count('op482')
    print('\nfuzz7 300 programs with --peephole=all,skip: %d compiled, %d refused, %d mismatches' % (t['ok'], t['refused_total'], len(t['mismatch'])))
    assert t['mismatch'] == [] and t['ok'] >= 240 and t['abort'] == 0 and n482 > 0
