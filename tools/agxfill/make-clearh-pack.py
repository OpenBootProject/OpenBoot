#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""make-clearh-pack.py: the "history" form of the plain Clear / Store pass pack (PERF.md section 11).

    python3 -I tools/agxfill/make-clearh-pack.py AGXGEN_TREE CLEAR_PACK OUT_PACK

The Clear pack of the plain class (s2_r6_both_own.pack, donor r_bl_off) carries the pass programs macOS uses for the FIRST render pass of a target: a 512-byte background ESL pair
on the driver heap and a 368-byte end-of-tile pair on the 24512-byte generic (uber) record, a loop that loads attachment descriptors (lddev) and branches per tile (hardware fact).
macOS uses that form only until the target has been stored once; every later pass (every frame of a benchmark after the first, the r2_clrdraw_C_S capture) runs specialised programs:
a partial background that loads the target (256 B ESL, code 0x100), a background that writes the clear colour (192 B ESL, 4 instructions), an end-of-tile program of 8
instructions with one block store (op11834), and a partial end-of-tile B program (320 B ESL, code 0x700).

This script writes a DUAL pack (PERF.md 11.7): every item of the Clear pack stays (its generic pass programs keep kind "pass_program"), and the pass-program items of
r2_clrdraw_C_S (captured bytes from the agxgen blob store) are added with kind "pass_program_hist", at offsets that do not collide with the pack's own USC / ETAB records (the
history consts take the generic consts' ETAB range: only one of the two sets is ever placed).  The generator (agxumd_gen1.c, knob ClearHist) places per pass EITHER the generic set
(first-use form: every format, every class) OR the history set (later-pass form: only for the formats / classes with proof, PERF.md 11.7), so a target format or class without
proof keeps the old form inside the same device.  Parameter sites point at the compact D1 layout the C generator builds for a history pass (set A at +0, set B at +0xa0, end-of-tile
A block at +0x100, end-of-tile B block at +0x160: the layout of r2_clrdraw_C_S itself, rules prefill_compact_sets / prefill_eot_args), record sites at the moved records.
Input: any Clear pack without a depth target (plain s2_r6_both_own, textured s3_tex_own, indexed s3_idx16_own: the same USC / ETAB layout).  The key gets
"passprog":"dual_history".  The output holds captured bytes: never commit it.
"""
import json
import os
import struct
import sys
import zlib

tree, src, out = sys.argv[1:4]
sys.path.insert(0, tree)
from tools.agxgen import blobpack as P, blobstore as BS   # noqa: E402

DONOR = 'r2_clrdraw_C_S'
# C_S local name -> (new offset in its role, tag); offsets: ESLF as in C_S, USC behind the pack's last pipeline record (0x29c0), ETAB in the Clear pack's pass-const range
PLACE = {
    'pass_program.partial_background': (0x000, 'partial_background'),
    'pass_program.background_args': (0x100, 'background_args'),
    'pass_program.eot_a': (0x1c0, 'eot_a'),
    'pass_program.partial_eot_b': (0x280, 'partial_eot_b'),
    'pass_program.code_2780': (0x29c0, 'partial_background_code'),
    'pass_program.code_26c0': (0x2ac0, 'background_args_code'),
    'pass_program.code_8840': (0x2b80, 'eot_a_code'),
    'pass_program.code_8900': (0x2c40, 'partial_eot_b_code'),
    'pass_program.const_140': (0x300, 'background_args_const'),
    'pass_program.const_1c0': (0x380, 'partial_background_const'),
    'pass_program.const_400': (0x400, 'partial_eot_b_const'),
}

pk = P.Pack(open(src, 'rb').read())
if '"load":"clear"' not in pk.key or '"depth":null' not in pk.key or 'passprog' in pk.key:
    sys.exit('not a Clear pack without depth (or already a dual pack): %s' % pk.key)
usc_end = max([it['offset'] + it['length'] for it in pk.items if it['role'] == 'USC' and it['kind'] != 'pass_program' and it['family'] != 'esl'] or [0])
if usc_end > PLACE['pass_program.code_2780'][0]:
    sys.exit('the pack\'s USC records end at 0x%x, behind the history code place 0x%x' % (usc_end, PLACE['pass_program.code_2780'][0]))
st = BS.Store().load()
sd = json.load(open(os.path.join(tree, 'tools/agxgen/blobs/scenes/%s.json' % DONOR)))
moved = {}                                                       # (role, old offset, old end) -> new offset of a C_S record
for loc, (new, _) in PLACE.items():
    it = sd['items'][loc]
    moved[(it['role'], it['offset'])] = (it['offset'] + it['length'], new)


def new_target(role, t):
    for (r, o), (e, n) in moved.items():
        if r == role and o <= t < e:
            return n + (t - o)
    return None


items = []          # dicts in the reader's form: local name family kind tag role why offset length payload sites holes
for it in pk.items:
    items.append(dict(it, sites=pk.item_sites(it), holes=pk.item_holes(it)))
for loc, (new, tag) in PLACE.items():
    si = sd['items'][loc]
    m = st.items[si['name']]
    payload = open(os.path.join(st.payload_dir, m['sha256'] + '.bin'), 'rb').read()
    if len(payload) != si['length']:
        sys.exit('%s: payload length %d, scene says %d' % (loc, len(payload), si['length']))
    tg = sd['site_targets'].get(loc, {})
    sites = []
    for (off, kind, role, target, ref, ref_off) in m.get('sites', []):
        fixed = BS.is_static(role) and ref is None
        t = target if fixed else tg.get(str(off))
        if not fixed and t is not None and role in ('USC', 'ETAB'):
            nt = new_target(role, t)
            if nt is None:
                sys.exit('%s: site +%d into %s +0x%x is not a moved record' % (loc, off, role, t))
            t = nt
        flags = (P.F_TARGET if t is not None else 0) | (0 if fixed else P.F_PARAM) | (P.F_RECORD if ref is not None else 0)
        sites.append(dict(offset=off, kind=kind, role=role, flags=flags, target=0 if t is None else t, ref=ref, ref_off=0 if ref_off is None else ref_off))
    if m.get('holes'):
        sys.exit('%s: holes in a pass program item are not expected' % loc)
    items.append(dict(local='hist.' + loc, name=si['name'], family=si.get('family') or m.get('family'), kind='pass_program_hist', tag=tag, role=si['role'], why='history form (%s)' % DONOR,
                      offset=new, length=len(payload), payload=payload, sites=sites, holes=[]))

# no two items of a role overlap
for a in items:
    for b in items:
        if {a['kind'], b['kind']} == {'pass_program', 'pass_program_hist'}:
            continue                                            # the two sets are alternatives: one of them is placed
        if a is not b and a['role'] == b['role'] and a['family'] != 'esl' and b['family'] != 'esl' and a['offset'] < b['offset'] + b['length'] and b['offset'] < a['offset'] + a['length']:
            sys.exit('overlap %s %s' % (a['local'], b['local']))

key = json.loads(pk.key)
key['passprog'] = 'dual_history'
key = json.dumps(key, sort_keys=True, separators=(',', ':'))


class _S(object):
    def __init__(self):
        self.blob = bytearray(b'\0'); self.idx = {'': 0}

    def add(self, s):
        if s is None:
            return P.NONE
        if s not in self.idx:
            self.idx[s] = len(self.blob); self.blob += s.encode('utf-8') + b'\0'
        return self.idx[s]


strs = _S()
donor_off = strs.add(pk.donor_name)
pay = bytearray(); irec, srec, hrec = [], [], []
for it in items:
    while len(pay) % 16:
        pay.append(0)
    poff = len(pay); pay += it['payload']
    fs, fh = len(srec), len(hrec)
    for s in it['sites']:
        srec.append(struct.pack('<8I', s['offset'], P.FORMS.index(s['kind']), strs.add(s['role']), s['flags'], s['target'], strs.add(s['ref']), s['ref_off'], 0))
    for h in it['holes']:
        hrec.append(struct.pack('<4I', h['offset'], h['length'], strs.add(h['kind']), 0))
    irec.append(struct.pack('<15I', strs.add(it['local']), strs.add(it['name']), strs.add(it['family']), strs.add(it['kind']), strs.add(it['tag']), strs.add(it['role']), strs.add(it['why'] or ''),
                            it['offset'], it['length'], poff, fs, len(it['sites']), fh, len(hrec) - fh, zlib.crc32(bytes(it['payload']))) + b'\0' * 4)
data = bytes(pk.data)
secs = {}
for sid in P.SECTIONS:
    secs[sid] = pk.sec[sid]
raw = lambda sid: data[pk.sec[sid][0]:pk.sec[sid][0] + pk.sec[sid][1]]
# roles, pipelines and properties are copied as records, their strings re-added
rrec = []
for r, v in sorted(pk.roles.items()):
    rrec.append(struct.pack('<IIQQ', strs.add(r), 0, v['gpu'], v['size']))
locs = [it['local'] for it in items]
prec = []
po, _, pc = pk.sec[P.SEC_PIPE]
for i in range(pc):
    w = list(struct.unpack_from('<24I', data, po + P.PIPE_SIZE * i))
    for k in range(17, 23):
        s = pk.s(w[k])
        if s is not None and s not in locs:
            sys.exit('pipeline names %s, which is not in the new pack' % s)
        w[k] = strs.add(s)
    prec.append(struct.pack('<24I', *w))
qrec = []
qo, _, qc = pk.sec[P.SEC_PROP]
for i in range(qc):
    g, k, f, z, v = struct.unpack_from('<IIIIQ', data, qo + P.PROP_SIZE * i)
    qrec.append(struct.pack('<IIIIQ', strs.add(pk.s(g)), strs.add(pk.s(k)), strs.add(pk.s(f)), z, v))
body = {P.SEC_STR: (bytes(strs.blob), len(strs.blob)), P.SEC_ITEM: (b''.join(irec), len(irec)), P.SEC_SITE: (b''.join(srec), len(srec)), P.SEC_HOLE: (b''.join(hrec), len(hrec)),
        P.SEC_PAY: (bytes(pay), len(items)), P.SEC_ROLE: (b''.join(rrec), len(rrec)), P.SEC_PIPE: (b''.join(prec), len(prec)), P.SEC_PROP: (b''.join(qrec), len(qrec))}
keyb = key.encode('utf-8')
tab = P.HEADER_SIZE; koff = tab + 16 * len(P.SECTIONS); off = koff + len(keyb); lay = {}
for sid in P.SECTIONS:
    off = (off + 15) & ~15; lay[sid] = off; off += len(body[sid][0])
size = (off + 15) & ~15
buf = bytearray(size)
for i, sid in enumerate(P.SECTIONS):
    buf[lay[sid]:lay[sid] + len(body[sid][0])] = body[sid][0]
    struct.pack_into('<4I', buf, tab + 16 * i, sid, lay[sid], len(body[sid][0]), body[sid][1])
buf[koff:koff + len(keyb)] = keyb
struct.pack_into('<8s10I', buf, 0, P.MAGIC, P.VERSION, P.HEADER_SIZE, size, 0, len(P.SECTIONS), tab, koff, len(keyb), pk.inline_end, donor_off)
struct.pack_into('<I', buf, 0x14, zlib.crc32(bytes(buf[0x18:])))
P.Pack(bytes(buf))          # the reference reader accepts it
open(out, 'wb').write(buf)
print('wrote %s: %d items (%d history pass-program items from %s beside the generic set), key %s' % (out, len(items), len(PLACE), DONOR, key))
