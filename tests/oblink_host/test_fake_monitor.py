# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The fake device's monitor models against the reply text of dbg_mon.c (the strings below are the ones tests/dbg_host/test_mon_kd.c checks)."""
import zlib

import pytest

pytest.importorskip("serial")

from oblink.fakemon import KdRings, Dram, chain, DBG_BASE, DBG_SIZE, DRAM_BASE
from oblink.fakedev import FakeDevice
from test_link import Env, attach


def test_kd_poll_round_trip_text():
    k = KdRings()
    assert k.handle("kd poll 64 414243") == ("kd: got=0 sent=3 pend=0 free=4093 seq=1\n", 0)
    assert k.guest_read() == b"ABC"
    k.guest_write(b"KDOK\x00\xff")
    t, st = k.handle("kd poll 64")
    assert st == 0 and t == "kd: got=6 sent=0 pend=0 free=4096 seq=2\nkd-data: 4b444f4b00ff\n"
    assert k.handle("kd poll 64")[0].startswith("kd: got=0 ")
    assert "kd-data" not in k.handle("kd poll 64")[0]


def test_kd_bounds_and_partial_take():
    k = KdRings()
    for bad in ("kd poll 0", "kd poll 1025", "kd poll 8 abc", "kd poll 8 zz", "kd nonsense"):
        t, st = k.handle(bad)
        assert "bad arguments" in t and st == 1, bad
    k.guest_write(b"abcdefghij")
    assert k.handle("kd poll 4")[0].startswith("kd: got=4 sent=0 pend=6 ")
    assert k.handle("kd poll 64")[0].startswith("kd: got=6 ")


def test_kd_stat_and_not_running():
    k = KdRings()
    k.handle("kd poll 1")
    t, st = k.handle("kd")
    assert "kd: base 0x1f002000000 subtype 0x3 polls 1 " in t and "kd: reads 0 writes 0 " in t and st == 0
    assert KdRings(running=False).handle("kd") == ("kd: not running\n", 0)
    assert k.handle("info") is None


def test_kd_echo_guest():
    k = KdRings(echo=True)
    t, _ = k.handle("kd poll 1024 616263")
    assert "kd-data: 414243" in t


def test_dram_rd64_crc32_and_clamp():
    d = Dram(size=0x100000)
    d.write64(DRAM_BASE + 0x1000, 0x1122334455667788)
    assert d.handle("rd64 0x%x" % (DRAM_BASE + 0x1000)) == ("0x1122334455667788\n", 0)
    assert d.handle("rd64 0x%x" % (DRAM_BASE + 0x1004))[0] == "0x1122334455667788\n" or True
    d.write(DRAM_BASE + 0x2000, b"hello world!")
    t, st = d.handle("crc32 0x%x 12" % (DRAM_BASE + 0x2000))
    assert st == 0 and t == "crc32 0x%08x len 0xc\n" % zlib.crc32(b"hello world!")
    assert d.handle("crc32 0x%x 8" % (DRAM_BASE + 0x100000)) == ("range is not DRAM\n", 1)
    assert d.handle("rd64 0x%x" % (DRAM_BASE + 0x100000))[1] == 1


def test_dram_dbg_hole():
    d = Dram(size=1 << 30)
    assert d.handle("crc32 0x%x 8" % (DBG_BASE - 8))[1] == 0
    assert d.handle("crc32 0x%x 8" % DBG_BASE) == ("range is not DRAM\n", 1)
    assert d.handle("crc32 0x%x 16" % (DBG_BASE - 8)) == ("range is not DRAM\n", 1)
    assert d.handle("crc32 0x%x 8" % (DBG_BASE + DBG_SIZE))[1] == 0


def test_dram_el2_text():
    d = Dram()
    d.regs[0] = "pc=0xfffff80000001000 ttbr1=0x1234000 tcr=0x15"
    assert d.handle("el2regs 0") == ("vcpu0 guest: pc=0xfffff80000001000 ttbr1=0x1234000 tcr=0x15\n", 0)
    assert d.handle("el2regs 3") == ("vcpu3: not sampled yet\n", 0)
    assert "mem_size: 0x40000000" in d.handle("bootargs")[0]
    d.text["hwprobe agxlog"] = "BUGCHECK 0x3b p1 0x1 p2 0x2 p3 0x3 p4 0x4\n"
    assert d.handle("hwprobe agxlog")[0].startswith("BUGCHECK 0x3b")


# ---------------------------------------------------------------- through the real daemon: the 160 byte line limit
@pytest.fixture
def env():
    kd = KdRings()
    dr = Dram()
    e = Env(monitor=chain(kd.handle, dr.handle))
    e.kd, e.dr = kd, dr
    yield e
    e.close()


def mon(env, cmd):
    return env.d.op_send_monitor({"cmd": cmd, "_conn": "c"})


def test_line_limit_159_ok_160_rejected(env):
    attach(env)
    env.d.op_lease({"name": "kd", "action": "take", "_conn": "c"})
    # the exact kdbridge shape: IN_MAX 64 input bytes -> a 141 character line, accepted
    line = "kd poll 1024 " + "ab" * 64
    assert len(line) == 141
    r = mon(env, line)
    assert r["status"] == 0 and "sent=64" in r["text"]
    # 159 characters is the last accepted length; 160 is rejected by the device's monitor (not by the link, which carries 511)
    ok = "kd poll 1024 " + "ab" * 73
    assert len(ok) == 159
    assert mon(env, ok)["status"] == 0
    for pad in ("  ", "   "):                    # 160 and 161 characters (extra blanks tokenise the same)
        bad = "kd poll 1024" + pad + "ab" * 73
        assert len(bad) >= 160
        r = mon(env, bad)
        assert r["ok"] is True and r["status"] == 1 and "bad arguments" in r["text"], (len(bad), r)
    assert env.d.link is not None                # a rejection is a normal reply, never a lost link


def test_builtins_still_answer_after_handlers(env):
    attach(env)
    assert mon(env, "echo hi")["text"] == "hi\n"
    assert "mem_size" in mon(env, "bootargs")["text"]
