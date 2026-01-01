# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""VKD3DB (vkd3d tgsm :420-435): VKD3DCSLOC = the compute dynamic-local lowering of OITCHAIN part B3, alone."""
import os
import pytest
from test_oitchain import bit, compile_cs, DEFAULT, AGX3CC, DXC, HERE

pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DXC, os.X_OK), reason='agx3cc (native compiler) or dxc not available')
CSLOC = bit('VKD3DCSLOC')


def test_twin_define_matches_the_registry():
    ir = open(os.path.join(HERE, '..', 'be', 'agx3_ir.h')).read()
    assert CSLOC and '#define AGX3_GG_VKD3DCSLOC (1ull << %d)' % (CSLOC.bit_length() - 1) in ir


def test_dynamic_local_refused_at_the_default_compiled_with_the_bit():
    rc, out, _ = compile_cs('t_oit_dynlocal_cs', DEFAULT)
    assert rc != 0 and 'NIR instruction' in out
    rc, out, lines = compile_cs('t_oit_dynlocal_cs', DEFAULT | CSLOC)
    assert rc == 0, out
    assert lines


def test_kernel_without_a_dynamic_array_is_byte_identical_with_the_bit():
    rc0, _, l0 = compile_cs('t_oit_cs_real', DEFAULT, 'CreatePrefixSum_Pass0_CS')
    rc1, _, l1 = compile_cs('t_oit_cs_real', DEFAULT | CSLOC, 'CreatePrefixSum_Pass0_CS')
    assert rc0 == 0 and rc1 == 0 and l0 == l1
