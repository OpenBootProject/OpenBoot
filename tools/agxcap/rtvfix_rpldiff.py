#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""RTVFIX: the 32-bit words that differ between two one-record containers on the same extent set (segment VA + offset, user block offset)."""
import sys, struct
sys.path.insert(0, './scratch/agx-rtvfix-wt/tools/agxcap')
import gen_hybrid as H
a, b = H.Job(sys.argv[1]), H.Job(sys.argv[2])
sa = {s['gpu']: s for s in a.segs}
for s in b.segs:
    t = sa.get(s['gpu'])
    if t is None or t['size'] != s['size']:
        print('segment 0x%x: size 0x%x vs %s' % (s['gpu'], s['size'], hex(t['size']) if t else 'absent')); continue
    d = [o for o in range(0, s['size'], 4) if t['mem'][o:o+4] != s['mem'][o:o+4]]
    if d: print('segment 0x%x kind %d: %d words differ: %s' % (s['gpu'], s['kind'], len(d), ' '.join('+0x%x:%08x>%08x' % (o, struct.unpack_from('<I', t['mem'], o)[0], struct.unpack_from('<I', s['mem'], o)[0]) for o in d[:24])))
d = [o for o in range(0, len(a.user), 4) if a.user[o:o+4] != b.user[o:o+4]]
print('user block: %d words differ: %s' % (len(d), ' '.join('+0x%x:%08x>%08x' % (o, struct.unpack_from('<I', a.user, o)[0], struct.unpack_from('<I', b.user, o)[0]) for o in d)))
d = [o for o in range(0, min(len(a.blob), len(b.blob)), 4) if a.blob[o:o+4] != b.blob[o:o+4]]
print('ABI blob: %d words differ (first: %s)' % (len(d), ' '.join('+0x%x' % o for o in d[:12])))
