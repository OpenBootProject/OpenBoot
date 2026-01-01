# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The monitor lock (one device command at a time), the kd lease and the long-command cap."""
import threading
import time

import pytest

pytest.importorskip("serial")

from oblink.monsched import MonSched, MonStuck, MonTimeout, MonClosed
from oblink.link import LinkDown
from test_link import Env, attach


class Clock:
    def __init__(self):
        self.t = 1000.0

    def __call__(self):
        return self.t


def waiter(s, cls, order, name, hold=0.0):
    def run():
        tok, _ = s.acquire(cls, 5)
        order.append(name)
        time.sleep(hold)
        s.release(tok)
    t = threading.Thread(target=run, daemon=True)
    t.start()
    return t


def wait_queued(s, cls, n):
    end = time.monotonic() + 3
    while len(s.q[cls]) < n and time.monotonic() < end:
        time.sleep(0.005)
    assert len(s.q[cls]) >= n


def test_fifo_within_class():
    s = MonSched()
    tok, _ = s.acquire("normal", 1)
    order = []
    ts = []
    for i in range(3):
        ts.append(waiter(s, "normal", order, i))
        wait_queued(s, "normal", i + 1)
    s.release(tok)
    for t in ts:
        t.join(3)
    assert order == [0, 1, 2]


def test_strict_alternation_between_classes():
    s = MonSched()
    tok, _ = s.acquire("normal", 1)      # last_cls = normal
    order = []
    ts = []
    for name, cls in (("n1", "normal"), ("n2", "normal"), ("k1", "kd"), ("k2", "kd")):
        ts.append(waiter(s, cls, order, name))
        wait_queued(s, cls, 1 if name in ("n1", "k1") else 2)
    s.release(tok)
    for t in ts:
        t.join(3)
    assert order == ["k1", "n1", "k2", "n2"]


def test_class_without_waiters_does_not_block_the_other():
    s = MonSched()
    for _ in range(3):
        tok, w = s.acquire("kd", 1)
        s.release(tok)
    tok, _ = s.acquire("normal", 1)
    s.release(tok)


def test_lock_held_until_end_not_until_abandon():
    s = MonSched()
    tok, _ = s.acquire("normal", 1)
    s.bind(tok, 7)
    s.abandon(tok)                       # the caller's own timeout expired
    with pytest.raises(MonTimeout):
        s.acquire("normal", 0.15)        # still held: the device has not ended the command
    assert s.end(8) is False             # an unrelated MON_END changes nothing
    assert s.end(7) is True              # the late MON_END
    tok2, _ = s.acquire("normal", 1)
    s.release(tok2)


def test_stuck_after_60s_and_recovers_on_reset():
    c = Clock()
    s = MonSched(clock=c)
    tok, _ = s.acquire("normal", 1)
    s.bind(tok, 3)
    s.abandon(tok)
    c.t += 59
    with pytest.raises(MonTimeout):
        s.acquire("normal", 0.1)
    c.t += 2
    assert s.stuck
    with pytest.raises(MonStuck):
        s.acquire("normal", 0.1)
    s.reset()                            # session reset (HELLO, re-enumeration)
    assert not s.stuck
    tok, _ = s.acquire("normal", 1)
    s.release(tok)


def test_close_wakes_waiters():
    s = MonSched()
    s.acquire("normal", 1)
    err = []

    def w():
        try:
            s.acquire("kd", 5)
        except MonClosed:
            err.append(1)
    t = threading.Thread(target=w, daemon=True)
    t.start()
    wait_queued(s, "kd", 1)
    s.close()
    t.join(3)
    assert err == [1]


def test_stale_release_does_not_free_a_newer_holder():
    s = MonSched()
    t1, _ = s.acquire("normal", 1)
    s.reset()
    t2, _ = s.acquire("normal", 1)
    s.release(t1)
    with pytest.raises(MonTimeout):
        s.acquire("normal", 0.1)
    s.release(t2)


# ---------------------------------------------------------------- link / daemon level, against the fake device
@pytest.fixture
def env():
    e = Env()
    yield e
    e.close()


def mon(env, cmd, **kw):
    return env.d.op_send_monitor(dict(cmd=cmd, **kw))


def test_two_clients_never_see_busy(env):
    attach(env)
    res = []

    def a():
        res.append(mon(env, "slow 300"))

    def b():
        res.append(mon(env, "echo hi"))
    ta = threading.Thread(target=a)
    ta.start()
    time.sleep(0.05)
    tb = threading.Thread(target=b)
    tb.start()
    ta.join(5)
    tb.join(5)
    assert [r["status"] for r in res] == [0, 0], res
    assert env.dev.max_concurrent == 1
    assert any(r["waited_ms"] > 100 for r in res), res


