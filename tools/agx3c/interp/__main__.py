# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""python3 -m tools.agx3c.interp run <kernel> [--strict] [--trace] [--words N]
   python3 -m tools.agx3c.interp list
   python3 -m tools.agx3c.interp text FILE --grid X[,Y,Z] --local X[,Y,Z] [--tgmem N] [--in W,W,...] [--words N] [--strict] [--trace]

`run` executes a kernel of the project's kernel table (win/gpu/agxkmd/core/agx_ktab_data.h) and prints its output words next to the expected ones. `text` runs a text program (opNNNNN lines
and the assembler's friendly lines, see textasm.py) with buffer 0 = the --in words and buffer 1 = the out region (sentinel 0xdeadbeef). --trace prints one line per executed
instruction: pc, simdgroup, instruction, execution mask before / after, mask stack (nest:saved mask), register writes (active lanes' values)."""
import argparse
import sys

from . import ktab, runner, textasm
from .errors import InterpError


def tr_print(d):
    stack = ' '.join('%d:%08x' % s for s in d['stack'])
    print('g%s s%d pc=%-5d %-10s %-70s mask %08x -> %08x stack[%s] %s' % ('.'.join(map(str, d['group'])), d['simd'], d['pc'], d['name'], d['insn'], d['mask_before'], d['mask'], stack, ' '.join(d['writes'])))


def tuple3(s):
    v = [int(x) for x in s.split(',')]
    return tuple(v + [1] * (3 - len(v)))


def report(m, out, nout, expected, k, strict):
    for i in range(nout):
        e = ('  expected %08x%s' % (expected[i], '' if out[i] == expected[i] else '  <-- differs')) if expected is not None else ''
        print('out[%d] = %08x%s' % (i, out[i], e))
    if strict:
        if m.violations:
            print('STRICT: %d read(s) after a last-use read:' % len(m.violations))
            seen = set()
            for v in m.violations:
                key = (v.pc, v.reg, v.drop_pc)
                if key not in seen:
                    seen.add(key)
                    print('  ', v)
        else:
            print('STRICT: no read after a last-use read')


def main(argv=None):
    ap = argparse.ArgumentParser(prog='python3 -m tools.agx3c.interp')
    sub = ap.add_subparsers(dest='cmd', required=True)
    r = sub.add_parser('run')
    r.add_argument('kernel')
    r.add_argument('--strict', action='store_true')
    r.add_argument('--trace', action='store_true')
    r.add_argument('--words', type=int)
    sub.add_parser('list')
    t = sub.add_parser('text')
    t.add_argument('file')
    t.add_argument('--grid', type=tuple3, default=(64, 1, 1))
    t.add_argument('--local', type=tuple3, default=(64, 1, 1))
    t.add_argument('--tgmem', type=int, default=0)
    t.add_argument('--in', dest='inp', default='')
    t.add_argument('--words', type=int, default=64)
    t.add_argument('--strict', action='store_true')
    t.add_argument('--trace', action='store_true')
    a = ap.parse_args(argv)
    if a.cmd == 'list':
        for k in ktab.load():
            print(k.idx, k.name)
        return 0
    try:
        if a.cmd == 'run':
            ks = ktab.by_name()
            if a.kernel not in ks:
                print('unknown kernel %r (python3 -m tools.agx3c.interp list)' % a.kernel, file=sys.stderr)
                return 2
            k = ks[a.kernel]
            m, out = runner.run_kernel(k, strict=a.strict, trace=tr_print if a.trace else None)
            report(m, out, a.words or k.nout, k.exp, k, a.strict)
            wrong, first, stray = runner.compare(k, out)
            print('%s: %d of %d words differ from the hardware-checked expectation, %d stray' % (k.name, wrong, k.nout, stray))
            return 0 if wrong == 0 and stray == 0 else 1
        prog = textasm.load(open(a.file).read())
        words = [int(x, 0) for x in a.inp.split(',')] if a.inp else list(range(64))
        k = ktab.Kernel(0, a.file, 0, 0, b'', (words + [0] * 64)[:max(64, len(words))], [0] * a.words, ktab.Cfg(grid=a.grid, local=a.local, tgmem=a.tgmem, nin=len(words), nout=a.words))
        m, out = runner.run_kernel(k, strict=a.strict, trace=tr_print if a.trace else None, prog=prog)
        report(m, out, a.words, None, k, a.strict)
        return 0
    except InterpError as e:
        print('%s: %s' % (type(e).__name__, e), file=sys.stderr)
        return 3


if __name__ == '__main__':
    sys.exit(main())
