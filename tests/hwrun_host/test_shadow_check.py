# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The shadow line of the install slot (firmware: obslot_boot.c, `shadow: window old=.. new=.. verdict=.. src=.. path=..`), judged by hw-run and the host model
tools/slot/expect.py. Recorded-style console text is built here in the exact formats the firmware prints (nvme_s1.h, nvme_gpt.c, obslot_boot.c): agree, differ, missing."""
import os, pathlib, sys

import pytest

import test_hwrun as T

hw = T.hw
ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "slot"))
import expect as X          # noqa: E402
import gptmodel as G        # noqa: E402
import obslot as O          # noqa: E402

NSZE = 0xE8F5C29
LOG = G.uid(9)
ENTS = [  # index, type, unique, first, last
    (0, G.T_APFS_ISC, G.uid(1), 6, 0x22605),
    (1, G.T_APFS, G.uid(2), 0x22606, 0x9FFFFFF),
    (2, G.T_BASIC, LOG, 0xE779900, 0xE788BFF),
    (3, G.T_ESP, G.uid(3), 0xA000100, 0xA0FFFFF),
    (4, G.T_MSR, G.uid(4), 0xA100000, 0xA1FFFFF),
    (5, G.T_BASIC, G.uid(5), 0xA200000, 0xE7798FF),
    (6, G.T_RECOVERY, G.uid(6), 0xE7B5C2F, 0xE8F5C23),
]
AREA = (0xA000100, 0xE7798FF)
NGUID, EUI = bytes(range(1, 17)), bytes(range(0x21, 0x29))
VGID = bytes(range(0x61, 0x71))
DISK = b"\x77" * 16


def entry_rows():
    rows = [bytes(128)] * 128
    for i, t, u, f, l in ENTS:
        rows[i] = G.entry(t, u, f, l, 0, "x%d" % i)
    return rows


def slot_bytes(mode=2, **over):
    rows = entry_rows()
    apple = [rows[i] for i, t, u, f, l in ENTS if (l < AREA[0] or f > AREA[1]) and u != LOG]
    f = dict(install_id=bytes(16), vgid=VGID, disk_guid=DISK, nguid=NGUID, eui64=EUI, nsze=NSZE, lba_bytes=4096, mode=mode, area_first=AREA[0], area_last=AREA[1],
             apple_entries=apple, sealed_by="test")
    if mode == 2:
        f.update(log_guid=LOG, log_first=0xE779900, log_last=0xE788BFF)
    f.update(over)
    return O.pack(f)


def guid_text(b):
    import uuid
    return str(uuid.UUID(bytes_le=b))


def console(vgid="ok", cut=False, nsze=NSZE, mutate=None):
    """The console lines of S1's report and the slot line, in the firmware's formats."""
    lines = ["nvme: idns nsze=0x%x ncap=0x%x lbads=12 nlbaf=1 flbas=0 nguid=%s eui64=%s noiob=0" % (nsze, nsze, NGUID.hex(), EUI.hex()),
             "gpt: primary crc=ok backup crc=ok match=1 alt=%x last_usable=%x entries=%d" % (NSZE - 1, NSZE - 6, len(ENTS)),
             "obslot: id=00000000 vgid=%s mode=2 src=sideload-shadow" % vgid]
    for i, t, u, f, l in ENTS:
        if mutate:
            f, l = mutate(i, f, l)
        lines.append("gpt: part %d first=0x%x last=0x%x type=%s uniq=%s name=x%d" % (i, f, l, guid_text(t), guid_text(u), i))
    if cut:
        lines.append("gpt: 3 more lines not shown (monitor nvme)")
    return "\n".join(lines) + "\n"


WIN = "%d-%d+%d-%d" % (AREA[0], AREA[1], 0xE779900, 0xE788BFF)


def line(old=WIN, new=WIN, verdict="agree", src="sideload-shadow", path="ans-native"):
    return "shadow: window old=%s new=%s verdict=%s src=%s path=%s" % (old, new, verdict, src, path)


# ---- the host model of new= ----
def test_model_gives_the_window_and_the_log_window():
    assert X.expected_new(slot_bytes(), console()) == WIN


def test_model_empty_slot_is_refused_slot_empty():
    assert X.expected_new(bytes(O.REGION_SIZE), console()) == "refused:slot-empty"


def test_model_readonly_slot():
    assert X.expected_new(slot_bytes(mode=0), console()) == "refused:slot-readonly"


def test_model_vgid_follows_the_firmwares_own_vgid_state():
    assert X.expected_new(slot_bytes(), console(vgid="DIFFERS")) == "refused:slot-vgid"
    assert X.expected_new(slot_bytes(), console(vgid="unknown")) == "refused:slot-vgid"


def test_model_sees_a_resized_apple_entry():
    c = console(mutate=lambda i, f, l: (f, l - 0x2000) if i == 6 else (f, l))
    assert X.expected_new(slot_bytes(), c) == "refused:apple-entries"


def test_model_cannot_judge_a_cut_gpt_or_a_missing_idns_line():
    assert X.expected_new(slot_bytes(), console(cut=True)).startswith("unknown:")
    assert X.expected_new(slot_bytes(), "gpt: nothing\n").startswith("unknown:")


def test_model_sees_a_geometry_mismatch():
    assert X.expected_new(slot_bytes(nsze=NSZE + 8), console()) == "refused:slot-geometry"


# ---- the line judge ----
def test_judge_agree_and_slot_empty_pass():
    assert X.judge_shadow_line(line())[0]
    assert X.judge_shadow_line(line(new="refused:slot-empty", verdict="slot-empty", src="none"))[0]
    assert X.judge_shadow_line(line(old="refused:no-gpt", new="refused:slot-empty", verdict="slot-empty", src="none"))[0]
    assert X.judge_shadow_line(line(old="refused:a", new="refused:b", verdict="both-refused"))[0]


@pytest.mark.parametrize("new,verdict", [("1-2", "disagree"), ("refused:apple-entries", "new-refused")])
def test_judge_failing_verdicts_fail(new, verdict):
    ok, why = X.judge_shadow_line(line(new=new, verdict=verdict))
    assert not ok and verdict in why


def test_judge_old_refused_new_window_fails():
    ok, why = X.judge_shadow_line(line(old="refused:x", verdict="old-refused"))
    assert not ok and "old-refused" in why


def test_judge_verdict_must_follow_from_old_and_new():
    ok, why = X.judge_shadow_line(line(new="1-2", verdict="agree"))
    assert not ok and "rule says disagree" in why
    ok, why = X.judge_shadow_line(line(old="refused:x", new="refused:y", verdict="agree"))
    assert not ok


def test_judge_mediator_path_does_not_judge_the_second_window():
    one = "%d-%d" % AREA
    assert X.judge_shadow_line(line(old=one, new=WIN, path="nvme-med"))[0]
    assert not X.judge_shadow_line(line(old=one, new=WIN, path="ans-native", verdict="agree"))[0]


@pytest.mark.parametrize("bad", ["shadow: window old=1-2 new=1-2", "shadow: window old=x new=1-2 verdict=agree src=none path=p", "shadow: window old=1-2 new=1-2 verdict=maybe src=none path=p"])
def test_judge_malformed_lines_fail(bad):
    assert not X.judge_shadow_line(bad)[0]


def test_judge_new_must_equal_the_models():
    assert X.judge_shadow_line(line(), WIN)[0]
    ok, why = X.judge_shadow_line(line(new="%d-%d" % AREA, old="%d-%d" % AREA), WIN)
    assert not ok and "expects" in why
    assert X.judge_shadow_line(line(), "unknown:gpt-lines-cut")[0]       # the model could not judge: no claim


# ---- through the event matcher ----
def feed(ev, text, shadow=None):
    t = 0.0
    for l in text.splitlines():
        t += 0.1
        ev.console(t, "[uptime %.3f] %s" % (t, l))
    if shadow is not None:
        ev.console(t + 0.1, "[uptime %.3f] %s" % (t + 0.1, shadow))


def test_events_agree_with_the_model():
    ev = hw.Events()
    ev.shadow_slot = slot_bytes()
    feed(ev, console(), line())
    assert ev.shadow_n == 1 and "shadow" in ev.seen and "shadow-bad" not in ev.seen
    assert ev.shadow_verdicts == ["agree"]
    assert X.end_problem(True, ev.shadow_n, None) is None


def test_events_differ_from_the_model_is_bad():
    ev = hw.Events()
    ev.shadow_slot = slot_bytes()
    feed(ev, console(), line(old="%d-%d" % (AREA[0] + 1, AREA[1]), new="%d-%d" % (AREA[0] + 1, AREA[1]), verdict="agree", path="nvme-med"))
    assert "shadow-bad" in ev.seen and "expects" in ev.seen["shadow-bad"][1]


def test_events_disagree_is_bad_without_a_slot_file_too():
    ev = hw.Events()
    feed(ev, "", line(new="1-2", old="3-4", verdict="disagree"))
    assert "shadow-bad" in ev.seen


def test_events_missing_line_is_a_problem_only_when_a_slot_was_given():
    ev = hw.Events()
    feed(ev, console())
    assert ev.shadow_n == 0
    assert "never showed" in X.end_problem(True, ev.shadow_n, None)
    assert X.end_problem(False, ev.shadow_n, None) is None


def test_events_ring_lines_judge_but_are_not_counted():
    ev = hw.Events()
    ev.ring_line(1.0, line(new="1-2", old="3-4", verdict="disagree"))
    assert ev.shadow_n == 0 and "shadow-bad" in ev.seen


def test_check_abort_raises_on_a_bad_shadow_line(tmp_path):
    r = hw.Run(T.args("boot"), link=None, rundir=str(tmp_path))
    r.ev.add(1.0, "shadow-bad", "console", "shadow verdict disagree: old=1-2 new=3-4")
    with pytest.raises(hw.Stop) as e:
        r.check_abort()
    assert e.value.kind == "EXPECT" and "shadow compare failed" in e.value.reason


# ---- the option ----
def write_slot(tmp_path, data):
    p = tmp_path / "s.bin"
    p.write_bytes(data)
    return str(p)


def test_shadow_slot_check_accepts_a_valid_read_only_run(tmp_path):
    assert hw.shadow_slot_check("boot", True, None, ["NVME_NO_WRITE=1"], write_slot(tmp_path, slot_bytes())) is None


@pytest.mark.parametrize("profile,kc,reason,flags", [("probe", True, None, []), ("boot", False, None, []), ("boot", True, "why", []), ("boot", True, None, ["NVME_NO_WRITE=0", "NVME_WRITE_GATE=g"])])
def test_shadow_slot_check_refuses_other_runs(tmp_path, profile, kc, reason, flags):
    assert hw.shadow_slot_check(profile, kc, reason, flags, write_slot(tmp_path, slot_bytes())) is not None


def test_shadow_slot_check_refuses_an_unusable_slot_file(tmp_path):
    assert "not a valid slot" in hw.shadow_slot_check("boot", True, None, [], write_slot(tmp_path, bytes(O.REGION_SIZE)))
    assert "bytes" in hw.shadow_slot_check("boot", True, None, [], write_slot(tmp_path, slot_bytes()[:100]))
    assert "cannot read" in hw.shadow_slot_check("boot", True, None, [], str(tmp_path / "nope"))
    bad = bytearray(slot_bytes())
    bad[300] ^= 1
    assert "not a valid slot" in hw.shadow_slot_check("boot", True, None, [], write_slot(tmp_path, bytes(bad)))


def test_the_cli_prints_the_expected_new(tmp_path, capsys):
    c = tmp_path / "console.log"
    c.write_text(console())
    assert X.main(["--slot", write_slot(tmp_path, slot_bytes()), "--console", str(c)]) == 0
    assert capsys.readouterr().out.strip() == "new=" + WIN


# ---- --require-shadow (H1: no slot file, the lines themselves are required) ----
def test_require_shadow_fails_without_any_obslot_line():
    ev = hw.Events()
    feed(ev, "nvme: build NO_WRITE=1\n")
    assert "obslot" in X.end_problem(False, ev.shadow_n, None, True, ev.obslot_n)


def test_require_shadow_fails_with_obslot_but_no_shadow_line():
    ev = hw.Events()
    feed(ev, "obslot: none (sideloaded, no parent slot) src=none\n")
    assert ev.obslot_n == 1 and ev.shadow_n == 0
    assert "shadow: window" in X.end_problem(False, ev.shadow_n, None, True, ev.obslot_n)


def test_require_shadow_passes_with_both_lines_and_no_slot_file():
    ev = hw.Events()
    feed(ev, "obslot: none (sideloaded, no parent slot) src=none\n", line(new="refused:slot-empty", verdict="slot-empty", src="none"))
    assert ev.obslot_n == 1 and ev.shadow_n == 1
    assert X.end_problem(False, ev.shadow_n, None, True, ev.obslot_n) is None


def test_require_shadow_still_fails_on_a_bad_line():
    ev = hw.Events()
    feed(ev, "obslot: x src=none\n", line(new="1-2", old="3-4", verdict="disagree"))
    assert "shadow compare failed" in X.end_problem(False, ev.shadow_n, ev.seen["shadow-bad"][1], True, ev.obslot_n)


def test_without_the_flag_a_silent_console_is_not_a_problem():
    assert X.end_problem(False, 0, None) is None


@pytest.mark.parametrize("profile,kc,reason,flags,ok", [("boot", True, None, ["NVME_NO_WRITE=1"], True), ("boot", True, None, [], True), ("probe", True, None, [], False),
                                                         ("boot", False, None, [], False), ("boot", True, "why", [], False), ("boot", True, None, ["NVME_NO_WRITE=0"], False),
                                                         ("boot", True, None, ["NVME_WRITE_GATE=g"], False)])
def test_require_shadow_check_is_a_read_only_gate(profile, kc, reason, flags, ok):
    assert (hw.require_shadow_check(profile, kc, reason, flags) is None) == ok
