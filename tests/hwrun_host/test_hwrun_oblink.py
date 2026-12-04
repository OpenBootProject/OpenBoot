# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import os
"""hw-run --link oblink: the M1 agent over oblinkd's control socket (a fake daemon on a local TCP port), the agent's refusals, and the run's load_oblink steps in order.
No hardware, no network beyond 127.0.0.1."""
import contextlib, json, socketserver, threading, types

import pytest

import test_hwrun as T

hw = T.hw
oa = T.load("oblink_agent", T.TOOL / "m1" / "oblink_agent.py")


class FakeDaemon:
    """oblinkd's JSON-lines control socket: replies come from `self.replies` (op -> dict or function(req)); every request is kept."""
    def __init__(self):
        self.replies, self.reqs = {}, []
        outer = self

        class H(socketserver.StreamRequestHandler):
            def handle(self):
                for line in self.rfile:
                    req = json.loads(line)
                    outer.reqs.append(req)
                    r = outer.replies.get(req["op"], {"ok": False, "why": "unknown op"})
                    r = r(req) if callable(r) else r
                    self.wfile.write((json.dumps(dict(r, id=req.get("id"))) + "\n").encode())
        self.srv = socketserver.ThreadingTCPServer(("127.0.0.1", 0), H)
        self.srv.daemon_threads = True
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()
        self.addr = "127.0.0.1:%d" % self.srv.server_address[1]

    def close(self):
        self.srv.shutdown()
        self.srv.server_close()


@pytest.fixture
def daemon():
    d = FakeDaemon()
    yield d
    d.close()


MS_HELD = "ms: stage=MAINLOOP hb=0 fault=0 crashes=0 serror=0 el2=0 kernel=0 cpus_on=0 kbd=0 up=843829 off=0\n"
INFO = "build: abc1234\nusb: configured=1 restarts=0 cmd_timeouts=0 unhandled=0\n"


def monitor(replies):
    return lambda req: {"ok": True, "status": 0, "text": replies.get(req["cmd"], "")}


def agent(daemon, tmp_path):
    return oa.OblinkAgent(str(tmp_path / "run-x"), addr=daemon.addr)


def test_state_of_a_held_machine_is_held_idle(daemon, tmp_path, monkeypatch):
    monkeypatch.setattr(oa.m1.time, "sleep", lambda s: None)
    daemon.replies["ping"] = {"ok": True, "rtt_ms": 0.3}
    daemon.replies["send-monitor"] = monitor({"ms": MS_HELD, "info": INFO})
    st = agent(daemon, tmp_path).op_state({})
    assert st["link"] and "proxy" not in st
    kind, _ = hw.classify_machine(st)
    assert kind == "held-idle"


def test_no_pong_is_an_absent_machine_and_no_daemon_too(daemon, tmp_path):
    daemon.replies["ping"] = {"ok": False, "why": "no PONG"}
    st = agent(daemon, tmp_path).op_state({})
    assert hw.classify_machine(st)[0] == "absent"
    a = oa.OblinkAgent(str(tmp_path / "run-y"), addr="127.0.0.1:1")      # nothing listens there
    assert hw.classify_machine(a.op_state({}))[0] == "absent"


def test_mon_returns_text_and_final_or_none(daemon, tmp_path):
    daemon.replies["send-monitor"] = monitor({"info": INFO})
    a = agent(daemon, tmp_path)
    assert a.op_mon({"cmd": "info"})["text"] == INFO and a.op_mon({"cmd": "info"})["ok"]
    daemon.replies["send-monitor"] = {"ok": False, "why": "no final reply (timeout)", "text": "part"}
    r = a.op_mon({"cmd": "info"})
    assert not r["ok"] and r["text"] == "part"


def test_kick_is_an_info_that_proves_the_monitor_answers(daemon, tmp_path):
    daemon.replies["send-monitor"] = monitor({"info": INFO})
    r = agent(daemon, tmp_path).op_kick({"settle": 0.5})
    assert r["ok"] and r["text"] == INFO
    daemon.replies["send-monitor"] = {"ok": False, "why": "no final reply (timeout)", "text": ""}
    assert not agent(daemon, tmp_path).op_kick({})["ok"]


