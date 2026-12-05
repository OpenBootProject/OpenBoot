#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""PACKS (G4DEC 8 G3 / R3): Load template packs from the macOS captures of the 2026-11-27 g4 / g5 trip, on the model of tools/agxmsaa/make-msaa-load-pack.py.

    python3 tools/agxpacks/make-view-pack.py AGXGEN_ROOT VIEW OUT.pack KIND

AGXGEN_ROOT = a tree that holds tools/agxgen (read only), VIEW = a capture view (G4DEC section 0: d000 overlaid by d002, d001 by d003), KIND:
  mrt2ld  g4_mrt2_d32_ld: 2 x rgba8 Load / Store + D32 Load / Store; programs 89a67f56 / 44badeea (BG), a8ed4026 / b6911e1c (EOT), ac36a86a (partial EOT); class bit 512 (+ depth 2 + load 8)
  slice   g5_rtv_slice_load: one slice of a 2-D array as target; programs 92de65da / cef4675a / 5652dec9; class bit 1024
  v3d     g5_rtv_3d_load: one plane of a 3-D texture; programs f58bb358 / f22eebe0 / 1388874b; class bit 2048
  noatt   g4_psuav_noatt (CAPIMPL3 P2): no colour target, no depth, a side-effect fragment; programs uber BG 9f58b064 + the stop EOT 6a5e8b3a; class bit 4096 ("targets":[] + "noatt":true)
The class is part of the key text ("ntargets":2, "view":"slice" / "3d"); win/gpu/agxumd/agxumd_gen1.c pack_is_textured reads it.  The pass is the capture's record with the highest pass id (G4DEC section 0: in the
g5_rtv views the ring is reused and the capture pass is not the last record).  Pool detection (capture.Cap.pool_calls) finds nothing in g5_rtv_slice_load (G4DEC T1): then every non-heap allocation counts as pool.
The pack holds captured bytes: never committed."""
import hashlib, json, os, struct, sys

root, view, out, kind = sys.argv[1:5]
sys.path.insert(0, root)
from tools.agxgen import blobpack, blobstore, capture, decode, progprops, scenecache   # noqa: E402

_pc = capture.Cap.pool_calls


def pool_calls(s):                                  # T1: no pool allocation found -> every non-heap allocation is a pool
    r = _pc(s)
    return r or set(a[3] for a in s.allocs + s.subs if not s.is_heap(a))


capture.Cap.pool_calls = pool_calls


class Built(object):
    pass


s = scenecache.load(view)
ids = [struct.unpack_from('<I', r.user, 0x810)[0] for r in s.records]
rec = s.records[ids.index(max(ids))]
bun = blobstore.extract(s, rec)
user = decode.decode_pass(s, rec).submit.user
for it in bun.items.values():                      # the unclassified data allocation (the pixel shader's constant data) is the generator's D5 pool (role FDATA, the target offset is a parameter)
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
tgt = {'format': 'rgba8_unorm', 'load': 'load', 'store': 'store'}
key = {'format': 'agxgen-blobpack-key', 'version': 1, 'donor': os.path.basename(view.rstrip('/')), 'inline_end': 0, 'vs_record': hashlib.sha256(vs.payload).hexdigest()[:16], 'fs_record': None,
       'targets': [tgt], 'samples': 1, 'depth': None, 'texture': False, 'indexed': False, 'launches': 1}
if kind == 'mrt2ld':
    key['targets'] = [tgt, tgt]
    key['ntargets'] = 2
    key['depth'] = {'format': 'depth32_float', 'load': 'load', 'store': 'store'}
elif kind == 'slice':
    key['view'] = 'slice'
elif kind == 'v3d':
    key['view'] = '3d'
elif kind == 'noatt':
    key['targets'] = []
    key['noatt'] = True
else:
    sys.exit('unknown kind ' + kind)
data = blobpack.pack_bytes(b, json.dumps(key, sort_keys=True, separators=(',', ':')), 0, key['donor'])
with open(out, 'wb') as f:
    f.write(data)
names = sorted(set('%s:%s' % (it.tag, it.payload[:0].hex()) for it in bun.items.values()))
print('%s: %d bytes, %d items, pass id %08x (max of %d records), props %s' % (out, len(data), len(keep), max(ids), len(ids), sorted(b.props_values)))
