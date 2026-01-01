# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""oblink.client against a real oblinkd (TCP front end) on the fake device."""
import socket
import threading
import time

import pytest

pytest.importorskip("serial")

from oblink.client import Oblink
from oblink.server import serve
from test_link import Env, attach


@pytest.fixture
def stack():
    e = Env()
    attach(e)
    srv = serve(e.d, "127.0.0.1", 0)
    yield e, srv, srv.server_address[1]
    srv.shutdown()
    srv.server_close()
    e.close()


def test_mon_ok_and_status(stack):
    e, srv, port = stack
    c = Oblink("127.0.0.1", port)
    assert c.mon("echo hello") == "hello\n"
    text, st = c.mon_status("fail")
    assert st == 1 and "bad args" in text
    c.close()


def test_env_oblink_ctl(stack, monkeypatch):
    e, srv, port = stack
    monkeypatch.setenv("OBLINK_CTL", "127.0.0.1:%d" % port)
    assert Oblink().mon("echo env") == "env\n"


def test_e01_raises_runtime_error_with_text(stack):
    c = Oblink("127.0.0.1", stack[2])
    with pytest.raises(RuntimeError, match="bad args"):
        c.mon("fail")


def test_timeout_raises_timeout_error(stack):
    c = Oblink("127.0.0.1", stack[2])
    with pytest.raises(TimeoutError):
        c.mon("silent", total=0.3)


def test_busy_is_runtime_error(stack):
    e, srv, port = stack
    e.dev.busy_once = 9
    c = Oblink("127.0.0.1", port)
    with pytest.raises(RuntimeError, match="busy"):
        c.mon("echo x")


def test_link_down_is_connection_error_not_oserror_subclass_leak(stack):
    e, srv, port = stack
    c = Oblink("127.0.0.1", port)
    assert c.mon("echo up") == "up\n"
    e.unplug()
    d = e.d
    end = time.monotonic() + 5
    while d.link is not None and time.monotonic() < end:
        time.sleep(0.02)
    with pytest.raises(ConnectionError):
        c.mon("echo down")


def test_daemon_gone_is_connection_error():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    c = Oblink("127.0.0.1", port)
    with pytest.raises(ConnectionError):
        c.mon("info")


def test_daemon_killed_mid_session(stack):
    e, srv, port = stack
    c = Oblink("127.0.0.1", port)
    assert c.mon("echo a") == "a\n"
    srv.shutdown()
    srv.server_close()
    # the accepted connection is still served by its handler thread: cut it from the client side
    c._sock.shutdown(socket.SHUT_RDWR)
    with pytest.raises(ConnectionError):
        c.mon("echo b")


def test_reconnect_after_idle_reset_and_lease_is_retaken(stack):
    e, srv, port = stack
    c = Oblink("127.0.0.1", port)
    c.lease("kd")
    assert e.d.leases.get("kd") is not None
    c._sock.close()                       # the connection died between requests (server sees a close and drops the lease)
    time.sleep(0.2)
    assert "kd" not in e.d.leases
    assert c.mon("echo again") == "again\n"       # one reconnect, lease taken again before the request
    assert e.d.leases.get("kd") is not None
    c.close()


def test_midrequest_reset_is_not_replayed(stack):
    e, srv, port = stack
    c = Oblink("127.0.0.1", port)
    c.mon("echo warm")
    n = len(e.dev.mon_log)
    threading.Timer(0.15, lambda: c._sock.shutdown(socket.SHUT_RDWR)).start()
    with pytest.raises(ConnectionError):
        c.mon("slow 600", total=5)
    time.sleep(0.8)
    assert e.dev.mon_log[n:] == ["slow 600"]      # the request ran once, was not sent again


def test_lease_refused_for_second_client(stack):
    e, srv, port = stack
    a, b = Oblink("127.0.0.1", port), Oblink("127.0.0.1", port)
    a.lease("kd")
    with pytest.raises(RuntimeError, match="kd lease held by another client"):
        b.lease("kd")
    with pytest.raises(RuntimeError, match="lease"):
        b.mon("kd poll 64")
    a.drop_lease("kd")
    b.lease("kd")


def test_wait_arrival(stack):
    e, srv, port = stack
    c = Oblink("127.0.0.1", port)
    r = c.wait_arrival(timeout=5, since=-1)
    assert r["ok"] and r["hello"]["build"] == "fake-1"
    with pytest.raises(TimeoutError):
        c.wait_arrival(timeout=0.2)
