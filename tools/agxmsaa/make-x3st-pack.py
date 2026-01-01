#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""MSAA6 B1 (MSSTORE2): the 4x three-target store-only pass of Apple's capture g10_ms4_x3_sar_st as a template pack.

    python3 tools/agxmsaa/make-x3st-pack.py AGXGEN_ROOT CASE_DIR OUT.pack

AGXGEN_ROOT = a tree that holds tools/agxgen (read only), CASE_DIR = ./scratch/agxcap-m5-2026-11-29-g10/scenes/g10_ms4_x3_sar_st (one render record in d000: no overlay needed).
HYBRID (the first form, Apple's whole pipeline, was refused by the pixel ESL derivation: Apple's 3-target fragment ESL is a different form, "pixel ESL block has no end program"): the donor is our r3_ms4_sr pack
(agxgen scene r3_ms4_sr: the pipeline items, the heap, the templates) and its eight pass_program items (five ESL blocks, the USC code, the two ETAB tables) are replaced by Apple's, matched by tag, keeping the donor's local names.  The key says samples 4, three targets,
"x3st":true (pack class bit 16384, with the sample-count class 64): it holds Apple's five pass-program ESL blocks (the program-variant words +0x14 / +0x84 / +0x8c / EOT +0x7c of a 3-target pass:
MSAA6-DECODE 2.2) and the ETAB heap blocks in Apple's order (const table 0x2a0, index table 0x3a0: 2.3).  A compiled fragment record replaces the donor's fs_code item (add_pack_locked)."""
import hashlib, json, os, sys

root, view, out = sys.argv[1], sys.argv[2], sys.argv[3]
sys.path.insert(0, root)
from tools.agxgen import blobpack, blobstore, build as B, scenedesc, scenecache   # noqa: E402



base = blobstore.Store().load()
desc = scenedesc.load(os.path.join(root, 'tools/agxgen/scenes/r3_ms4_sr.json'))
built = B.build(desc, base)
s = scenecache.load(view)
cap = blobstore.extract(s)
bun = built.bundle
bytag = {it.tag: it for it in cap.items.values() if it.kind == 'pass_program'}
n = 0
for loc, it in list(bun.items.items()):
    if it.kind != 'pass_program':
        continue
    a = bytag[it.tag]
    na = blobstore.Item.__new__(blobstore.Item)
    na.__dict__.update(a.__dict__)
    na.local = loc
    bun.items[loc] = na
    if a.local in cap.site_targets:
        bun.site_targets[loc] = dict(cap.site_targets[a.local])
    n += 1
vs = [it for it in bun.items.values() if it.tag == 'vs_code'][0]
key = {'format': 'agxgen-blobpack-key', 'version': 1, 'donor': 'r3_ms4_sr+' + os.path.basename(view.rstrip('/')), 'inline_end': built.donor_inline_end, 'vs_record': hashlib.sha256(vs.payload).hexdigest()[:16], 'fs_record': None,
       'targets': [{'format': 'rgba8_unorm', 'load': 'clear', 'store': 'resolve'}], 'ntargets': 3, 'x3st': True, 'samples': 4, 'depth': None, 'texture': False, 'indexed': False, 'launches': 1}
data = blobpack.pack_bytes(built, json.dumps(key, sort_keys=True, separators=(',', ':')), built.donor_inline_end, built.donor)
with open(out, 'wb') as f:
    f.write(data)
print('%s: %d bytes, %d pass_program items replaced' % (out, len(data), n))