def test_fbshot_reads_the_picture_with_rd64_and_checks_the_crc(daemon, tmp_path):
    import zlib, base64
    pic = bytes(range(1, 21))                                      # 20 bytes: not a multiple of 8, the tail is cut
    base = 0x10023250000
    head = "fbshot: w=4 h=2 fmt=rgb565-rle scale=16 bytes=20 addr=0x%x crc32=0x%08x\n" % (base, zlib.crc32(pic))
    pad = pic + bytes(4)

    def rep(req):
        c = req["cmd"]
        if c.startswith("fbshot"):
            return {"ok": True, "status": 0, "text": head}
        off = int(c.split()[1], 16) - base
        return {"ok": True, "status": 0, "text": "0x%016x\n" % int.from_bytes(pad[off:off + 8], "little")}
    daemon.replies["send-monitor"] = rep
    r = agent(daemon, tmp_path).op_fbshot({"scale": 16, "mode": "gop"})
    assert r["ok"] and (r["w"], r["h"]) == (4, 2) and base64.b64decode(r["rle"]) == pic
    head = head.replace("crc32=0x", "crc32=0x1")                     # a wrong crc is a failure, not a picture
    daemon.replies["send-monitor"] = rep
    import time as _t
    orig = oa.time.sleep; oa.time.sleep = lambda s: None
    try:
        assert not agent(daemon, tmp_path).op_fbshot({})["ok"]
    finally:
        oa.time.sleep = orig


def test_key_and_type_inject_through_the_monitor(daemon, tmp_path):
    seen = []

    def rep(req):
        seen.append(req["cmd"])
        if req["cmd"] == "vxhci":
            return {"ok": True, "status": 0, "text": "inject head 3 tail 3 taken 3 bad 0 dropped 0 milestone configured\n"}
        return {"ok": True, "status": 0, "text": "queued\n"}
    daemon.replies["send-monitor"] = rep
    a = agent(daemon, tmp_path)
    assert a.op_key({"chord": True, "keys": "lshift+f10"})["ok"]
    assert a.op_type({"text": "abcde", "enter": True})["ok"]
    assert "input inject chord lshift+f10" in seen and "input inject text a" in seen and "input inject key enter" in seen


def test_attach_starts_the_console_reader_and_reports_the_session(daemon, tmp_path):
    daemon.replies["console-read"] = {"ok": True, "text": "", "offset": 0, "epoch": 1}
    a = agent(daemon, tmp_path)
    os.makedirs(a.dir, exist_ok=True)
    r = a.op_attach({"wait": 3})
    assert r["console"] and r["session"] >= 1
    a.stop_console()


def test_every_op_hw_run_sends_exists_in_the_agent(daemon, tmp_path):
    a = agent(daemon, tmp_path)
    for op in ("attach", "state", "mon", "ping", "tadfu_window", "tadfu_push", "cycle", "shell", "launch", "link_stats", "kick", "fbshot", "key", "type", "port_hold"):
        assert callable(getattr(a, "op_" + op, None)), op


def test_window_prefers_sideload_window_and_falls_back_to_kis_tadfu_of_an_older_image(daemon, tmp_path):
    new = "sideload: window=0x2000000+0x4000000 ready=1\n"
    old = "tadfu: window=0x2000000+0x4000000 written=0 refused=0 refused_bytes=0 werr=0 err=0x0 ready=1\n"
    daemon.replies["send-monitor"] = monitor({"sideload window": new})
    assert agent(daemon, tmp_path).op_tadfu_window({"wait": 0})["capacity"] == 0x4000000
    daemon.replies["send-monitor"] = monitor({"sideload window": "unknown command\n", "kis tadfu": old})
    assert agent(daemon, tmp_path).op_tadfu_window({"wait": 0})["base"] == "0x2000000"


def test_window_comes_from_kis_tadfu_and_an_empty_one_is_waited_for(daemon, tmp_path, monkeypatch):
    monkeypatch.setattr(oa.time, "sleep", lambda s: None)
    answers = ["tadfu: window=0x0+0x0 written=0 ready=0\n", "tadfu: window=0x2000000+0x4000000 written=0 refused=0 refused_bytes=0 werr=0 err=0x0 ready=1\n"]
    daemon.replies["send-monitor"] = lambda req: {"ok": True, "status": 0, "text": answers.pop(0) if len(answers) > 1 else answers[0]}
    w = agent(daemon, tmp_path).op_tadfu_window({"wait": 30})
    assert w == {"ok": True, "iface": 0, "base": "0x2000000", "end": "0x6000000", "capacity": 0x4000000, "transfer": 8192}
    daemon.replies["send-monitor"] = monitor({"kis tadfu": "tadfu: window=0x0+0x0 ready=0\n"})
    assert not agent(daemon, tmp_path).op_tadfu_window({"wait": 0})["ok"]


