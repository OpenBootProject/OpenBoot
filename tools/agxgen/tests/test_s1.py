# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""s1 (render sets with given fragment code): record layout and ldshdr size class by census, and the rung-1 spike pair (black box needed)."""
import json
import os
import sys

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.abspath(os.path.join(HERE, '..', '..', '..')))

from tools.agxgen import blobstore, s1  # noqa: E402

PAYLOADS = blobstore.PAYLOAD_DIR
need_store = pytest.mark.skipif(not os.path.isdir(PAYLOADS), reason='blob store payloads absent')


def _store():
    return blobstore.Store().load()


def test_size_class_scale():
    assert [s1.class_byte(n) for n in (128, 192, 256, 320, 384, 448, 512, 24512)] == [0x40, 0x40, 0x48, 0x48, 0x50, 0x50, 0x58, 0x58]
    with pytest.raises(ValueError):
        s1.size_class(200)


def test_code_record_layout():
    rec = s1.code_record(b'\x01\x02\x03\x04' + s1.END, s1.END)
    assert len(rec) == 0xc0 and rec[:2] == b'\xc0\x00' and rec[0x40:0x44] == s1.END and rec[0x44:0x46] == s1.NOP and rec[0x80:0x88] == b'\x01\x02\x03\x04' + s1.END
    assert s1.split_record(rec) == (s1.END, b'\x01\x02\x03\x04' + s1.END)


@need_store
def test_every_shdr_site_follows_the_class_rule_and_every_target_record_the_layout():
    st = _store()
    n = 0
    stale = set()
    for name, m in st.items.items():
        if m['family'] != 'esl':
            continue
        for off, kind, role, target, item, item_off in m['sites']:
            if kind != 'shdr' or not item or not item.startswith('code/'):
                continue
            rec = st.payload(item)
            assert st.payload(name)[off + 2] == s1.class_byte(len(rec)), (name, item, len(rec))
            if item_off == s1.MAIN_OFF:
                try:
                    s1.split_record(rec)              # header, preamble block with end + nops, main program ending with end, zeros after it
                except AssertionError:
                    stale.add(item)                   # bytes after the end (r2_t_2pso_*: stale content of an earlier program in the record)
            n += 1
    assert n >= 160
    assert len(stale) <= 4, sorted(stale)


@need_store
def test_rung1_spike_pair(tmp_path):
    from tools.agx3c.asm import blackbox as BB
    ok, why = BB.available()
    if not ok:
        pytest.skip(why)
    from tools.agxgen import s1_t0
    log = s1_t0.run(str(tmp_path), None)
    text = '\n'.join(log)
    assert 'record: byte-identical' in text
    ctl = open(tmp_path / (s1_t0.CTL + '.rpl'), 'rb').read()
    own = open(tmp_path / (s1_t0.OWN + '.rpl'), 'rb').read()
    g0 = './scratch/agxgen/m2/gen_t0.rpl'
    if os.path.exists(g0):
        assert ctl == open(g0, 'rb').read()
    diff = [i for i in range(len(ctl)) if ctl[i] != own[i]]
    assert len(ctl) == len(own) and 0 < len(diff) <= 4
    assert "'PASS'" in text and 'cross' in text
