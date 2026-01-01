# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""tools/kdbridge/kdbridge.py over oblinkd (--oblink), against the fake device with the kd ring model."""
import importlib.util
import os
import socket
import threading
import time

import pytest

pytest.importorskip("serial")

from oblink.fakemon import KdRings
from oblink.server import serve
from test_link import Env, attach

ROOT = os.path.join(os.path.dirname(__file__), "..", "..")
spec = importlib.util.spec_from_file_location("kdbridge", os.path.join(ROOT, "tools", "kdbridge", "kdbridge.py"))
kb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(kb)


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


@pytest.fixture
def stack():
    kd = KdRings(echo=True)
    e = Env(monitor=kd.handle)
    attach(e)
    srv = serve(e.d, "127.0.0.1", 0)
    yield e, kd, srv.server_address[1]
    srv.shutdown()
    srv.server_close()
    e.close()


def start_bridge(oport, **kw):
    b = kb.Bridge(kb.OblinkMon("127.0.0.1:%d" % oport), idle_ms=1, slow_ms=1, **kw)
    lp = free_port()
    threading.Thread(target=b.serve_poll, daemon=True).start()
    threading.Thread(target=b.listen, args=("127.0.0.1", lp), daemon=True).start()
    time.sleep(0.3)
    return b, lp


def echo_round(port, sizes=(1, 7, 1000, 5000)):
    c = socket.create_connection(("127.0.0.1", port))
    for n in sizes:
        msg = bytes(97 + (i % 26) for i in range(n))
        c.sendall(msg)
        got = b""
        t0 = time.time()
        while len(got) < n and time.time() - t0 < 15:
            c.settimeout(1)
            try:
                d = c.recv(65536)
            except socket.timeout:
                continue
            if not d:
                break
            got += d
        assert got == msg.upper(), (n, len(got))
    return c


def test_echo_bursts_two_connections_in_a_row(stack):
    e, kd, oport = stack
    b, lp = start_bridge(oport)
    for _ in range(2):
        c = echo_round(lp)
        c.close()
        time.sleep(0.2)
    b.stop = True


def test_poll_line_never_longer_than_159(stack):
    e, kd, oport = stack
    b, lp = start_bridge(oport)
    echo_round(lp, (5000,)).close()
    polls = [l for l in e.dev.mon_log if l.startswith("kd poll")]
    assert len(polls) > 50
    assert max(len(l) for l in polls) == 141 == len("kd poll 1024 ") + 2 * kb.IN_MAX
    assert kb.IN_MAX == 64
    b.stop = True


def test_second_bridge_refused_by_the_lease(stack):
    e, kd, oport = stack
    b, lp = start_bridge(oport)
    with pytest.raises(RuntimeError, match="kd lease held by another client"):
        kb.OblinkMon("127.0.0.1:%d" % oport)
    b.stop = True


def test_link_drop_keeps_bridge_alive_and_drops_the_windbg_client(stack):
    e, kd, oport = stack
    b, lp = start_bridge(oport)
    c = echo_round(lp, (10,))
    e.unplug()
    end = time.monotonic() + 5
    while b.stats["errors"] == 0 and time.monotonic() < end:
        time.sleep(0.05)
    assert b.stats["errors"] > 0
    e.plug()                              # the new image's debug core answers HELLO again (same daemon, lease still held)
    c.settimeout(10)
    assert c.recv(10) == b""             # the old WinDbg connection is closed by the bridge after the link came back
    c.close()
    c2 = echo_round(lp, (7, 300))        # polling thread survived, new client served
    c2.close()
    b.stop = True


def test_idle_ms_zero_is_back_to_back():
    b = kb.Bridge(kb.SimMon(), idle_ms=0)
    assert b.idle == 0 and b.slow == 0
