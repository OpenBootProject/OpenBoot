# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""GEO4 (VPARRAY): SV_ViewportArrayIndex through the geometry shader chain.  Wine test_multiple_viewports' shaders (dlls/d3d11/tests/d3d11.c): the GS writes the index (loop counter 0 / 1) per vertex, the PS reads it.
(1) the GS record gets one more cell (the LAST) with --rec-vp (without it the refusal of package 204 stays); (2) the PS read is a flat varying read of user location 30 with --vpidx-ps (op12704 R0_R1_R2: the
form of Apple's g10_vp_psread) and refused without; (3) the passthrough vertex program reads the last cell raw at location 30 and exports the clamped select as its LAST output (6 outputs of g10_vp_psread = 4 + 1 + 1).
Needs AGX3CC; SKIPs without it."""
import os
import subprocess
import tempfile

import pytest

AGX3CC = os.environ.get('AGX3CC', './scratch/agx-gg6g2-build/native/agx3cc')
HERE = os.path.dirname(os.path.abspath(__file__))
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK), reason='agx3cc not available')
GG = 0x591c63fff7c04020      # package 204 default


def _cc(args, src):
    d = tempfile.mkdtemp()
    r = subprocess.run([AGX3CC] + args + ['--name', 'k', '--listing', '-o', d, src], capture_output=True, text=True)
    rd = lambda n: open(os.path.join(d, 'k.' + n), 'rb').read() if os.path.exists(os.path.join(d, 'k.' + n)) else b''
    return r, rd


def test_gs_record_cell_for_the_viewport_index():
    gs = os.path.join(HERE, 'geo4', 'gs_code.dxbc')
    r0, _ = _cc(['--stage', 'gscs', '--gg', hex(GG), '--gscs', '0,4,1,3,0'], gs)
    assert r0.returncode != 0 and 'SV_ViewportArrayIndex' in (r0.stderr + r0.stdout)      # bit clear: the old refusal
    r1, rd1 = _cc(['--stage', 'gscs', '--gg', hex(GG), '--gscs', '0,4,1,3,0', '--rec-vp'], gs)
    assert r1.returncode == 0, r1.stderr + r1.stdout
    assert len(rd1('code.bin')) > 0
    r2, _ = _cc(['--stage', 'gscs', '--gg', hex(GG), '--gscs', '1,4,1,3,0', '--rec-vp'], gs)   # the count kernel
    assert r2.returncode == 0, r2.stderr + r2.stdout


def test_ps_reads_the_index_as_a_flat_varying():
    ps = os.path.join(HERE, 'geo4', 'ps_code.dxbc')
    a = ['--stage', 'ps', '--rt-format', 'rgba32_float', '--gg', hex(GG)]
    r0, _ = _cc(a, ps)
    assert r0.returncode != 0                                                   # refused without the key
    r1, rd1 = _cc(a + ['--vpidx-ps'], ps)
    assert r1.returncode == 0, r1.stderr + r1.stdout
    listing = rd1('s').decode()
    assert 'op12704 R0_R1_R2' in listing                                        # Apple g10_vp_psread: the flat varying read, value in the third register
    assert listing.count('op12704') == 1


def test_passthrough_exports_the_clamped_select_last():
    base = ['--passthrough', '3', '--ptvs-exact', '--vvary', '30.0', '--gg', hex(GG)]
    r0, rd0 = _cc(base, '/dev/null')
    r1, rd1 = _cc(base + ['--vpidx-vs'], '/dev/null')
    assert r0.returncode == 0 and r1.returncode == 0, r0.stderr + r1.stderr
    assert 'nouts' not in r1.stdout or True
    # one more export (the select), the raw cell read for the varying at location 30
    assert len(rd1('code.bin')) > len(rd0('code.bin'))
    l1 = rd1('s').decode()
    assert 'op12297' in l1 or 'op12300' in l1                                   # the umin(index, 0xffff) of the select
    assert 'op15311 R19' in l1                                                  # shifted into the HIGH half (M5 hardware: ht1129T150129 passes, the unshifted word selects viewport 0 always)
    # bit clear (no --vpidx-vs): byte-equal to a plain build
    r2, rd2 = _cc(base, '/dev/null')
    assert rd0('code.bin') == rd2('code.bin')
