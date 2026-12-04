# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The waits of hw-run that end on an event (docs/hw-runs-standard.md, "Event-driven waits"): a firmware failure the console reports ends the kernel wait at once, a ceiling says what the M5
last did, the generic poll/ssh/port helpers, the M1 agent's port watch (a thread of its own, restarts after a reboot or a macvdmtool command), the teardown's wait for the M5 to be back in the hold, `boot --wait-ssh`.
All in virtual time: no hardware, no network, no sleeping."""
import json, socket, subprocess

import pytest

import test_hwrun as T
from test_hwrun import at, console, healthy, ops, replay

hw, m1 = T.hw, T.m1
import hwrun_events as EV


# ------------------------------------------------------------------------------------------------ a failure the M5 reported is an event
def with_fail(lines, after, text="[uptime 144.969] boot: FAIL E3 firmware: nothing started", dt=3.0):
    t = at(lines, after) + dt
    return [x for x in lines if x[0] <= t] + [(t, text)]


def test_boot_fail_after_the_launch_ends_the_kernel_wait_at_once_with_the_line(tmp_path):
    lines = with_fail(console("good"), "uefi: jumping to", dt=14.0)       # run ans-t253-i1: `boot: FAIL E3` 13 s after the jump, the run waited 180 s
    jump = at(lines, "uefi: jumping to")
    res, link, run = replay(tmp_path, "boot", lines, healthy(kernel_at=1e9), cut=jump + 20)
    assert (res["verdict"], res["exit_code"]) == ("FAILED", 5)
    assert "boot: FAIL E3 firmware: nothing started" in res["reason"] and "no guest will start" in res["reason"] and "ceiling" not in res["reason"]
    wait = next(p for p in res["phases"] if p["name"] == "firmware to kernel")
    assert not wait["ok"] and 13 <= wait["s"] < 16                         # within a poll of the line (14 s after the launch), not at the 180 s ceiling
    assert "boot-fail" in res["milestones"]


def test_the_replayed_log_tail_of_an_earlier_boot_is_not_a_failure_of_this_one():
    ev = hw.Events()
    for i, line in enumerate(["--- begin previous log tail ---", "[uptime 5.0] boot: FAIL E3 firmware: nothing started", "--- end previous log tail ---", "openboot abc1234"]):
        ev.console(float(i), line)
    assert "boot-fail" not in ev.seen
    ev.console(9.0, "[uptime 30.0] boot: FAIL E6 embedded FD bad")
    assert ev.seen["boot-fail"][0] == 9.0
    ev.rearm(10.0, "native handover")            # the next image's own: the old one's failure is forgotten
    assert "boot-fail" not in ev.seen


def test_the_target_absent_expectation_still_judges_the_line_itself(tmp_path):
    run = hw.Run(T.args("boot", expect="target-absent"), link=T.ReplayLink([(0.0, "x")], healthy(kernel_at=1e9)), rundir=str(tmp_path))
    run.launched_at = 0.0
    run.ev.console(1.0, "[uptime 31.0] boot: FAIL E3 firmware: nothing started")
    run.check_abort()                              # an expectation names the line: not an abort


def test_a_probe_that_launches_nothing_does_not_abort_on_the_line(tmp_path):
    run = hw.Run(T.args("probe"), link=T.ReplayLink([(0.0, "x")], healthy(kernel_at=1e9)), rundir=str(tmp_path))
    run.ev.console(1.0, "boot: FAIL E3 firmware: nothing started")
    run.check_abort()


def test_a_ceiling_says_what_the_m5_last_did(tmp_path):
    lines = console("good")
    ebs = at(lines, "ExitBootServices -> Success")
    res, link, run = replay(tmp_path, "boot", lines, healthy(kernel_at=ebs + 0.5, kbd_at=None))
    r = res["reason"]
    assert "ceiling" in r and "console: " in r and "last event " in r and "last monitor reply " in r


def test_silence_note_without_any_console_line():
    n = EV.silence_note(100.0, None, "", 0, None, None)
    assert "the console never spoke" in n and "last monitor reply never" in n


def test_m1_events_carry_their_detail_into_the_event_log(tmp_path):
    run = hw.Run(T.args("probe"), link=T.ReplayLink([(0.0, "x")], healthy(kernel_at=1e9)), rundir=str(tmp_path))
    run.feed({"t": "ev", "n": "port-bounce", "detail": "ConnectionCount 882 -> 883", "at": 2.0})
    run.feed({"t": "ev", "n": "console-open", "session": 3})
    assert [(e["name"], e["detail"]) for e in run.ev.log] == [("port-bounce", "ConnectionCount 882 -> 883"), ("console-open", "3")]


# ------------------------------------------------------------------------------------------------ the generic poll
class Clock:
    def __init__(self):
        self.t = 0.0

    def __call__(self):
        return self.t

    def nap(self, s):
        self.t += s


def test_wait_for_event_returns_at_the_event_not_at_a_period():
    c = Clock()
    seq = iter([(False, "no"), (False, "no"), (True, "SSH-2.0-OpenSSH_for_Windows_9.5")])
    waited, tries, note = EV.wait_for_event(lambda: next(seq), 300, "ssh", every=1.0, clock=c, nap=c.nap)
    assert (waited, tries, note) == (2.0, 3, "SSH-2.0-OpenSSH_for_Windows_9.5")


def test_wait_for_event_ceiling_is_the_failure_and_the_reason_names_the_last_note():
    c = Clock()
    with pytest.raises(EV.WaitTimeout) as e:
        EV.wait_for_event(lambda: (False, "ConnectionRefusedError: [Errno 111]"), 5, "sshd on 192.0.2.5:22", every=1.0, clock=c, nap=c.nap)
    assert "sshd on 192.0.2.5:22 not reached within 5 s (ceiling)" in e.value.reason and "6 tries" in e.value.reason and "Errno 111" in e.value.reason
    assert c.t == 5.0                                                          # never sleeps past the ceiling


class Sock:
    def __init__(self, data=b"SSH-2.0-OpenSSH_for_Windows_9.5\r\n", err=None):
        self.data, self.err, self.closed = data, err, False

    def settimeout(self, t):
        pass

    def recv(self, n):
        if self.err:
            raise self.err
        return self.data

    def close(self):
        self.closed = True


def test_tcp_probe_wants_the_ssh_banner():
    ok, d = EV.tcp_probe("h", 22, connect=lambda addr, t: Sock())
    assert ok and d.startswith("SSH-2.0-OpenSSH")
    ok, d = EV.tcp_probe("h", 22, connect=lambda addr, t: Sock(b"HTTP/1.1 400\r\n"))
    assert not ok and "not SSH" in d
    ok, d = EV.tcp_probe("h", 22, connect=lambda addr, t: Sock(b""))
    assert not ok and "banner" in d
    ok, d = EV.tcp_probe("h", 22, connect=lambda addr, t: Sock(err=socket.timeout("timed out")))
    assert not ok and "no banner" in d


def test_tcp_probe_reports_a_refused_or_unrouted_connect_and_closes_what_it_opened():
    def refuse(addr, t):
        raise ConnectionRefusedError(111, "Connection refused")
    ok, d = EV.tcp_probe("h", 22, connect=refuse)
    assert not ok and "ConnectionRefusedError" in d
    s = Sock()
    EV.tcp_probe("h", 22, connect=lambda addr, t: s)
    assert s.closed
    ok, d = EV.tcp_probe("h", 22, banner=False, connect=lambda addr, t: Sock(b""))
    assert ok and d == "accepted"


def test_ssh_endpoint_reads_the_ssh_config_without_connecting():
    out = "user Lab User\nhostname 192.0.2.1\nport 22\nidentityfile ~/.ssh/x\n"
    seen = []

    def run(argv, **kw):
        seen.append(argv)
        return subprocess.CompletedProcess(argv, 0, out, "")
    assert EV.ssh_endpoint("targethost", run) == ("192.0.2.1", 22) and seen == [["ssh", "-G", "targethost"]]
    assert EV.ssh_endpoint("user@carrier", lambda a, **k: subprocess.CompletedProcess(a, 0, "hostname 192.0.2.1\nport 2222\n", "")) == ("192.0.2.1", 2222)

    def boom(argv, **kw):
        raise OSError("no ssh")
    assert EV.ssh_endpoint("u@box", boom) == ("box", 22)


# ------------------------------------------------------------------------------------------------ boot --wait-ssh
class SshRun(T.TRun):
    """The boot run with the ssh probe replaced: sshd answers `up_after` run seconds after the keyboard milestone; every try is kept."""
    up_after = 20.0
    tries = []

    def __init__(self, *a, **kw):
        super().__init__(*a, **kw)
        self.tries = []
        self.ssh_probe = self.probe

    def probe(self, host, port):
        kbd = self.ev.seen.get("kbd", (None,))[0]
        self.tries.append((round(self.t(), 2), host, port))
        if kbd is not None and self.t() >= kbd + self.up_after:
            return True, "SSH-2.0-OpenSSH_for_Windows_9.5"
        return False, "ConnectionRefusedError: [Errno 111] Connection refused" if kbd is not None else "TimeoutError: timed out"


def boot_ssh(tmp_path, up_after=20.0, **kw):
    lines = console("good")
    ebs = at(lines, "ExitBootServices -> Success")
    SshRun.up_after = up_after
    return replay(tmp_path, "boot", lines, healthy(kernel_at=ebs + 0.5, kbd_at=ebs + 3.5, ms=True), cls=SshRun, wait_ssh=EV.M5WIN_HOST, **kw)


def test_boot_wait_ssh_ends_on_the_first_accept_with_the_milestone_and_one_try_a_second(tmp_path):
    res, link, run = boot_ssh(tmp_path, up_after=20.0)
    assert (res["verdict"], res["exit_code"]) == ("OK", 0), res["reason"]
    ms = res["milestones"]
    assert 20 <= ms["ssh-up"] - ms["kbd"] < 22                               # within a second of the instant sshd answered, not at a poll period of 10 s
    ts = [t for t, _, _ in run.tries]
    assert all(0.9 <= b - a <= 1.6 for a, b in zip(ts, ts[1:])) and len(ts) >= 20          # a try every second
    assert {(h, p) for _, h, p in run.tries} == {(EV.M5WIN_HOST, 22)}
    assert res["ssh"]["tries"] == len(ts) and res["ssh"]["banner"].startswith("SSH-2.0-OpenSSH")
    names = [p["name"] for p in res["phases"]]
    assert names.index("health reads") < names.index("ssh ready") < names.index("teardown: reboot")


def test_boot_wait_ssh_ceiling_is_the_failure_and_says_what_the_last_try_got(tmp_path):
    res, link, run = boot_ssh(tmp_path, up_after=1e9, ssh_timeout=30)
    assert (res["verdict"], res["exit_code"]) == ("FAILED", 5)
    r = res["reason"]
    assert "sshd on 192.0.2.1:22 not reached within 30 s (ceiling)" in r and "ConnectionRefusedError" in r and "console: " in r
    assert "ssh-up" not in res["milestones"]


def test_a_boot_without_wait_ssh_makes_no_ssh_try(tmp_path):
    lines = console("good")
    ebs = at(lines, "ExitBootServices -> Success")
    res, link, run = replay(tmp_path, "boot", lines, healthy(kernel_at=ebs + 0.5, kbd_at=ebs + 3.5), cls=SshRun)
    assert res["verdict"] == "OK" and run.tries == [] and "ssh" not in res


def test_wait_ssh_is_for_the_boot_profile_and_has_a_default_host():
    a = hw.build_parser().parse_args(["boot", "--ref", "x", "--label", "l", "--wait-ssh"])
    assert a.wait_ssh == EV.M5WIN_HOST and a.ssh_timeout == hw.CEIL["ssh"]
    assert hw.build_parser().parse_args(["boot", "--ref", "x", "--label", "l"]).wait_ssh is None
    with pytest.raises(SystemExit):
        hw.main(["probe", "--ref", "x", "--label", "l", "--wait-ssh"])


# ------------------------------------------------------------------------------------------------ hw-run wait-ssh, wait-hold, the carrier
def lines_of(fn):
    out = []
    return out, (lambda *a: out.append(" ".join(map(str, a))))


def test_wait_ssh_command_ends_at_the_accept(capsys):
    c = Clock()
    answers = iter([(False, "Errno 113 No route to host")] * 4 + [(True, "SSH-2.0-OpenSSH_for_Windows_9.5")])
    out, say = lines_of(None)
    rc = hw.cmd_wait_ssh(["--timeout", "60"], clock=c, nap=c.nap, probe=lambda h, p, timeout, banner: next(answers), resolve=lambda d: ("192.0.2.1", 22), out=say)
    assert rc == 0 and c.t == 4.0 and "accepts after 4.0 s, 5 tries" in out[0]


def test_wait_ssh_command_ceiling_exit_code_and_reason():
    c = Clock()
    out, say = lines_of(None)
    rc = hw.cmd_wait_ssh(["--timeout", "5"], clock=c, nap=c.nap, probe=lambda h, p, timeout, banner: (False, "TimeoutError: timed out"), resolve=lambda d: ("1.2.3.4", 22), out=say)
    assert rc == hw.EXIT["HW"] and "sshd on 1.2.3.4:22 accepting not reached within 5 s (ceiling)" in out[0] and "TimeoutError" in out[0]


def test_wait_ssh_down_needs_two_failed_tries_in_a_row_and_a_named_settle():
    c = Clock()
    script = iter([(True, "SSH-2.0"), (False, "refused"), (True, "SSH-2.0"), (False, "refused"), (False, "refused")])      # a try that fails once is not a shutdown
    out, say = lines_of(None)
    rc = hw.cmd_wait_ssh(["--down", "--settle", "7", "--timeout", "60"], clock=c, nap=c.nap, probe=lambda h, p, timeout, banner: next(script), resolve=lambda d: ("1.2.3.4", 22), out=say)
    assert rc == 0 and "stopped answering after 4.0 s" in out[0] and c.t == 4.0 + 7 and "--settle 7 s" in out[1]


def test_wait_ssh_resolves_the_targethost_alias_and_falls_back_to_its_reservation():
    seen = []
    c = Clock()
    hw.cmd_wait_ssh([], clock=c, nap=c.nap, probe=lambda h, p, timeout, banner: (seen.append((h, p)) or True, "SSH-2.0"), resolve=lambda d: (d, 22), out=lambda *a: None)
    assert seen == [(EV.M5WIN_HOST, 22)]


class HoldLink:
    """M1Link as wait-hold uses it: one port_hold request, then close."""
    reply = {"ok": True, "waited_s": 17.3, "bounced": True, "bounce_s": 2.3, "count": 884, "baseline": 883,
             "events": [[0.0, "port-seen", "attached, ConnectionCount 883"], [2.3, "port-bounce", "ConnectionCount 883 -> 884"], [17.3, "port-quiet", "attached for 15.0 s, ConnectionCount 884"]]}
    made = []

    def __init__(self, label, kit, agent="hwrun_m1.py"):
        HoldLink.made.append((label, kit, agent))
        self.requests = []

    def request(self, op, timeout=180, **kw):
        HoldLink.last = (op, timeout, kw)
        return dict(self.reply)

    def close(self):
        pass


def test_wait_hold_asks_the_agent_for_the_port_and_prints_its_events():
    out, say = lines_of(None)
    rc = hw.cmd_wait_hold(["--bounce"], link_cls=HoldLink, kit="/tmp/hwrun/kit-x", out=say)
    assert rc == 0 and HoldLink.last[0] == "port_hold" and HoldLink.last[2] == {"ceiling": hw.CEIL["hold_back"], "quiet": hw.HOLD_QUIET, "need_bounce": True, "restart": True}
    assert out[:3] == ["  +0.0 s  port-seen  attached, ConnectionCount 883", "  +2.3 s  port-bounce  ConnectionCount 883 -> 884", "  +17.3 s  port-quiet  attached for 15.0 s, ConnectionCount 884"]
    assert "back in the hold after 17.3 s" in out[3] and "re-attached 2.3 s in, count 883 -> 884" in out[3]


def test_wait_hold_starts_the_oblink_agent_not_the_old_one():
    HoldLink.made.clear()
    out, say = lines_of(None)
    assert hw.cmd_wait_hold([], link_cls=HoldLink, kit="k", out=say) == 0
    assert HoldLink.made[-1][2] == "oblink_agent.py"
    out.clear()
    assert hw.cmd_wait_hold(["--link", "kis"], link_cls=HoldLink, kit="k", out=say) == hw.EXIT["HW"] and "removed" in out[-1]


def test_wait_hold_kit_carries_oblink_agent(monkeypatch):
    calls = []

    class R:
        returncode = 0
        stdout = "2\n"
        stderr = ""

    monkeypatch.setattr(hw, "sh", lambda cmd, *a, **k: (calls.append(cmd), R())[1])
    hw.ensure_kit(oblink=True)
    assert any(c[0] == "scp" and any(str(x).endswith("m1/oblink_agent.py") for x in c) for c in calls)
    calls.clear()
    hw.ensure_kit()
    assert not any(c[0] == "scp" for c in calls)      # the kit is there and no agent is asked for


def test_m1link_command_names_the_agent_it_was_given(monkeypatch):
    seen = []

    class P:
        stdin = stdout = None
        def poll(self): return None
        def terminate(self): pass
        def wait(self, *a, **k): return 0
    monkeypatch.setattr(hw.subprocess, "Popen", lambda cmd, *a, **k: (seen.append(cmd), P())[1])
    try:
        hw.M1Link("wait-hold-1", "/kit/x", agent="oblink_agent.py").close()
    except Exception:
        pass
    assert seen and "/kit/x/oblink_agent.py" in seen[0][-1] and "hwrun_m1.py" not in seen[0][-1]


def test_wait_hold_failure_exit_code_and_reason():
    class Bad(HoldLink):
        reply = {"ok": False, "why": "Port-USB-C@1 was not attached with an unchanged ConnectionCount for 15 s within 90 s (last: ConnectionActive=No ConnectionCount=883)", "events": []}
    out, say = lines_of(None)
    assert hw.cmd_wait_hold([], link_cls=Bad, kit="k", out=say) == hw.EXIT["HW"] and "ConnectionActive=No" in out[-1]
    assert Bad.last[2]["need_bounce"] is False and Bad.last[2]["restart"] is False


def test_carrier_wait_tries_status_only_when_the_pi_accepts_and_every_10th_try_regardless(monkeypatch):
    statuses = []
    monkeypatch.setattr(hw, "carrier_status_ok", lambda t: statuses.append(1) or len(statuses) >= 2)
    c = Clock()
    acc = iter([False, False, False, True, True])
    assert hw.carrier_wait("x", ceiling=100, clock=c, nap=c.nap, accepts=lambda: next(acc)) is True
    assert c.t == 4.0 and len(statuses) == 2                                           # status ran at the 4th and 5th poll only: nothing is asked of a Pi that does not accept
    statuses.clear()
    monkeypatch.setattr(hw, "carrier_status_ok", lambda t: statuses.append(1) or False)
    c2 = Clock()
    assert hw.carrier_wait("x", ceiling=25, clock=c2, nap=c2.nap, accepts=lambda: False) is False
    assert len(statuses) == 2                                                          # tries 10 and 20 only: a wrong endpoint cannot hold the wait for ever


def test_carrier_wait_polls_every_second_by_default(monkeypatch):
    import inspect
    monkeypatch.setattr(hw, "carrier_status_ok", lambda t: False)
    c = Clock()
    hw.carrier_wait("x", ceiling=4, clock=c, nap=c.nap)
    assert c.t == 4.0 and inspect.signature(hw.carrier_wait).parameters["interval"].default == 1.0


def test_the_pi_accepts_check_resolves_the_ssh_destination_once(monkeypatch):
    monkeypatch.setenv("RPI_HOST", "carrier")
    calls = []
    cache = {}
    ok = hw.rpi_accepts(resolve=lambda d: calls.append(d) or ("192.0.2.1", 22), probe=lambda h, p, timeout, banner: (True, "SSH-2.0"), _cache=cache)
    assert ok and hw.rpi_accepts(resolve=lambda d: calls.append(d), probe=lambda h, p, timeout, banner: (False, "x"), _cache=cache) is False and calls == ["carrier"]


# ------------------------------------------------------------------------------------------------ the --launch-via-menu path of the maintainer's wrappers: `boot: FAIL` ends the run at once
import test_hwrun_write_owner as WO


class MenuFail(WO.MenuBoot):
    """`boot auto` runs the policy, the firmware starts, and reports `boot: FAIL E3 firmware: nothing started` 13 s after the jump (ans-t253-i1); the kernel never comes."""
    when = "after-jump"

    def monitor(self, cmd):
        r = super().monitor(cmd)
        if cmd == "boot auto":
            t0 = self.clock
            self.kernel_at = self.kbd_at = None
            if self.when == "before-jump":
                self.pending = [p for p in self.pending if "jumping" not in str(p[2])]
                self.emit(t0 + 4.0, {"t": "con", "l": "[uptime 40.0] boot: FAIL E6 embedded FD bad"})
            else:
                self.emit(t0 + 24.0, {"t": "con", "l": "[uptime 144.969] boot: FAIL E3 firmware: nothing started"})
        return r

