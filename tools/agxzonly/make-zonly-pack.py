#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""GG2SPEC A.1: the zonly template pack (a depth-only pass: no colour target, one vertex program, no fragment function) from agxgen's capture r3_d32_only.

    python3 tools/agxzonly/make-zonly-pack.py ./scratch/agxgen/s3/packs/s3_zonly_own.pack [REFERENCE.rpl]

The pack is made with this repository's own tools/agxgen copy (nothing is written into another tree): build.build() of the scene description tools/agxgen/scenes/r3_d32_only.json over the blob store,
then blobpack.pack_bytes with a key text that names no colour target (`"targets":[]`, class bit 16 of the generator) and no fragment record.  The optional second argument also writes agxgen's own
container of the same scene (the reference of tests/agxumd_host test_zonly).  The pack holds captured bytes: it lives under ./scratch/agxgen/s3/packs and is never committed.
`python3 -m tools.agxgen blobpack show <pack>` lists the items: exactly the pass_program items of the capture (background args 9f58b064, eot code 1f1a08d3, eot ESL b0572535, const 7972c6b3)."""
import hashlib, json, os, sys
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, ROOT)
from tools.agxgen import blobpack, blobstore, build as B, pack as P, scenedesc   # noqa: E402

base = blobstore.Store().load()
desc = scenedesc.load(os.path.join(ROOT, 'tools/agxgen/scenes/r3_d32_only.json'))
built = B.build(desc, base)
ie = built.donor_inline_end
sc = base.scenes['r3_d32_only']
vs = base.payload(sc['items'][sc['pipelines'][0]['vs_code']]['name'])
key = {'format': 'agxgen-blobpack-key', 'version': 1, 'donor': built.donor, 'inline_end': ie, 'vs_record': hashlib.sha256(vs).hexdigest()[:16], 'fs_record': None,
       'targets': [], 'samples': 1, 'depth': {'format': 'depth32_float', 'load': 'clear', 'store': 'store'}, 'texture': False, 'indexed': False, 'launches': 1}
data = blobpack.pack_bytes(built, json.dumps(key, sort_keys=True, separators=(',', ':')), ie, built.donor)
with open(sys.argv[1], 'wb') as f:
    f.write(data)
print('%s: %d bytes, donor %s, %d items' % (sys.argv[1], len(data), built.donor, len(built.used_items)))
if len(sys.argv) > 2:
    with open(sys.argv[2], 'wb') as f:
        f.write(P.make_container(built, 'zo_ref').container.to_bytes())
