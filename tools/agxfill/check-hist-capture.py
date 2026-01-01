#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""check-hist-capture.py: the history-form Clear pass we build against Apple's capture of the same pass (PERF.md 11.7).

    python3 -I tools/agxfill/check-hist-capture.py AGXGEN_TREE CONTAINER.rpl

CONTAINER = the 64x64 rgba8 history-form pass of tests/agxumd_host test_gen1 (AGXUMD_CLRH_DUMP=<dir>: <dir>/clrh-64x64.rpl, the dual plain pack, ClearHist 1).
Compared with r2_clrdraw_C_S (the macOS later pass, same size and format; captured bytes from the agxgen blob store):
  D1 (ATT): set A +0 (args0), set B +0xa0 (args1: differs in the clear colour, scene-specific), store set +0x100 (args2), the B block +0x160 (args3, the bytes we write);
  USC: the four code records of the history set, byte for byte anywhere in the USC segment.
The captured items are canonical (pointer sites hold placeholders): at each site our pointer must name the capture's target offset in its pool.  Prints the differing byte count per block;
exit 1 when a block differs anywhere but set B's clear colour.
"""
import json
import os
import struct
import sys

tree, cont = sys.argv[1:3]
sys.path.insert(0, tree)
from tools.agxgen import blobstore as BS   # noqa: E402

c = open(cont, 'rb').read()
if c[:8] != b'AGXRPL01':
    sys.exit('not an AGXRPL01 container')
nseg, = struct.unpack_from('<I', c, 0x10)
so, = struct.unpack_from('<I', c, 0x20)
segs = []
for i in range(nseg):
    va, size, doff, dlen, dst, kind = struct.unpack_from('<QIIIII', c, so + 32 * i)
    segs.append((va, size, c[doff:doff + min(dlen, size)] if doff and dst == 0 else b'', kind))
st = BS.Store().load()
sd = json.load(open(os.path.join(tree, 'tools/agxgen/blobs/scenes/r2_clrdraw_C_S.json')))


def payload(local):
    m = st.items[sd['items'][local]['name']]
    return open(os.path.join(st.payload_dir, m['sha256'] + '.bin'), 'rb').read()


att = [s for s in segs if len(s[2]) >= 0x160 and struct.unpack_from('<Q', s[2], 0)[0] == s[0] + 0x20 and struct.unpack_from('<Q', s[2], 0xa0)[0] == s[0] + 0xc0]
if len(att) != 1:
    sys.exit('no single D1 segment in the history layout (set A head at +0x20, set B head at +0xc0): %d' % len(att))
d1 = att[0][2]
d1_va = att[0][0]
M40 = (1 << 40) - 1
FORM = {'q64': (8, 0), 'sh4': (8, 4), 'q32': (4, 0), 'd32': (4, 0)}
M48 = (1 << 48) - 1


def compare(ours, local, n):
    """byte offsets of the first n bytes that differ: plain bytes raw; at a site of the captured item (canonical payload) our pointer must name the capture's target offset
    in the pool that holds it (ATT = our D1 segment)"""
    m = st.items[sd['items'][local]['name']]
    cap = open(os.path.join(st.payload_dir, m['sha256'] + '.bin'), 'rb').read()[:n]
    tg = sd['site_targets'].get(local, {})
    covered, out = set(), []
    for (so_, form, role, _t, _r, _ro) in m.get('sites', []):
        if so_ >= n:
            continue
        width, sh = FORM.get(form, (8, 0))
        covered.update(range(so_, so_ + width))
        w = int.from_bytes(ours[so_:so_ + width], 'little')
        va = ((w & M40) << sh if sh else w & M48) if width == 8 else w
        seg = [x for x in segs if (x[0] if width == 8 else x[0] & 0xffffffff) <= va < (x[0] if width == 8 else x[0] & 0xffffffff) + x[1]]
        if role == 'ATT':
            seg = [x for x in seg if x[0] == d1_va]
        t = tg.get(str(so_))
        if not seg or t is None or va - (seg[0][0] if width == 8 else seg[0][0] & 0xffffffff) != t:
            out += list(range(so_, so_ + width))
        hb = 40 if sh else 48
        if width == 8 and (w >> hb) != (int.from_bytes(cap[so_:so_ + 8], 'little') >> hb):
            out += [so_ + 5, so_ + 6, so_ + 7]
    out += [k for k in range(min(n, len(cap))) if k not in covered and ours[k] != cap[k]]
    return sorted(set(out))


bad = 0
for local, off, n, note in (('scene.args0', 0x0, 0xa0, 'set A'), ('scene.args1', 0xa0, 0x60, 'set B'), ('scene.args2', 0x100, 0x44, 'store set + zero word'), ('scene.args3', 0x160, 0xec, 'B block (D0 header copy)')):
    p = payload(local)
    n = min(n, len(p), len(d1) - off)
    diff = compare(d1[off:off + n], local, n)
    if local == 'scene.args3':      # rule prefill_eot_args: only the D0 header copy (+0xd8 .. +0xec) is written; the rest keeps the EARLIER pass's bytes in macOS (not identified, Q18 A2)
        info = [i for i in diff if not 0xd8 <= i < 0xec]
        diff = [i for i in diff if 0xd8 <= i < 0xec]
        print('D1 +0x%03x %-26s %4d bytes outside the D0 copy hold the earlier pass\'s bytes in the capture, %d of them non-zero there (not written by us, as Python)' % (off, 'B block, rest', n - 0x14, len(info)))
        note, n = 'B block D0 header copy', 0x14
    ok = not diff or (local == 'scene.args1' and all(0x40 <= i < 0x50 for i in diff))
    bad += 0 if ok else 1
    print('D1 +0x%03x %-26s %4d bytes compared, %3d differ after relocation%s%s' % (off, note, n, len(diff), ' (the clear colour only)' if diff and ok else '', '' if ok else '  <-- ' + ','.join('+0x%x' % i for i in diff[:12])))
usc = b''.join(s[2] for s in segs if s[3] == 3)
for local in ('pass_program.code_2780', 'pass_program.code_26c0', 'pass_program.code_8840', 'pass_program.code_8900'):
    p = payload(local).rstrip(b'\0')
    found = p in usc
    bad += 0 if found else 1
    print('USC %-26s %4d bytes: %s' % (sd['items'][local]['name'], len(p), 'byte-equal to the capture' if found else 'NOT FOUND'))
sys.exit(1 if bad else 0)
