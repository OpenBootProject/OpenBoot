# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""RELATCH: a 32-bit vec3 load_ubo / load_ssbo of which only some components are read must not leave dead ld32 that write the live component's register.
Before the fix agx3_isel.c split the vec3 into three ld32 (components 0..2); the dead .x / .y loads got the same register as the live .z, all token 8 under one wait, and on the M5
the register ended with .x or .y (win/apps/cbraceprobe: 2912 of 8M words wrong, values exactly cb.x / cb.y; Diligent tutorial29_oit: ScreenSize.x became MaxOpacity, stores 4 GiB past the
UAV, MMU fault, firmware self-stop, restart_latched).  Rule checked here on the listing: a device load's destination register is read before any other load writes it.
KMDLATCH: on trunk the fix is the DEADLD bit (CSSORT4, in the default of package 210 since def210), not unconditional as on a development stream: the compile passes --gg with DEADLD (bit number
read from win/gpu/agxumd/gg_bits.tsv, as test_uav2.py does), so the test checks the path the package ships.
  AGX3CC=<agx3cc of this tree> pytest test_relatch.py"""
import os
import re
import subprocess
import tempfile

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, 'data', 'relatch')
AGX3CC = os.environ.get('AGX3CC', './scratch/agx-relatch-build/native/agx3cc')
TSV = os.path.join(HERE, '..', '..', '..', 'win', 'gpu', 'agxumd', 'gg_bits.tsv')
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK), reason='agx3cc (native compiler) not available')
LOADS = {'13555', '13519', '13564', '13573', '13582'}


def bit(name):
    m = re.search(r'^(\d+)\t%s\t' % name, open(TSV).read(), re.M)
    return 1 << int(m.group(1)) if m else 0      # a retired bit (#retired line, GGRETIRE7): unconditional, no mask bit


DEADLD = bit('DEADLD')


def listing(name):
    d = tempfile.mkdtemp()
    r = subprocess.run([AGX3CC, '--stage', 'cs', '--gg', hex(DEADLD), '--compact-slots', '--listing', '-o', d, '--name', 'k', os.path.join(DATA, name)], capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr
    return [ln.strip() for ln in open(os.path.join(d, 'k.s')) if ln.strip()]


def regs(tok):
    return set(re.findall(r'R\d+', tok))


def waw_hazards(lines):
    bad = []
    for i, ln in enumerate(lines):
        m = re.match(r'op(\d+) ([^,]+),', ln)
        if not m or m.group(1) not in LOADS:
            continue
        dst = regs(m.group(2))
        for later in lines[i + 1:]:
            mm = re.match(r'op(\d+) ([^,]+),(.*)', later)
            if mm is None:
                break                                  # a label: control flow, stop
            if regs(mm.group(3)) & dst:
                break                                  # the value is read first
            if mm.group(1) in LOADS and regs(mm.group(2)) & dst:
                bad.append((ln, later))
                break
    return bad


@pytest.mark.parametrize('name', ['oit_clear_cs.dxil', 'sort_transpose_cs.dxil', 'cbrace_z_cs.dxil', 'cbrace_y_cs.dxil'])
def test_no_dead_load_writes_a_live_load_register(name):
    assert waw_hazards(listing(name)) == []


def test_oit_clear_reads_only_screen_size_x_in_the_body():
    lds = [ln for ln in listing('oit_clear_cs.dxil') if ln.startswith('op13555 ')]
    assert len(lds) == 1 and ', #0x58, #0x4' in lds[0], lds
