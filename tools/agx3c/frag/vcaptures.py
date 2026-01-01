# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The captured vertex programs (corpus 3 blob store, items of kind pipeline/vs_code), as data for the vertex stage: record bytes, the black-box dis of the main program, instruction offsets.

Read-only, same layout as the fragment records (frag/captures.py: u16 size, zeros, +0x40 preamble block, +0x80 main program ending with `end`). `build()` writes frag/data/vertex_capture.json,
the committed snapshot the vertex stage and its tests read, so the stage works without the blob store. The programs are CAPTURES (Apple's compiler output for the Metal vs_main of
./scratch/agxcap-m5-2026-11-21/obcap_render*.h): their instructions are decoded by the black-box `dis` only.
"""
import json
import os
import sys

from tools.agx3c.frag import captures as CAP

SNAPSHOT = os.path.join(CAP.HERE, 'data', 'vertex_capture.json')
_SNAP = None


def build():
    sys.path.insert(0, CAP.ROOT)
    from tools.agx3c.asm import blackbox as bb
    out = {'format': 1, 'source': 'tools/agxgen/blobs/items.json + ./scratch/agxgen/blobs (kind pipeline/vs_code), black box dis', 'programs': {}}
    for name, m in sorted(CAP.items().items()):
        if 'pipeline/vs_code' not in m['kinds']:
            continue
        rec = CAP.payload(name)
        try:
            pre, main = CAP.split(rec)
        except AssertionError as e:
            out.setdefault('skipped', {})[name] = 'layout: %s' % e
            continue
        d = bb.tool_dis(main)
        out['programs'][name] = {'scenes': m['scenes'], 'record_size': len(rec), 'record': rec.hex(), 'pre': pre.hex(), 'main': main.hex(),
                                 'listing': [x.text + ('  ; ' + x.note if x.note else '') for x in d], 'offsets': [x.offset for x in d],
                                 'lengths': [(d[k + 1].offset if k + 1 < len(d) else len(main)) - d[k].offset for k in range(len(d))]}
    json.dump(out, open(SNAPSHOT, 'w'), indent=1, sort_keys=True)
    return out


def snapshot():
    global _SNAP
    if _SNAP is None:
        _SNAP = json.load(open(SNAPSHOT))
    return _SNAP


if __name__ == '__main__':
    o = build()
    print('%d captured vertex programs -> %s (skipped: %s)' % (len(o['programs']), SNAPSHOT, sorted(o.get('skipped', {}))))
