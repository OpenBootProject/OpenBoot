#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Big-target replay sets (batch 4): the captured r2_clrsz_1000x600 / 1920x1080 / 3840x2160 clears with an AGXEXP03 expectation (agx_rplfile.h): chunk checksums of the
post-pass target instead of a verbatim copy, because the targets are 2.5 / 8.1 / 32.4 MiB (AGX_EXP_MAX is 0x50000).

  mkset15.py --out <dir> [name ...]        build every entry of SETS (default) or the named ones

Per set <name> the output dir gets .rpl .crc .exp .txt (what the stick needs: copy those four to /agxreplay/) and <name>.post (HOST ONLY: the post-pass image of the target
as macOS left it, the d001 dump; the host test of the monitor plays the GPU result with it. NOT for the stick, never committed). Container, relocation self-check and
target discovery are mkset14.build_set; the expectation is mkset14's `exp3=True` path (tools/agxtri/exp3.py).
Ids: the monitor's set table (openboot/src/agx_rplfile.c) lists these names in its SECOND segment sets2[], ids 400, 401, 402 in the order of SETS (they were 320..322 before the
generator's rows took 320..353; ids 354..399 are empty). The file names on the stick are the set names and did not change."""
import argparse, os, re, sys, zlib
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import mkset14 as K     # noqa: E402

SETS = [
    ('b4_clr1000x600', 'r2_clrsz_1000x600', 'clear 1000x600 RGBA8, compressed target 0x288000 B (not a tile multiple: 63x38 tiles of 16 px)'),
    ('b4_clr1920x1080', 'r2_clrsz_1920x1080', 'clear 1920x1080 RGBA8, compressed target 0x818000 B'),
    ('b4_clr3840x2160', 'r2_clrsz_3840x2160', 'clear 3840x2160 RGBA8, compressed target 0x2060000 B'),
]


def table_ids():
    src = open(os.path.join(HERE, '..', '..', 'openboot', 'src', 'agx_rplfile.c')).read()
    body = src[src.index('static const char sets1[]'):]
    body = body[:body.index('#undef S1')]
    names = ['tri', 'tri2', 'trifs'] + re.findall(r'S1\("(\w+)"\)', body)
    ids = {nm: 6 + i for i, nm in enumerate(names)}
    body2 = src[src.index('static const char sets2[]'):]
    body2 = body2[:body2.index('#undef S1')]
    ids.update({nm: 400 + i for i, nm in enumerate(re.findall(r'S1\("(\w+)"\)', body2))})   # AGX_RPLF_ID2 = 400 (agx_rplfile.h)
    return ids


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', required=True)
    ap.add_argument('name', nargs='*')
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    ids = table_ids()
    rows = []
    for name, scene, prop in SETS:
        if a.name and name not in a.name: continue
        s = K.build_set(name, K.S3 + scene, a.out, exp3=True)
        t = s['targets'][0]
        open(os.path.join(a.out, name + '.post'), 'wb').write(t['post'])
        row = ('id %s %s (%s; %s): rpl %d B crc %s, %d segments, %d sites, stage %d B; exp %d B crc %s; target %s 0x%x B at VA 0x%x %dx%d fmt %d, pre-pass runs %s; %s' % (
            ids.get(name, '?'), name, s['scene'], prop, s['rpl'], s['crc'], s['nseg'], s['nrel'], s['stage'], s['exp'], s['expcrc'], t['name'], len(t['post']), t['gpu'], t['w'], t['h'],
            t['fmt'], ','.join('%x+%x=%02x' % q for q in t['runs']), ' | '.join(s['notes'])))
        print(row, flush=True)
        rows.append(row)
    if not a.name:
        open(os.path.join(a.out, 'INDEX.txt'), 'w').write('batch-4 big-target replay sets (tools/agxtri/mkset15.py)\n' + '\n'.join(rows) + '\n')


if __name__ == '__main__':
    main()
