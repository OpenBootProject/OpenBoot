# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""tools/host/powerlog.py: the `power` line (openboot/src/dbg/dbg_power.c), the answer for a run, the log. No hardware."""
import importlib.util, pathlib

import pytest

P = pathlib.Path(__file__).resolve().parents[2] / "tools" / "host" / "powerlog.py"
spec = importlib.util.spec_from_file_location("powerlog", P)
pl = importlib.util.module_from_spec(spec)
spec.loader.exec_module(pl)

# the line test_power.c expects, so that the two sides cannot drift apart
C_TEST = (P.parents[2] / "tests" / "dbg_host" / "test_power.c").read_text()
LINE = ("power: page=live age=120ms mains=0 charging=0 batt=42% batt_i=-5321mA batt_v=11800mV batt_t=31.5C psys=61250mW pdc=0mW lid=? batt_full=? gpu=85.0C gpu_hot=92.3C cpu=69.9C "
        "fan0=1350rpm fan1=1459rpm guard=NORMAL t_eff=84.3C floor=none floor_cleared=0 floor_stray=0 src_age=320ms batt_age=1620ms pwr_age=420ms gpu_age=720ms cpu_age=130ms smc_ok=500 smc_err=0 smc_to=0")


def test_the_line_is_the_one_the_monitor_prints():
    a, b = LINE.split("fan0=")
    assert a in C_TEST and "fan0=" + b in C_TEST
    d = pl.parse(LINE + "\n")
    assert d["mains"] == 0 and d["batt"] == 42 and d["batt_i"] == -5321 and d["gpu"] == 85.0 and d["guard"] == "NORMAL" and d["page"] == "live"
    assert pl.parse(LINE.replace("gpu=85.0C", "gpu=?"))["gpu"] is None


@pytest.mark.parametrize("text", ["", "unknown command: power", "power: not resident", "power: busy"])
def test_other_answers_are_no_reading(text):
    assert pl.parse(text) is None
    assert pl.may_start([pl.parse(text)] * 10)[0] is None


def state(**kw):
    d = dict(page="live", src_age=300, pwr_age=300, mains=1, charging=1, batt_i=4761, batt=79, psys=31400, pdc=95000)
    d.update(kw)
    return d


@pytest.mark.parametrize("kw,want", [
    ({}, True),
    (dict(batt=4, batt_i=-59, pdc=12895, psys=11398), False),             # read on 2026-12-22: connected and "charging", and the battery drains
    (dict(batt=80, batt_i=-1, pdc=30000, psys=31000), False),
    (dict(mains=0, charging=0), True),                                    # the flags do not count, the current and the watts do
    (dict(mains=None, charging=None), True),
    (dict(batt=100, batt_i=0, pdc=13000, psys=13000), True),              # full and idle: little comes in, the battery is the margin
    (dict(batt=51, pdc=20000, psys=15000), True),
    (dict(batt=50, pdc=59900, psys=15000), False),
    (dict(batt=50, pdc=60000, psys=15000), True),
    (dict(batt=30, pdc=90000), False),
    (dict(batt=31, pdc=90000), True),
    (dict(batt=None, pdc=59000), False),
    (dict(batt=None, pdc=90000), True),
    (dict(batt=90, batt_i=0, pdc=20000, psys=21500), False),              # current says 0, the watts say no
    (dict(batt=90, batt_i=0, pdc=20000, psys=20900), True),               # within the slack
    (dict(batt_i=None), None),
    (dict(pdc=None), None),
    (dict(psys=None), None),
    (dict(page="stale"), None),
    (dict(src_age=None), None),
    (dict(pwr_age=5001), None),
])
def test_may_start(kw, want):
    assert pl.may_start([state(**kw)] * 10)[0] is want


def test_the_average_counts_and_not_one_reading():
    dip = [state(batt_i=3000)] * 9 + [state(batt_i=-4000)]
    assert pl.may_start(dip)[0] is True
    peak = [state(batt_i=-300)] * 9 + [state(batt_i=2000)]
    assert pl.may_start(peak)[0] is False


def test_too_few_readings_are_no_answer():
    assert pl.may_start([])[0] is None
    assert pl.may_start([state()] * 4)[0] is None
    assert pl.may_start([state()] * 8 + [None] * 2)[0] is True
    assert pl.may_start([state()] * 7 + [None] * 3)[0] is None


def test_the_limits_are_options():
    d = [state(batt=40, pdc=45000)] * 10
    assert pl.may_start(d)[0] is False
    assert pl.may_start(d, load_w=40)[0] is True
    assert pl.may_start(d, free_batt=35)[0] is True


def test_collect_reads_over_the_whole_time_and_keeps_failures():
    t = [0.0]
    n = [0]

    def read():
        n[0] += 1
        if n[0] == 2:
            raise ConnectionError("link down")
        return LINE

    ds, last = pl.collect(read, 30, now=lambda: t[0], sleep=lambda s: t.__setitem__(0, t[0] + s))
    assert len(ds) == 11 and ds[1] is None and ds[0]["batt"] == 42 and last == LINE and t[0] == 30


def test_the_log_survives_a_dead_link_and_keeps_its_pace(tmp_path):
    t = [0.0]
    answers = iter([LINE, ConnectionError("link down"), "power: busy", LINE])

    def read():
        x = next(answers)
        t[0] += 0.1
        if isinstance(x, Exception):
            raise x
        return x

    with open(tmp_path / "l", "a") as f:
        n = pl.log(read, f, 5, 20, now=lambda: t[0], sleep=lambda s: t.__setitem__(0, t[0] + s))
    rows = (tmp_path / "l").read_text().splitlines()
    assert n == 2 and len(rows) == 4
    assert "NO READING: ConnectionError link down" in rows[1] and "NO READING: power: busy" in rows[2]
    assert rows[3].endswith(LINE)


def test_the_log_ends_with_the_run(tmp_path):
    left = [3]

    def running():
        left[0] -= 1
        return left[0] > 0

    with open(tmp_path / "l", "a") as f:
        pl.log(lambda: LINE, f, 5, None, running, now=lambda: 0.0, sleep=lambda s: None)
    assert (tmp_path / "l").read_text().count("\n") == 1


def test_a_missing_link_is_not_a_yes(monkeypatch, capsys):
    monkeypatch.setattr(pl, "link", lambda: (_ for _ in ()).throw(ConnectionRefusedError("no daemon")))
    assert pl.main(["may-start", "--over", "0"]) == 2
    assert "unknown" in capsys.readouterr().out
