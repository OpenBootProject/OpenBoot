#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""G3FB I3 (G3DEC 3): the MSAA Load template packs from the macOS captures g3_ms4_ls (Load / Store) and g3_ms4_lr (Load / Resolve).

    python3 tools/agxmsaa/make-msaa-load-pack.py AGXGEN_ROOT VIEW OUT.pack

AGXGEN_ROOT = a tree that holds tools/agxgen (read only), VIEW = a capture view directory: the case directory with d000 = d000 overlaid by d002 and d001 = d001 overlaid by d003 (G3DEC section 0; the plain
case directory is the setup pass).  The pack is the capture's own pass, composed without the builder (agxgen's build rules have no MSAA Load): every item the pass reaches except the setup pass's leftover
ESL blocks ("extra"), the pipelines' launch / record words, the program-property words of the capture's user block.  The key says samples 4 and load "load".  The pack holds captured bytes: never committed."""
import hashlib, json, os, sys

root, view, out = sys.argv[1], sys.argv[2], sys.argv[3]
sys.path.insert(0, root)
from tools.agxgen import blobpack, blobstore, decode, progprops, scenecache   # noqa: E402


class Built(object):
    pass


s = scenecache.load(view)
bun = blobstore.extract(s)
user = decode.decode_pass(s, s.records[0]).submit.user
for it in bun.items.values():                      # the capture's unclassified data allocation (GAP0: the pixel shader's constant data) is the generator's D5 pool (role FDATA, the target offset is a parameter)
    for st in it.sites:
        if st.role.startswith('GAP'):
            bun.site_targets.setdefault(it.local, {})[st.offset] = st.target
    it.sites = [st._replace(role='FDATA', target=None) if st.role.startswith('GAP') else st for st in it.sites]
bun.roles = {r: v for r, v in bun.roles.items() if not r.startswith('GAP')}
keep = [l for l, it in bun.items.items() if not (it.family == 'esl' and it.tag == 'extra')]
b = Built()
b.bundle = bun
b.used_items = sorted(keep)
b.fills = {}
b.props_values = {g: {f: getattr(user, f) for f in fields} for g, (locs, fields) in progprops.GROUPS.items()}
b.props_used = {g: progprops.keyname(progprops.item_names(bun, locs)) for g, (locs, fields) in progprops.GROUPS.items()}
vs = [it for it in bun.items.values() if it.tag == 'vs_code'][0]
key = {'format': 'agxgen-blobpack-key', 'version': 1, 'donor': os.path.basename(view.rstrip('/')), 'inline_end': 0, 'vs_record': hashlib.sha256(vs.payload).hexdigest()[:16], 'fs_record': None,
       'targets': [{'format': 'rgba8_unorm', 'load': 'load', 'store': 'resolve' if 'lr' in os.path.basename(view.rstrip('/')) else 'store'}], 'samples': 4, 'depth': None, 'texture': False, 'indexed': False, 'launches': 1}
data = blobpack.pack_bytes(b, json.dumps(key, sort_keys=True, separators=(',', ':')), 0, key['donor'])
with open(out, 'wb') as f:
    f.write(data)
print('%s: %d bytes, %d items, props %s' % (out, len(data), len(keep), sorted(b.props_values)))
