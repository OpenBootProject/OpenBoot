#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""summarize.py DIR [DIR2] : parse the per-test .out/.err files of run_winetests.ps1 (same rules as its Parse-Output) and print a table.
With two dirs (hw, warp) it adds a comparison column.   summarize.py --selftest  checks the parser on sample/."""
import os, re, sys, glob

SUM = re.compile(r'(\d+) tests executed \((\d+) marked as todo, (\d+) as flaky, (\d+) failures?\), (\d+) skipped')
ADP = re.compile(r'WINETESTS-ADAPTER: (.*?) vid=(\w+) did=(\w+) warp=(\d)')
REM = re.compile(r'887a0005|887a0006|887a0007|DEVICE_REMOVED|DEVICE_HUNG|DEVICE_RESET', re.I)

def parse(text, warp_mode, timeout=False):
    r = dict(run=0, todo=0, fail=0, skip=0, summary=False, exc='unhandled exception' in text, adapter='', warp='', removed=bool(REM.search(text)))
    m = SUM.search(text)
    if m:
        r.update(run=int(m[1]), todo=int(m[2]), fail=int(m[4]), skip=int(m[5]), summary=True)
    else:
        r['fail'] = text.count('Test failed:')
    if 'WINETESTS-ADAPTER: none' in text:
        r.update(adapter='none', warp='1')
    else:
        m = ADP.search(text)
        if m: r.update(adapter=m[1], warp=m[4])
    crashed = timeout or r['exc'] or not r['summary']
    v = 'CRASH' if crashed else 'FAIL' if r['fail'] else 'SKIP' if (r['run'] == 0 and r['skip']) else 'PASS'
    if not warp_mode and r['warp'] != '0': v += '/NOT-OUR-ADAPTER'
    r.update(crashed=crashed, verdict=v)
    return r

def load(d):
    warp = os.path.basename(os.path.normpath(d)) == 'warp'
    res = {}
    for f in sorted(glob.glob(os.path.join(d, '*.out'))):
        t = os.path.basename(f)[:-4]
        text = open(f, errors='replace').read()
        e = f[:-4] + '.err'
        if os.path.exists(e): text += '\n' + open(e, errors='replace').read()
        res[t] = parse(text, warp)
    return res

def table(res, other=None):
    print('%-9s %-46s %4s %4s %4s %4s %-3s %-3s %s' % ('verdict', 'test', 'run', 'fail', 'todo', 'skip', 'crs', 'rem', 'warp' if other else ''))
    for t, r in res.items():
        print('%-9s %-46s %4d %4d %4d %4d %-3s %-3s %s' % (r['verdict'], t, r['run'], r['fail'], r['todo'], r['skip'],
              'yes' if r['crashed'] else 'no', 'yes' if r['removed'] else 'no', other[t]['verdict'] if other and t in other else ''))
    c = lambda p: sum(1 for r in res.values() if r['verdict'].startswith(p))
    print('TOTAL %d tests: pass=%d fail=%d skip=%d crash=%d removed=%d' % (len(res), c('PASS'), c('FAIL'), c('SKIP'), c('CRASH'),
          sum(1 for r in res.values() if r['removed'])))

def selftest():
    here = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'sample')
    want = {'hw-test_blend.out': ('FAIL', 12, 1, 1, 1, False, False), 'hw-test_crash.out': ('CRASH', 0, 1, 0, 0, True, True),
            'warp-test_pass.out': ('PASS', 340, 0, 0, 0, False, False)}
    for f, (v, run, fail, todo, skip, crashed, removed) in want.items():
        r = parse(open(os.path.join(here, f)).read(), f.startswith('warp'))
        got = (r['verdict'], r['run'], r['fail'], r['todo'], r['skip'], r['crashed'], r['removed'])
        assert got == (v, run, fail, todo, skip, crashed, removed), (f, got)
    # a hardware run that silently ran on WARP must be flagged (hazard 49)
    r = parse(open(os.path.join(here, 'hw-fell-back.out')).read(), False)
    assert r['verdict'] == 'PASS/NOT-OUR-ADAPTER', r
    # a timeout is a crash
    assert parse('WINETESTS-ADAPTER: x vid=1 did=2 warp=0\n', False, timeout=True)['verdict'] == 'CRASH'
    print('selftest OK')

if __name__ == '__main__':
    a = sys.argv[1:]
    if a == ['--selftest']: selftest()
    elif a: table(load(a[0]), load(a[1]) if len(a) > 1 else None)
    else: sys.exit(__doc__)
