#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""GG3SPEC M.2: the MSAA template packs (one per sample count) from agxgen's captures r_ms2 / r_ms4 / r_ms8 (and the store / store-and-resolve variants of the 4x shape).

    python3 tools/agxmsaa/make-msaa-pack.py SCENE OUT.pack [REFERENCE.rpl]
    SCENE = r_ms2 | r_ms4 | r_ms8 | r3_ms4_store | r3_ms4_sr | r3_ms2_sr | r3_ms8_sr | r3_ms4_resolve

Same recipe as tools/agxzonly/make-zonly-pack.py: build.build() of tools/agxgen/scenes/SCENE.json over the blob store, then blobpack.pack_bytes with a key that names the colour target and its sample count.  The pack holds the
captured pass programs of that sample count (the per-sample-count ESL set of GG3SPEC 1.1: BG / EOT ESL fd8ca99b / 940453f3 at 2x, 20327f18 / 33306f82 at 4x, aa5284a6 / eb506114 at 8x) and the donor's own records.
The optional third argument also writes agxgen's own container of the same scene (the reference of tests/agxumd_host test_msaa).  The packs hold captured bytes: they live under ./scratch/agxgen/s3/packs and are never committed."""
import hashlib, json, os, sys
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, ROOT)
from tools.agxgen import blobpack, blobstore, build as B, pack as P, scenedesc   # noqa: E402

name, out = sys.argv[1], sys.argv[2]
base = blobstore.Store().load()
desc = scenedesc.load(os.path.join(ROOT, 'tools/agxgen/scenes/%s.json' % name))
built = B.build(desc, base)
ie = built.donor_inline_end
sc = base.scenes[name]
vs = base.payload(sc['items'][sc['pipelines'][0]['vs_code']]['name'])
c = desc.targets.color[0]
tg = [{'format': c.format, 'load': c.load, 'store': c.store}]
samples = c.samples
key = {'format': 'agxgen-blobpack-key', 'version': 1, 'donor': built.donor, 'inline_end': ie, 'vs_record': hashlib.sha256(vs).hexdigest()[:16], 'fs_record': None,
       'targets': tg, 'samples': samples, 'depth': None, 'texture': False, 'indexed': False, 'launches': 1}
data = blobpack.pack_bytes(built, json.dumps(key, sort_keys=True, separators=(',', ':')), ie, built.donor)
with open(out, 'wb') as f:
    f.write(data)
print('%s: %d bytes, donor %s, %d items, %d samples' % (out, len(data), built.donor, len(built.used_items), samples))
if len(sys.argv) > 3:
    with open(sys.argv[3], 'wb') as f:
        f.write(P.make_container(built, 'ms_ref').container.to_bytes())
