# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""G6DEC: compute / blit command records and the CDM stream walk of tools/agxcap/extract.py (the g6 capture trip, 2026-11-28); skips without the dumps"""
import os, struct, pytest
import capture


G6 = './scratch/agxcap-m5-2026-11-28-g6/scenes'


def _g6(name):
    d = os.path.join(G6, name)
    if not os.path.isdir(d): pytest.skip('g6 capture absent')
    return d


def test_g6_compute_record_is_found_and_render_records_stay_render_only():
    """G6DEC: the compute / blit command (usz 0x268) is a record of its own kind; the default record list (render kinds) does not change"""
    c = capture.Cap(_g6('g6_cs_ind_4x2x1_t32'))
    try:
        assert c.records() == []
        r = c.records(capture.COMPUTE_KINDS)
        assert len(r) == 1 and r[0]['kind'] == 'compute' and r[0]['S'] == 0x358 and len(r[0]['tail']) == 0x28
        assert struct.unpack_from('<Q', r[0]['rec'], 0)[0] == 0x100000b0000       # CDM stream VA
    finally:
        c.close()


def test_g6_extract_walks_direct_indirect_and_multi_dispatch_streams():
    import importlib.util
    sp = importlib.util.spec_from_file_location('agxcap_extract', os.path.join(os.path.dirname(__file__), '..', '..', 'agxcap', 'extract.py'))
    m = importlib.util.module_from_spec(sp); sp.loader.exec_module(m)
    c = capture.Cap(_g6('g6_cs_ind_4x2x1_t32'))
    try:
        L = [x[1] for x in m.walk(c, 0x100000b0000, 0x100000b0028) if x[0] == 'launch']
        assert len(L) == 1 and L[0]['indirect'] and L[0]['w0'] == 0x08880000 and L[0]['args'] == 0x1000001d100 and L[0]['local'] == (32, 1, 1)
        assert struct.unpack('<3I', c.gread(L[0]['args'], 12)) == (4, 2, 1)
    finally:
        c.close()
    c = capture.Cap(_g6('g6_genmips_up'))
    try:
        it = m.walk(c, 0x100000f0000, 0x100000f011c)
        L = [x[1] for x in it if x[0] == 'launch']
        assert [l['threads'][0] for l in L] == [32, 16, 8, 4, 2, 1] and it[0] == ('barrier', 0x100000f0000, 0x60000160) and it[-1][0] == 'end'
        assert [l['w0'] for l in L] == [0x00880000] * 5 + [0x00800000]     # bit 19 clear only for the 1x1 grid
    finally:
        c.close()