def test_push_goes_to_push_image_and_a_bad_file_or_address_is_refused(daemon, tmp_path, monkeypatch):
    f = tmp_path / "obj"
    f.write_bytes(b"x" * 100)
    monkeypatch.setattr(oa.m1, "blob_ok", lambda p: True)
    daemon.replies["push-image"] = {"ok": True, "crc": 0x1234, "bytes": 100, "retransmits": 0, "attempts": 1}
    a = agent(daemon, tmp_path)
    r = a.op_tadfu_push({"file": str(f), "addr": "0x2000000", "iface": 0, "timeout": 30})
    assert r["ok"] and r["rc"] == 0
    req = [q for q in daemon.reqs if q["op"] == "push-image"][0]
    assert req["path"] == str(f) and req["addr"] == "0x2000000"
    assert not a.op_tadfu_push({"file": str(f), "addr": "2000000; rm", "iface": 0})["ok"]
    daemon.replies["push-image"] = {"ok": False, "why": "push stalled at 0/100"}
    assert not a.op_tadfu_push({"file": str(f), "addr": "0x2000000", "iface": 0})["ok"]
    monkeypatch.setattr(oa.m1, "blob_ok", lambda p: False)
    assert not a.op_tadfu_push({"file": str(f), "addr": "0x2000000", "iface": 0})["ok"]


def cycle_world(daemon, said):
    daemon.replies["status"] = {"ok": True, "detached": 3, "attached": 4}
    daemon.replies["send-monitor"] = {"ok": True, "status": 0, "text": said} if said else {"ok": False, "text": "", "why": "link down"}
    daemon.replies["wait-removal"] = {"ok": True, "detached": 4}
    daemon.replies["wait-arrival"] = {"ok": True, "attached": 5}


def test_cycle_accepted_by_the_monitor_text(daemon, tmp_path):
    cycle_world(daemon, "handing over\n")
    a = agent(daemon, tmp_path)
    r = a.op_cycle({"cmd": "sideload image win 0x10 kc", "expect": "handing over", "kind": "handover", "gone": 5, "back": 5})
    assert r["ok"] and r["accepted"] and "accepted_by" not in r and r["gone_s"] is not None and a.started_tadfu
    rm = [q for q in daemon.reqs if q["op"] == "wait-removal"][0]
    ar = [q for q in daemon.reqs if q["op"] == "wait-arrival"][0]
    assert rm["since"] == 3 and ar["since"] == 4          # the counters read BEFORE the command


def test_cycle_accepted_by_removal_when_the_text_never_arrived(daemon, tmp_path):
    cycle_world(daemon, "")
    r = agent(daemon, tmp_path).op_cycle({"cmd": "sideload image win 0x10 kc", "expect": "handing over", "kind": "handover", "gone": 5, "back": 5})
    assert r["ok"] and r["accepted_by"] == "removal"


def test_cycle_not_accepted_when_nothing_happens(daemon, tmp_path):
    cycle_world(daemon, "sideload: refused\n")
    daemon.replies["wait-removal"] = {"ok": False, "why": "no removal within 5s"}
    r = agent(daemon, tmp_path).op_cycle({"cmd": "sideload image win 0x10 kc", "expect": "handing over", "kind": "handover", "gone": 5, "back": 5})
    assert not r["ok"] and not r["accepted"]


def test_cycle_that_never_comes_back_fails(daemon, tmp_path):
    cycle_world(daemon, "handing over\n")
    daemon.replies["wait-arrival"] = {"ok": False, "why": "no arrival within 5s"}
    r = agent(daemon, tmp_path).op_cycle({"cmd": "x", "expect": "handing over", "kind": "handover", "gone": 5, "back": 5})
    assert not r["ok"] and "come back" in r["why"]


def test_every_op_that_could_send_a_vdm_or_open_a_kis_node_is_refused(daemon, tmp_path):
    a = agent(daemon, tmp_path)
    allowed = {n[3:] for n in dir(a) if n.startswith("op_") and getattr(a, n) != a.refuse}
    assert allowed <= oa.ALLOWED
    for name in ("reset", "native_kis", "vdm_emergency", "vdm_recover", "vdm_reboot", "native_preflight", "chain"):
        if hasattr(a, "op_" + name):
            r = getattr(a, "op_" + name)({})
            assert r["ok"] is False and "OBLink" in r["why"]
    assert not daemon.reqs        # none of them touched the daemon either


# --- wait-hold over OBLink: read-only PINGs, no VDM
def test_port_hold_is_quiet_when_the_device_keeps_answering(daemon, tmp_path):
    daemon.replies["ping"] = {"ok": True, "rtt_ms": 0.3}
    r = agent(daemon, tmp_path).op_port_hold({"ceiling": 10, "quiet": 0, "need_bounce": False})
    assert r["ok"] and r["bounced"] is False and r["count"] == 1 and r["events"][0][1] == "link-up" and r["events"][-1][1] == "link-quiet"
    assert {q["op"] for q in daemon.reqs} == {"ping"}      # nothing but PINGs went to the daemon


def test_port_hold_with_bounce_waits_for_the_link_to_go_away_and_come_back(daemon, tmp_path):
    seq = iter([True, True, False, False, True, True, True])
    daemon.replies["ping"] = lambda req: {"ok": True} if next(seq, True) else {"ok": False, "why": "no PONG"}
    r = agent(daemon, tmp_path).op_port_hold({"ceiling": 20, "quiet": 0, "need_bounce": True})
    names = [e[1] for e in r["events"]]
    assert r["ok"] and r["bounced"] and r["count"] == 2 and names == ["link-up", "link-down", "link-up", "link-bounce", "link-quiet"]


