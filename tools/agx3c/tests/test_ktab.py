# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The kernel-table loader."""
from tools.agx3c.interp import ktab


def test_table_has_223_generated_kernels_with_consistent_buffers():
    ks = ktab.load()
    assert len(ks) == 223
    for k in ks:
        assert len(k.exp) == k.nout and len(k.inp) >= k.nin
        assert k.code[-4:] == bytes.fromhex('0e000000')


def test_cfg_of_a_threadgroup_kernel():
    k = ktab.by_name()['g3_tg_rev_u']
    assert k.cfg.tgmem == 256 and k.cfg.grid == (64, 1, 1) and k.cfg.tgslot == 1
