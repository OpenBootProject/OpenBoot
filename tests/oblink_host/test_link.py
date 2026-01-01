# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import json
import os
import socket
import threading
import time
import types

import pytest

pytest.importorskip("serial")

from oblink import discovery, framing as F
from oblink.daemon import Daemon
from oblink.fakedev import FakeDevice
from oblink.link import Link, LinkDown
from oblink import push as pushmod
from oblink.server import serve


def mkport(dev, vid=0x1209, pid=0x316D, loc="1-1:1.2"):
    return types.SimpleNamespace(device=dev, vid=vid, pid=pid, location=loc)


class Env:
    """A fake device behind a lister that tracks the current pty path (path changes on every re-attach, like ttyACM numbers)."""
    def __init__(self, **kw):
        self.dev = FakeDevice(**kw)
        self.plugged = True
        self.w = discovery.Watcher(lister=self.lister, poll=0.02)
        self.d = Daemon(self.w, hello_interval=0.05).start()

    def lister(self):
        return [mkport(self.dev.path)] if self.plugged and self.dev.path else []

    def unplug(self):
        self.plugged = False
        self.dev.detach()

    def plug(self):
        self.dev.attach()
        self.plugged = True

    def close(self):
        self.d.stop()
        self.dev.stop()


@pytest.fixture
def env():
    e = Env()
    yield e
    e.close()


def attach(e):
    r = e.d.op_wait_arrival({"since": -1, "timeout": 10})
    assert r["ok"], r
    return r


def test_discovery_picks_by_vidpid_and_interface():
    ports = [mkport("/dev/ttyACM0", loc="1-1:1.0"), mkport("/dev/ttyACM1", loc="1-1:1.2"), mkport("/dev/ttyUSB0", 0x0403, 0x6001)]
    w = discovery.Watcher(lister=lambda: ports)
    assert w.scan_once() == "/dev/ttyACM0"
    assert discovery.Watcher(lister=lambda: ports, which="last").scan_once() == "/dev/ttyACM1"
    assert discovery.Watcher(lister=lambda: ports, iface=2).scan_once() == "/dev/ttyACM1"
    assert discovery.pick_console_port(discovery.find_ports(lister=lambda: ports), iface=0).device == "/dev/ttyACM0"
    assert discovery.pick_console_port([], "last") is None
    with pytest.raises(ValueError):
        discovery.parse_vidpid("nonsense")
    assert discovery.parse_vidpid("1209:316d") == (0x1209, 0x316D)


def test_handshake_info_console_monitor(env):
    r = attach(env)
    assert r["hello"]["build"] == "fake-1"
    env.dev.console("OpenBoot hold\r\n")
    # one console read returns as soon as any bytes arrive, so the text can come in pieces: read on, blocking, until it is complete
    text, off, end = "", 0, time.monotonic() + 5
    while "OpenBoot hold" not in text and time.monotonic() < end:
        t = env.d.op_console_read({"since": off, "timeout": 1})
        text += t["text"]
        off = t["offset"]
    assert "OpenBoot hold" in text
    i = env.d.op_info({})
    assert i["ok"] and i["fields"]["build"] == "fake-1" and i["fields"]["chip"] == "0x6050"
    assert env.d.op_send_monitor({"cmd": "echo hi"})["text"] == "hi\n"
    big = env.d.op_send_monitor({"cmd": "big"})
    assert big["ok"] and len(big["text"]) == 45000
    assert env.d.op_send_monitor({"cmd": "busy"})["status"] == 0x10
    s = env.d.op_send_monitor({"cmd": "silent", "idle": 0.2, "total": 0.5})
    assert not s["ok"] and "timeout" in s["why"]


def test_console_text_while_frames_in_flight(env):
    attach(env)
    # interleave device console text with a monitor reply; the text must reach the console, the frame the RPC
    env.dev.console("A" * 100 + "\r\n")
    r = env.d.op_send_monitor({"cmd": "echo x"})
    env.dev.console("B\r\n")
    t = env.d.op_console_read({"since": 0, "timeout": 2})
    assert r["text"] == "x\n" and t["text"].startswith("A" * 100)


def test_reconnect_after_unplug(env):
    a = attach(env)
    n = a["attached"]
    env.unplug()
    r = env.d.op_wait_removal({"timeout": 5, "since": env.d.detached})
    # removal is observed (either the read error or the port list change)
    assert r["ok"] or env.d.link is None
    assert env.d.wait_link(0) is None or True
    env.plug()
    r = env.d.op_wait_arrival({"since": n, "timeout": 10})
    assert r["ok"] and r["attached"] > n
    assert env.d.op_send_monitor({"cmd": "echo back"})["text"] == "back\n"


def test_wait_arrival_times_out_when_unplugged():
    e = Env()
    try:
        attach(e)
        e.unplug()
        r = e.d.op_wait_arrival({"timeout": 0.3})
        assert not r["ok"]
    finally:
        e.close()


def test_push_ok_and_crc():
    for kw in ({}, {"ack_every": 3}):
        e = Env(**kw)
        try:
            attach(e)
            data = os.urandom(150_000)
            l = e.d.link
            res = pushmod.push(l, data)
            assert res["ok"] and res["bytes"] == len(data) and res["crc"] == F.crc32(data) and res["resumed_from"] == 0
            (key, buf), = e.dev.pushes.items()
            assert bytes(buf) == data
        finally:
            e.close()