def test_port_hold_with_bounce_does_not_count_an_old_attachment(daemon, tmp_path):
    daemon.replies["ping"] = {"ok": True}
    r = agent(daemon, tmp_path).op_port_hold({"ceiling": 1, "quiet": 0, "need_bounce": True})
    assert not r["ok"] and "did not answer" in r["why"] and all(e[1] != "link-quiet" for e in r["events"])


def test_port_hold_fails_at_the_ceiling_when_the_device_never_answers(daemon, tmp_path):
    daemon.replies["ping"] = {"ok": False, "why": "no PONG"}
    r = agent(daemon, tmp_path).op_port_hold({"ceiling": 1, "quiet": 0, "need_bounce": False})
    assert not r["ok"] and "no PONG" in r["why"]


# --- hw-run side
def test_the_link_option_defaults_to_oblink_and_kis_is_refused():
    ap = hw.build_parser()
    base = ["probe", "--ref", "x", "--label", "l"]
    assert ap.parse_args(base).link == "oblink" and ap.parse_args(base + ["--link", "oblink"]).link == "oblink"
    with pytest.raises(SystemExit):
        hw.main(base + ["--link", "kis"])
    run = types.SimpleNamespace(a=ap.parse_args(base + ["--link", "oblink"]))
    assert hw.Run.agent_script(run) == "oblink_agent.py"


class Link:
    def __init__(self, replies):
        self.replies, self.calls = replies, []

    def request(self, op, timeout=0, **kw):
        self.calls.append((op, kw))
        r = self.replies[op]
        return r(kw) if callable(r) else r


def load_run(replies, crc_ok=True, check="check ok"):
    sz, crc = 4096, 0xdeadbeef
    cmds = hw.sideload_cmds(sz, crc, False, True)
    log = []
    run = types.SimpleNamespace(
        a=types.SimpleNamespace(link="oblink"), warnings=[], res={}, blob={"obj": "/blobs/h"}, obj="obj", mon_sent={}, started=False, handed_over=False,
        live_from=0, con_session=0, link=Link(replies), ev=types.SimpleNamespace(rearm=lambda *a: None), t=lambda: 0.0, drain=lambda n: None, log=log.append)
    run.prepare_tadfu = lambda: (sz, crc, cmds, run.res.setdefault("tadfu", {}))
    run.phase = lambda name, why="": contextlib.nullcontext()
    seq = []
    run.wait_new_image = lambda: seq.append("new-image")

    def mon(cmd, idle=0, total=0, save=None):
        seq.append(cmd)
        if cmd == cmds["crc"]:
            return 0, ("crc32 0x%08x len 0x%x\n" % (crc, sz)) if crc_ok else "crc32 0x00000001 len 0x1\n"
        return 0, check
    run.mon = mon
    return run, seq, cmds


GOOD = {"attach": {"ok": True, "console": True, "session": 1}, "tadfu_window": {"ok": True, "iface": 0, "base": "0x2000000", "end": "0x6000000", "capacity": 0x4000000, "transfer": 8192},
        "tadfu_push": {"ok": True, "s": 0.2, "text": "crc"}, "cycle": {"ok": True, "accepted": True, "gone_s": 1, "back_s": 9, "session_before": 1, "session": 2}}


def test_load_oblink_runs_window_push_crc_check_handover_new_image_in_that_order():
    run, seq, cmds = load_run(dict(GOOD))
    hw.Run.load_oblink(run)
    assert [c[0] for c in run.link.calls] == ["attach", "tadfu_window", "tadfu_push", "cycle"]
    assert seq == [cmds["crc"], cmds["check"], "new-image"] and run.handed_over and run.live_from == 2
    assert run.link.calls[2][1]["addr"] == "0x2000000" and run.link.calls[3][1]["cmd"] == cmds["go"] and run.link.calls[3][1]["kind"] == "handover"


@pytest.mark.parametrize("what", ["window", "push", "crc", "check"])
def test_load_oblink_hands_nothing_over_when_a_step_fails(what):
    replies = dict(GOOD)
    kw = {}
    if what == "window":
        replies["tadfu_window"] = {"ok": False, "why": "no window"}
    if what == "push":
        replies["tadfu_push"] = {"ok": False, "why": "stalled"}
    if what == "crc":
        kw["crc_ok"] = False
    if what == "check":
        kw["check"] = "check FAILED"
    run, seq, cmds = load_run(replies, **kw)
    with pytest.raises(hw.Stop):
        hw.Run.load_oblink(run)
    assert "cycle" not in [c[0] for c in run.link.calls] and not run.handed_over and cmds["go"] not in seq
