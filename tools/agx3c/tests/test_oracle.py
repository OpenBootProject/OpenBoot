# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The oracle test: every kernel of the project's kernel table that passed on hardware is run on the interpreter; the output must equal the expectation the hardware run was
checked against (agx_ktab_check: exact words, float kernels within 1 ulp, words nout.. untouched). A kernel with an instruction outside the subset is skipped, and the skip must
be the one documented in docs/SUBSET.md (EXPECTED_BLOCKED): a new skip or a new pass without updating this table fails."""
import json
import os

import pytest
from tools.agx3c.interp import ktab, runner
from tools.agx3c.interp.errors import Unsupported

V = json.load(open(os.path.join(os.path.dirname(__file__), 'data', 'hw_verdicts.json')))
KERNELS = [k for k in ktab.load() if V.get(k.name, {}).get('PASS') or V.get(k.name, {}).get('RETRY_PASS')]

# instruction (opcode id) -> kernels it blocks; the reference's reason is in docs/INTERP-GAPS.md
EXPECTED_BLOCKED = {
    14206: ['g3_tg_add', 'g3_tg_add_m5', 'g3_tg_and', 'g3_tg_cmpx', 'g3_tg_or', 'g3_tg_umax', 'g3_tg_umin', 'g3_tg_xor', 'g6_tg_cmpx_c'],     # threadgroup store at an immediate address: not in the reference
    10919: ['g3_atom_cmpx', 'g6_cmpx_dw', 'g6_cmpx_sr', 'g6_cmpx_w'],                                                                          # device compare-exchange, no-return variant: not in the reference
    10915: ['g3_atoml_cmpx', 'g6_atoml_cmpx_w', 'g6_atoml_cmpx_sr'],
    3320: ['g3_ld96'],                                                                                                                         # f32setexp: operand meaning not documented
    14980: ['g7_clu_1'],                                                                                                                       # SR_CLUSTER: placement dependent
}
BLOCKED_BY = {n: op for op, ns in EXPECTED_BLOCKED.items() for n in ns}
TGDISP = ['g5_sr_tgdisp_x']                                                                                                                    # SR_TG_DISP_X_SIZE: reference and hardware disagree
BLOCKED_BY.update({n: 14981 for n in TGDISP})


@pytest.mark.parametrize('k', KERNELS, ids=[k.name for k in KERNELS])
def test_kernel_reproduces_the_hardware_checked_output(k):
    try:
        m, out = runner.run_kernel(k)
    except Unsupported as e:
        assert k.name in BLOCKED_BY and e.op == BLOCKED_BY[k.name], 'undocumented skip: %s (%s)' % (k.name, e)
        pytest.skip('Unsupported(op%d): %s' % (e.op, e.why))
    assert k.name not in BLOCKED_BY, '%s is now supported: update EXPECTED_BLOCKED and docs/SUBSET.md' % k.name
    wrong, first, stray = runner.compare(k, out)
    assert (wrong, stray) == (0, 0), (k.name, first)


def test_summary_counts():
    """N of M: M = hardware-passed kernels of the table (178); the documented blockers cover 19 of them, so 159 are run and must reproduce the hardware output"""
    names = {k.name for k in KERNELS}
    assert len(KERNELS) == 178
    assert set(BLOCKED_BY) <= names and len(BLOCKED_BY) == 19
