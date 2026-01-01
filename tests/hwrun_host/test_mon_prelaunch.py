# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""--mon-prelaunch of tools/hw-run: plain monitor commands run once, in order, after the image is up and right before `uefi launch`; a failure stops the run before the launch.
Replayed against the recorded good boot; no hardware."""
import pytest

import test_hwrun as T

hw = T.hw
BASE = ["boot", "--ref", "x", "--label", "l"]


def boot(tmp_path, monitor=None, **kw):
    lines = T.console("good")
    ebs = T.at(lines, "ExitBootServices -> Success")
    return T.replay(tmp_path, "boot", lines, monitor or T.healthy(kernel_at=ebs + 0.5, kbd_at=ebs + 3.5), **kw)


def test_commands_run_in_order_between_the_image_start_and_the_launch(tmp_path):
    res, link, run = boot(tmp_path, mon_prelaunch=["info", "el2cpus", "info"])
    assert (res["verdict"], res["exit_code"]) == ("OK", 0), res["reason"]
    o = T.ops(link)
    launch = o.index("launch")
    assert [k["cmd"] for _, op, k in link.requests[launch - 3:launch]] == ["info", "el2cpus", "info"] and o[launch - 3:launch] == ["mon"] * 3     # the last three requests before the launch
    assert o.index("state") < launch - 3
    names = [p["name"] for p in res["phases"]]
    assert names.index("image up") < names.index("pre-launch commands") == names.index("launch") - 1
    assert [(r["cmd"], r["file"], r["reply"]) for r in res["mon_prelaunch"]] == [("info", "pre-launch-1.txt", True), ("el2cpus", "pre-launch-2.txt", True), ("info", "pre-launch-3.txt", True)]
    for n, c in ((1, "info"), (2, "el2cpus"), (3, "info")):
        assert ("=== monitor %s\n" % c) in (tmp_path / ("pre-launch-%d.txt" % n)).read_text()


def test_without_the_option_there_is_no_such_step(tmp_path):
    res, link, run = boot(tmp_path)
    assert res["verdict"] == "OK" and "pre-launch commands" not in [p["name"] for p in res["phases"]] and "mon_prelaunch" not in res


def test_an_error_reply_stops_the_run_before_the_launch(tmp_path):
    res, link, run = boot(tmp_path, mon_prelaunch=["info", "frobnicate", "el2cpus"])
    assert res["verdict"] == "FAILED" and res["kind"] == "HW" and "frobnicate" in res["reason"] and "nothing is launched" in res["reason"], res["reason"]
    assert "launch" not in T.ops(link) and run.launched_at is None
    assert not any(k.get("cmd") == "el2cpus" for _, op, k in link.requests if op == "mon")      # the next command is not sent
    assert [r["reply"] for r in res["mon_prelaunch"]] == [True, False] and "unknown command" in res["mon_prelaunch"][1]["problem"]
    assert T.ops(link)[-2:] == ["cycle", "quit"]          # the normal teardown ran


def test_no_reply_stops_the_run_before_the_launch(tmp_path):
    """el2cpus whose reply is not `vcpu..`/`el2cpus: ...` is not its reply (REPLY_HAS): mon() counts it as no reply."""
    good = T.healthy(kernel_at=74)
    res, link, run = boot(tmp_path, lambda t, cmd, l: "garbage\n" if cmd == "el2cpus" and "launch" not in T.ops(l) else good(t, cmd, l), mon_prelaunch=["el2cpus"])
    assert res["verdict"] == "FAILED" and "no reply" in res["reason"] and "launch" not in T.ops(link), res["reason"]
    assert res["mon_prelaunch"] == [{"cmd": "el2cpus", "file": "pre-launch-1.txt", "reply": False, "problem": "no reply"}]


def test_a_fatal_line_stops_the_run_before_the_launch(tmp_path):
    lines = T.console("good")
    lines = sorted(lines + [(lines[0][0] + 1.0, "FATAL: unhandled exception")], key=lambda x: x[0])
    res, link, run = T.replay(tmp_path, "boot", lines, T.healthy(kernel_at=74), mon_prelaunch=["info"])
    assert res["verdict"] == "FAILED" and res["kind"] == "FATAL" and "launch" not in T.ops(link), res["reason"]


@pytest.mark.parametrize("text,bad", [("unknown command (monitor help)\n", True), ("bad arguments (monitor help)\n", True), ("main core stage PARKED cannot serve hwprobe\n", True),
                                      ("DBG_INLINE: refused (no lifeline)\n", True), ("hwprobe: refused: not a volatile register\n", True), ("el2: FATAL\n", True),
                                      ("nvme-med: rd=1 bytes=2 wr=0 refused=0 bad_dma=0\n", False), ("vxhci: trace n 3 refused 0 stalls 0 slots 8\n", False),
                                      ("nvme-dxe: write refused=0\n", False), ("hwprobe memdvfs: ok\n", False)])
def test_the_error_reply_patterns(text, bad):
    assert bool(hw.MON_PRELAUNCH_BAD.search(text)) is bad


def test_the_option_and_its_alias_parse_as_plain_commands():
    for opt in ("--mon-prelaunch", "--mon-pre-launch"):
        assert hw.build_parser().parse_args(BASE + [opt, "info; hwprobe memdvfs"]).mon_prelaunch == "info; hwprobe memdvfs"
    assert hw.build_parser().parse_args(BASE).mon_prelaunch == ""
    assert hw.split_cmds("info; hwprobe memdvfs ;") == ["info", "hwprobe memdvfs"]


def test_option_rules(capsys):
    for argv, what in ((["probe", "--ref", "x", "--label", "l", "--mon-prelaunch", "info"], "use --mon"),
                       (BASE + ["--mon-prelaunch", "poll info ~ main"], "poll step"),
                       (BASE + ["--mon-prelaunch", "info\nlog sync"], "one line"),
                       (BASE + ["--mon-prelaunch", "x" * 160], "line")):
        with pytest.raises(SystemExit) as e:
            hw.main(argv)
        assert e.value.code == 2 and what in capsys.readouterr().err, argv


def test_the_commands_are_checked_for_persistent_writes_and_the_dry_run_shows_the_step(tmp_path):
    """check_monitor (run by resolve) names the phase and refuses a persistent writer without --persistent-ok; the dry-run plan has the step before the launch."""
    class Checked(T.TRun):
        def resolve(self):
            self.a.flags = ""
            super().resolve()
            self.check_monitor()
    for cmds, kind in ((["info", "log sync"], "REFUSED"), (["info", "hwprobe memdvfs"], "OK")):
        d = tmp_path / kind
        res, link, run = T.replay(d, "boot", T.console("good"), T.healthy(kernel_at=74), cls=Checked, mon_prelaunch=cmds, dry_run=True)
        assert res["kind"] == kind, res["reason"]
        assert [r["phase"] for r in res["monitor_commands"]["caller"]] == ["mon_prelaunch"] * len(cmds)
    plan = res["plan"]
    i = next(i for i, x in enumerate(plan) if x.startswith("pre-launch commands"))
    assert "info; hwprobe memdvfs" in plan[i] and plan[i + 1].startswith("launch:") and plan[i - 1].startswith("usb ready") and T.ops(link) == ["quit"]       # nothing was sent but the close