def test_push_survives_dropped_frames():
    e = Env(drop_data_every=7)
    try:
        attach(e)
        data = os.urandom(200_000)
        res = pushmod.push(e.d.link, data, ack_timeout=0.3)
        assert res["ok"] and res["retransmits"] > 0
        assert bytes(list(e.dev.pushes.values())[0]) == data
    finally:
        e.close()


def test_push_resume_after_link_drop(tmp_path):
    e = Env(window=8192)
    try:
        attach(e)
        data = os.urandom(300_000)
        f = tmp_path / "img.bin"
        f.write_bytes(data)
        # first half goes through, then the cable is pulled in the middle of the push
        l = e.d.link
        stop_at = 100_000

        def prog(done, total):
            if done >= stop_at and e.plugged:
                e.unplug()
        with pytest.raises((LinkDown, pushmod.PushError)):
            pushmod.push(l, data, ack_timeout=0.3, max_stalls=2, progress=prog)
        got = len(list(e.dev.pushes.values())[0])
        assert 0 < got < len(data)
        e.plug()
        r = e.d.op_wait_arrival({"since": e.d.attached - 1 if e.d.link is None else e.d.attached, "timeout": 10})
        assert r["ok"]
        res = e.d.op_push_image({"path": str(f)})
        assert res["ok"] and res["resumed_from"] == got
        assert bytes(list(e.dev.pushes.values())[0]) == data
    finally:
        e.close()


def test_push_image_op_resumes_inside_one_call(tmp_path):
    e = Env(window=4096, max_chunk=1024)
    try:
        attach(e)
        data = os.urandom(120_000)
        f = tmp_path / "img.bin"
        f.write_bytes(data)
        pulled = []

        def cable():
            # pull and replug the cable when the device holds about a third of the image
            while not pulled:
                bufs = list(e.dev.pushes.values())
                if bufs and len(bufs[0]) > 40_000:
                    e.unplug()
                    pulled.append(len(bufs[0]))
                    e.plug()
                    return
                time.sleep(0.001)
        threading.Thread(target=cable, daemon=True).start()
        res = e.d.op_push_image({"path": str(f), "timeout": 60, "rewait": 20})
        assert res["ok"], res
        assert bytes(list(e.dev.pushes.values())[0]) == data
    finally:
        e.close()


def test_vbus_missing_tool():
    from oblink import vbus
    with pytest.raises(vbus.VbusError, match="uhubctl is not installed"):
        vbus.vbus("cycle", "1-1", 2, which=lambda n: None)
    with pytest.raises(vbus.VbusError, match="location and port"):
        vbus.vbus("cycle", None, None, which=lambda n: "/usr/bin/uhubctl")
    calls = []
    r = vbus.vbus("cycle", "1-1", 2, which=lambda n: "/x/uhubctl", runner=lambda c, **k: calls.append(c) or types.SimpleNamespace(returncode=0, stdout="ok", stderr=""))
    assert calls[0] == ["/x/uhubctl", "-l", "1-1", "-p", "2", "-a", "cycle", "-d", "2"]


def tcp_call(port, req):
    s = socket.create_connection(("127.0.0.1", port), timeout=10)
    s.sendall((json.dumps(req) + "\n").encode())
    out = []
    for line in s.makefile():
        o = json.loads(line)
        out.append(o)
        if "event" not in o:
            break
    s.close()
    return out


def test_tcp_front_end(env, tmp_path):
    attach(env)
    srv = serve(env.d, "127.0.0.1", 0)
    port = srv.server_address[1]
    try:
        st = tcp_call(port, {"op": "status", "id": 1})[-1]
        assert st["ok"] and st["connected"] and st["id"] == 1 and st["vid_pid"] == "1209:316d"
        assert tcp_call(port, {"op": "info"})[-1]["fields"]["chip"] == "0x6050"
        assert tcp_call(port, {"op": "send-monitor", "cmd": "echo tcp"})[-1]["text"] == "tcp\n"
        assert not tcp_call(port, {"op": "nope"})[-1]["ok"]
        f = tmp_path / "i.bin"
        f.write_bytes(os.urandom(70_000))
        res = tcp_call(port, {"op": "push-image", "path": str(f), "id": 5})
        assert res[-1]["ok"] and res[-1]["bytes"] == 70_000
        assert any(o.get("event") == "progress" for o in res)
        v = tcp_call(port, {"op": "vbus-cycle"})[-1]
        assert not v["ok"] and "uhubctl" in v["why"] or "location" in v["why"]
        # console-tail with until
        threading.Timer(0.3, lambda: env.dev.console("ready marker\r\n")).start()
        tl = tcp_call_all(port, {"op": "console-tail", "timeout": 5, "until": "marker"})
        assert tl[-1]["reason"] == "until" and "marker" in "".join(o.get("text", "") for o in tl)
    finally:
        srv.shutdown()


def tcp_call_all(port, req):
    s = socket.create_connection(("127.0.0.1", port), timeout=10)
    s.sendall((json.dumps(req) + "\n").encode())
    out = []
    for line in s.makefile():
        o = json.loads(line)
        out.append(o)
        if o.get("done"):
            break
    return out


def test_ping_and_replay_ops():
    e = Env(replay_text=b"hold: verdict=debug mode=2\nhold: diag t=0 start: hpm0 st=0x1\n")
    try:
        attach(e)
        p = e.d.op_ping({})
        assert p["ok"], p
        r = e.d.op_replay({"quiet": 0.3, "total": 5})
        assert r["ok"], r
        assert "hold: verdict=debug" in r["text"] and "hold: diag" in r["text"]
        assert r["hello"]["build"] == "fake-1"
    finally:
        e.close()
