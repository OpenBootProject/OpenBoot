# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""SHDRGUARD / RECLASS37: the +0x7c "class word" of the end-of-tile blocks is the low address bits of an ldshdr program pointer.
For every scene of class37d-eot-map.tsv: walk the capture's USC record chain (u16 size per record, from VA 2^40), take the 0x5fc0-byte end-of-tile record; ((record_off + 0x40) & 0xffc0) | 7 must equal the class column
(89 / 89 on 2026-12-02).  Needs the capture data and the map; skips without them."""
import glob, os, struct, pytest
import capture

MAP = './scratch/h-artifacts/m2/class37d-eot-map.tsv'
DH = 1 << 40
EOT_RECORD = 0x5fc0


def _scene_dirs():
    out = {}
    for d in glob.glob('./scratch/agxcap-m5-*/scenes*/*'):
        if os.path.isdir(d): out.setdefault(os.path.basename(d), d)
    return out


def _chain(sc):
    o, recs = 0, []
    while True:
        b = sc.read(DH + o, 2)
        if not b or len(b) < 2: break
        sz = struct.unpack('<H', b)[0]
        if not sz: break
        recs.append((o, sz)); o += sz
    return recs


def test_class_word_is_record_offset_plus_0x40_for_every_mapped_scene():
    if not os.path.isfile(MAP): pytest.skip('class37d-eot-map.tsv absent')
    rows = open(MAP).read().splitlines()[1:]
    cls = {l.split('\t')[0]: int(l.split('\t')[1], 16) for l in rows if l.strip()}
    dirs = _scene_dirs()
    have = [n for n in cls if n in dirs]
    if not have: pytest.skip('capture scenes absent')
    bad = []
    for n in have:
        sc = capture.Scene(dirs[n])
        try:
            pred = [((r + 0x40) & 0xffc0) | 7 for r, s in _chain(sc) if s == EOT_RECORD]
        finally:
            sc.close()
        if cls[n] not in pred: bad.append((n, hex(cls[n]), [hex(p) for p in pred]))
    assert not bad, 'class word != (record + 0x40) & 0xffc0 | 7: %s' % bad[:5]
    if len(have) < len(cls): pytest.skip('only %d of %d mapped scenes have capture data' % (len(have), len(cls)))
