#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Compare two gpubench JSON-lines files (e.g. WARP reference vs Metal or vs our D3D12 driver).

  compare.py REF.jsonl TEST.jsonl [--ref-dump DIR --test-dump DIR] [--alt-ref M1.jsonl] [--tol 3] [--pct-fail 0.5]

Prints per scene: GPU time and CPU time of both sides, the ratio test/ref (above 1 = TEST is slower),
the work rate of both sides, the hash verdict and, when PPM dumps are given, the pixel check
(max per-channel difference, share of pixels differing by more than --tol).
Without dumps a scene in TOL_CLASS is reported as "hash differs, tolerance class unorm8 +-1" (not a failure);
--alt-ref ref/m1.jsonl turns a hash equal to the Metal one into HASH=. Verdicts: HASH= identical output; PIX ok = within tolerance (rasteriser rounding differs between
implementations); PIX BAD = more than --pct-fail percent of pixels over tolerance; CPU ok/BAD for compute
scenes (the CPU reference hash in the JSON, "expect"). Exit code 1 if any scene is BAD or failed.
Pure python, no dependencies."""
import argparse, json, os, sys

# Scenes whose WARP hash legitimately differs from exact float->unorm8 implementations (Metal, our driver):
# WARP multiplies in fp32 and rounds to nearest even (0.9f*255 -> 229.5 -> 230, 0.3f*255 -> 76.5 -> 76), exact
# conversion gives 229 / 77; interpolated colours differ by 1 on a few pixels. Verified 2026-11-24 on the dumps:
# every differing pixel differs by exactly 1 per channel, and the M5 driver hashes equal the M1 Metal hashes.
TOL_CLASS = {s: 'unorm8 +-1' for s in ('triangle', 'triangle_4k', 'vertex_colors', 'cbv_transform', 'depth')}

def load(p):
    d = {}
    for line in open(p):
        line = line.strip()
        if line.startswith('{'):
            j = json.loads(line); d[j['name']] = j
    return d

def read_ppm(p):
    with open(p, 'rb') as f:
        data = f.read()
    parts = data.split(b'\n', 3)
    w, h = map(int, parts[1].split())
    return w, h, parts[3]

def pixdiff(a, b, tol):
    if a[0] != b[0] or a[1] != b[1]:
        return None
    w, h = a[0], a[1]
    pa, pb = a[2], b[2]
    maxd, bad = 0, 0
    row = w * 3
    for y in range(h):
        ra, rb = pa[y * row:(y + 1) * row], pb[y * row:(y + 1) * row]
        if ra == rb:
            continue
        for x in range(w):
            i = x * 3
            if ra[i:i + 3] == rb[i:i + 3]:
                continue
            d = max(abs(ra[i] - rb[i]), abs(ra[i + 1] - rb[i + 1]), abs(ra[i + 2] - rb[i + 2]))
            if d > maxd: maxd = d
            if d > tol: bad += 1
    return maxd, 100.0 * bad / (w * h)

def rate(j):
    if j.get('work', 0) > 0 and j['gpu_ms_median'] > 0:
        return j['work'] / (j['gpu_ms_median'] / 1000.0) / 1e9
    return None

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ref'); ap.add_argument('test')
    ap.add_argument('--ref-dump'); ap.add_argument('--test-dump')
    ap.add_argument('--alt-ref', help='second reference jsonl (e.g. ref/m1.jsonl): a hash equal to it counts as HASH=')
    ap.add_argument('--tol', type=int, default=3, help='per-channel tolerance (0-255)')
    ap.add_argument('--pct-fail', type=float, default=0.5, help='percent of pixels over tolerance that counts as BAD')
    a = ap.parse_args()
    ref, test = load(a.ref), load(a.test)
    alt = load(a.alt_ref) if a.alt_ref else {}
    names = [n for n in ref if n in test] + [n for n in test if n not in ref]
    any_bad = False
    rname = next(iter(ref.values()))['device'] if ref else '?'
    tname = next(iter(test.values()))['device'] if test else '?'
    print('ref : %s (%s)\ntest: %s (%s)' % (rname, next(iter(ref.values()))['api'] if ref else '?', tname, next(iter(test.values()))['api'] if test else '?'))
    print('ratio = test/ref, above 1.0 means TEST is slower; rate in G<unit>/s')
    hdr = '%-17s %10s %10s %8s | %9s %9s | %-9s %-s' % ('scene', 'ref gpu ms', 'test gpu ms', 'ratio', 'ref rate', 'test rate', 'cpu ratio', 'check')
    print(hdr); print('-' * len(hdr))
    for n in names:
        r, t = ref.get(n), test.get(n)
        if not r or not t:
            print('%-17s missing in %s' % (n, 'ref' if not r else 'test')); any_bad = True; continue
        if not t['ok'] or not r['ok']:
            print('%-17s FAILED  ref: %s  test: %s' % (n, r.get('error') or 'ok', t.get('error') or 'ok')); any_bad = True; continue
        ratio = t['gpu_ms_median'] / r['gpu_ms_median'] if r['gpu_ms_median'] > 0 else float('nan')
        cr = t['cpu_ms_median'] / r['cpu_ms_median'] if r['cpu_ms_median'] > 0 else float('nan')
        rr, tr = rate(r), rate(t)
        if r['hash'] == t['hash']:
            chk = 'HASH= identical'
        elif n in alt and alt[n]['hash'] == t['hash'] and r['w'] != 0:
            chk = 'HASH= alt-ref (%s)' % alt[n]['device']
        elif r['w'] == 0:       # compute: exact reference exists
            chk = 'CPU ok' if t['hash'] == t['expect'] else 'CPU BAD'
            if chk == 'CPU BAD': any_bad = True
        elif a.ref_dump and a.test_dump:
            pr, pt = os.path.join(a.ref_dump, n + '.ppm'), os.path.join(a.test_dump, n + '.ppm')
            if os.path.exists(pr) and os.path.exists(pt):
                res = pixdiff(read_ppm(pr), read_ppm(pt), a.tol)
                if res is None: chk = 'PIX BAD size'; any_bad = True
                else:
                    ok = res[1] <= a.pct_fail
                    chk = 'PIX %s max %d, %.3f%% > tol' % ('ok' if ok else 'BAD', res[0], res[1])
                    if not ok: any_bad = True
            else: chk = 'hash differs (no dumps)' + (', tolerance class %s' % TOL_CLASS[n] if n in TOL_CLASS else '')
        else:
            chk = 'hash differs (give --ref-dump/--test-dump)' + (', tolerance class %s' % TOL_CLASS[n] if n in TOL_CLASS else '')
        print('%-17s %10.3f %10.3f %8.3f | %9s %9s | %-9.3f %s' % (n, r['gpu_ms_median'], t['gpu_ms_median'], ratio,
              '%.2f' % rr if rr else '-', '%.2f' % tr if tr else '-', cr, chk))
    return 1 if any_bad else 0

sys.exit(main())
