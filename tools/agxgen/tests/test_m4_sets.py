# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""M4 sets: files written for a few combinations are well formed (container, expectation, pixel file, mask), without hardware."""
import json
import os
import struct
import sys
import zlib

import pytest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
from tools.agxgen import container as C                 # noqa: E402
from tools.agxgen.m4 import make, run as M4RUN          # noqa: E402

from corpus import needs_data                            # noqa: E402

NAMES = ['a01_depth_zrange_cull_scissor', 'a05_stencil_ref_masks', 'a08_d16_zrange_scissor', 'a09_depthonly_zrange_cull', 'b04_msaa4_scissor_vp_cull', 'b07_mrt4_scissor_vp_cull',
         'b08_bgra8_scissor_cull_clear', 'b13_msaa4_depth_cull_zrange']


@pytest.fixture(scope='module')
def written(tmp_path_factory):
    out = str(tmp_path_factory.mktemp('m4sets'))
    rows = {n: M4RUN.write_combo(n, out) for n in NAMES}
    return out, rows


@needs_data
@pytest.mark.parametrize('name', NAMES)
def test_set_files_are_well_formed(written, name):
    out, rows = written
    base = os.path.join(out, 'gen_c_' + name)
    for ext in ('.rpl', '.crc', '.exp', '.txt', '.json'):
        assert os.path.getsize(base + ext) > 0, ext
    blob = open(base + '.rpl', 'rb').read()
    c = C.Container.read(base + '.rpl', strict=True)
    assert len(blob) <= 0x100000 and len(c.segments) <= 40
    e = C.Expected.from_bytes(open(base + '.exp', 'rb').read(), strict=True)
    assert len(blob) > 0 and len(e.targets) >= 1
    assert json.load(open(base + '.json')) == make.description(name)
    txt = open(base + '.txt').read()
    assert 'VERDICT RULE' in txt and 'NO CAPTURE has this combination' in txt and make.COMBOS[name].new in txt
    assert rows[name]['check_a']['unexplained'] == [] and rows[name]['check_b'] is True


@needs_data
def test_pixel_files_and_masks(written):
    out, rows = written
    for name in ('a01_depth_zrange_cull_scissor', 'b04_msaa4_scissor_vp_cull', 'b08_bgra8_scissor_cull_clear'):
        base = os.path.join(out, 'gen_c_' + name)
        b = open(base + '.rgba', 'rb').read()
        assert b[:8] == b'AGXRGB01'
        ver, w, h, z, off, crc = struct.unpack_from('<6I', b, 8)
        assert (ver, w, h, z, off) == (1, 64, 64, 0, 0x20) and len(b) == 0x20 + w * h * 4 and zlib.crc32(b[0x20:]) & 0xffffffff == crc
        m = open(base + '.mask', 'rb').read()
        assert m[:8] == b'AGXMSK01' and struct.unpack_from('<3I', m, 8) == (64, 64, 0) and len(m) == 0x14 + 64 * 64
    # bgra8: the file is the monitor's RGBA view (swizzled back): the red-orange pixel of the quad (1, 0.25, 0) reads ff 40 00 ff
    b = open(os.path.join(out, 'gen_c_b08_bgra8_scissor_cull_clear.rgba'), 'rb').read()
    assert b[0x20 + 4 * (35 * 64 + 30):0x20 + 4 * (35 * 64 + 30) + 4] == bytes([0xff, 0x40, 0x00, 0xff])


@needs_data
def test_other_targets_and_the_missing_pixel_file(written):
    out, rows = written
    assert os.path.exists(os.path.join(out, 'gen_c_b07_mrt4_scissor_vp_cull.color3.bin'))               # MRT: targets 1..3 as raw bytes + mask (no monitor read-back path)
    assert os.path.exists(os.path.join(out, 'gen_c_a05_stencil_ref_masks.stencil.bin')) and os.path.exists(os.path.join(out, 'gen_c_a05_stencil_ref_masks.depth.mask'))
    assert not os.path.exists(os.path.join(out, 'gen_c_a09_depthonly_zrange_cull.rgba'))                # depth only: no colour image
    assert os.path.exists(os.path.join(out, 'gen_c_a09_depthonly_zrange_cull.depth.bin'))
    assert rows['b13_msaa4_depth_cull_zrange'].get('not_compared') == ['depth']                        # the multisample depth has no read-back
    assert not os.path.exists(os.path.join(out, 'gen_c_b13_msaa4_depth_cull_zrange.depth.bin'))
    assert rows['a08_d16_zrange_scissor']['rgba'] is True                                              # colour target of the depth16 pass
    txt = open(os.path.join(out, 'gen_c_b13_msaa4_depth_cull_zrange.txt')).read()
    assert 'NOT COMPARED' in txt