def test_timeout_keeps_lock_until_late_end(env):
    attach(env)
    r = mon(env, "slow 400", idle=0.1, total=0.1)        # host gives up early, the device is still busy
    assert not r["ok"] and r["status"] is None
    r2 = mon(env, "echo after")                           # must wait for the late MON_END, never get 0x10
    assert r2["status"] == 0 and r2["text"] == "after\n", r2
    assert r2["waited_ms"] > 100
    assert env.dev.busy_rejects == 0


def test_busy_reply_is_retried_inside_the_lock(env):
    attach(env)
    env.dev.busy_once = 2                                 # the device answers 0x10 twice, then runs the command
    r = mon(env, "echo again")
    assert r["status"] == 0 and r["text"] == "again\n", r
    env.dev.busy_once = 9
    r = mon(env, "echo never")
    assert r["status"] == 0x10                            # gives up after the retries and returns the status


def test_stuck_monitor_message(env):
    attach(env)
    env.d.link.sched.stuck_after = 0.2
    mon(env, "silent", idle=0.1, total=0.1)               # the device never ends it
    time.sleep(0.3)
    r = mon(env, "echo x")
    assert not r["ok"] and "device did not finish" in r["why"], r


def test_kd_and_normal_alternate_through_the_daemon(env):
    attach(env)
    order = []
    ts = []
    first = threading.Thread(target=lambda: mon(env, "slow 200"))
    first.start()
    time.sleep(0.05)
    for name, prio in (("n1", None), ("n2", None), ("k1", "kd"), ("k2", "kd")):
        env.d.op_lease({"name": "kd", "action": "take", "_conn": "kdc"})
        def run(name=name, prio=prio):
            r = mon(env, "echo " + name, prio=prio, _conn="kdc" if prio else "n")
            order.append(name)
        t = threading.Thread(target=run)
        t.start()
        ts.append(t)
        time.sleep(0.03)
    first.join(5)
    for t in ts:
        t.join(5)
    assert order == ["k1", "n1", "k2", "n2"], order       # the running command was normal-class, so kd goes first, then strictly alternating


# ---------------------------------------------------------------- the lease
def lease(env, conn, action="take"):
    return env.d.op_lease({"name": "kd", "action": action, "_conn": conn})


def test_lease_one_holder_and_release(env):
    attach(env)
    assert lease(env, "A")["ok"]
    assert lease(env, "A")["ok"]                          # taking it again is idempotent
    r = lease(env, "B")
    assert not r["ok"] and "kd lease held by another client" in r["why"]
    assert lease(env, "B", "status")["held_by_other"] is True
    assert not lease(env, "B", "drop")["ok"]              # only the holder drops it
    assert lease(env, "A", "drop")["ok"]
    assert lease(env, "B")["ok"]
    env.d.drop_conn("B")                                  # connection closed: lease released
    assert lease(env, "A")["ok"]


def test_kd_poll_needs_the_lease_stat_does_not(env):
    attach(env)
    r = mon(env, "kd poll 64", _conn="B")
    assert not r["ok"] and "kd lease" in r["why"] and not env.dev.mon_log
    lease(env, "A")
    r = mon(env, "kd poll 64", _conn="B")
    assert not r["ok"] and "kd lease held by another client" in r["why"]
    assert mon(env, "kd stat", _conn="B")["status"] is not None   # read-only: allowed, reaches the device
    assert mon(env, "kd poll 64", _conn="A", prio="kd")["ok"]
    r = mon(env, "kd poll 64", _conn="B", prio="kd")
    assert not r["ok"]


def test_long_commands_refused_while_a_lease_is_held(env):
    attach(env)
    assert mon(env, "wait kernel")["ok"] is not None      # no lease: runs (fake answers unknown command, but reaches the device)
    n = len(env.dev.mon_log)
    lease(env, "A")
    for cmd in ("wait kernel -t 20000", "crc32 0x800000000 0x20000", "prof dump 0 10"):
        r = mon(env, cmd, _conn="B")
        assert not r["ok"] and "refused while a kd lease is held" in r["why"] and "--force-long" in r["why"], (cmd, r)
    assert len(env.dev.mon_log) == n
    assert mon(env, "crc32 0x800000000 0x10000", _conn="B")["status"] is not None   # 64 KiB exactly is allowed
    r = mon(env, "wait kernel -t 20", _conn="B", force_long=True)
    assert r["status"] is not None and "kd_gap_ms" in r
    assert lease(env, "A", "status")["last_gap_ms"] >= 0
    assert mon(env, "reboot", _conn="B")["status"] is not None      # reboot-class is not capped


def test_waited_ms_present_and_lease_survives_link_loss_cleanly(env):
    attach(env)
    r = mon(env, "echo a")
    assert "waited_ms" in r
    env.unplug()
    r = mon(env, "echo b")
    assert not r["ok"] and "link down" in r["why"] or "no OBLink" in r["why"]
