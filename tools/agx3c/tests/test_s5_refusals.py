# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S5 refusals: every construct without hardware evidence is refused with `unsupported: ...` and the blocking question or the hardware status; the constructs S5
supports compile. `agx3c unsupported-s5` prints name | expected text | actual message (be/agx3c_extra_s5.c)."""
import json

import pytest

from test_s5_common import agx3c_bin, run_bin  # noqa: F401


def rows(agx3c_bin, cmd="unsupported-s5"):
    r = run_bin(agx3c_bin, cmd)
    assert r.returncode == 0, r.stderr
    return [[f.strip() for f in ln.split("|", 2)] for ln in r.stdout.splitlines()]


def test_every_s5_refusal_names_its_blocker(agx3c_bin):
    rs = rows(agx3c_bin)
    assert len(rs) == 18
    for name, expected, actual in rs:
        assert actual.startswith("unsupported: "), "%s: %s" % (name, actual)
        assert expected in actual, "%s: %s" % (name, actual)
        assert "Assertion" not in actual and "PIPELINE" not in actual


@pytest.mark.parametrize("name,blocker", [
    ("u5_push", "non-constant offset"),      # S6: constant-offset push constants are supported (R2 answered); an offset from the thread id is not
    ("u5_numwg", "g5_sr_tgdisp_x"),             # SR_TG_DISP_*: the hardware kernel read 64, the reference says groups per grid
    ("u5_atomic_result", "op10962"),
    ("u5_atomic_cmpx", "op10963"),
    ("u5_barrier_device", "0x109a"),
    ("u5_fge", "RP"),                        # float compares: replay-only status
    ("u5_ffloor", "RP"),
    ("u5_umax", "RP"),
])
def test_blockers_are_cited(agx3c_bin, name, blocker):
    got = {r[0]: r[2] for r in rows(agx3c_bin)}
    assert blocker in got[name], got[name]


def test_old_refusals_still_hold(agx3c_bin):
    got = {r[0]: r[2] for r in rows(agx3c_bin, "unsupported")}
    assert set(got) == {"u_fcmp", "u_imin", "u_frcp", "u_indirect_buffer", "u_pressure", "u_unaligned"}
    assert "RP" in got["u_fcmp"] and "RP" in got["u_imin"]


def test_an_atomic_whose_address_is_the_thread_id_compiles(agx3c_bin, tmp_path):
    r = run_bin(agx3c_bin, "compile", "k21", "--out", tmp_path, "--seeds", 1)
    assert r.returncode == 0, r.stderr
