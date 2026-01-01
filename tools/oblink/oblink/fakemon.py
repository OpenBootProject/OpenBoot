# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Monitor handlers for FakeDevice: the debug core's commands that host tools use, with the reply text of openboot/src/dbg/dbg_mon.c.

A handler is `handler(line) -> (text, status)` or None (not mine: FakeDevice's built-in commands answer). status 0 OK, 1 E01.
LINE_MAX_MON: dbg_mon.c rejects a command line of 160 bytes or more (`LINE_BYTES`, mon_exec), although OBLink itself carries 511.
"""
import re
import zlib

LINE_MAX_MON = 160
KD_RING_TX = 4096      # guest -> host, kdvuart.h
KD_RING_RX = 4096      # host -> guest
KD_POLL_MAX = 1024
BAD_ARGS = "bad arguments (monitor help)\n"
DBG_BASE, DBG_SIZE = 0x10007A00000, 0x400000      # dbg_region.h: not DRAM to the clamp
DRAM_BASE = 0x10000000000


def _num(s):
    try:
        return int(s, 0)
    except ValueError:
        return None


class KdRings:
    """The Python image of struct kdv_page: two rings, and the guest side played by the test (guest_write / guest_read), or by `echo`
    (a guest that answers every received byte uppercased, the kdbridge --sim behaviour)."""

    def __init__(self, echo=False, running=True):
        self.tx = bytearray()      # guest -> host
        self.rx = bytearray()      # host -> guest
        self.seq = 0
        self.echo = echo
        self.running = running
        self.tx_drop = 0

    def guest_write(self, data):
        room = KD_RING_TX - len(self.tx)
        self.tx += data[:room]
        self.tx_drop += max(0, len(data) - room)

    def guest_read(self, n=None):
        n = len(self.rx) if n is None else n
        d = bytes(self.rx[:n])
        del self.rx[:n]
        return d

    def handle(self, line):
        w = line.split()
        if not w or w[0] != "kd":
            return None
        if not self.running:
            return "kd: not running\n", 0
        if len(w) == 1 or (len(w) == 2 and w[1] == "stat"):
            return ("kd: base 0x1f002000000 subtype 0x3 polls %d attached 1 tx head %d tail 0 rx head 0 tail %d\n" % (self.seq, len(self.tx), len(self.rx))
                    + "kd: reads 0 writes 0 unknown 0 bad_size 0 tx_bytes 0 rx_bytes 0 tx_drop %d tx_stall 0 rx_empty 0 cr 0x0 ibrd 0 fbrd 0 lcrh 0x0 imsc 0x0\n" % self.tx_drop), 0
        mx = _num(w[2]) if len(w) in (3, 4) and w[1] == "poll" else None
        if mx is None or not 1 <= mx <= KD_POLL_MAX:
            return BAD_ARGS, 1
        data = b""
        if len(w) == 4:
            x = w[3]
            if len(x) % 2 or len(x) // 2 > KD_POLL_MAX or not re.fullmatch(r"[0-9a-fA-F]*", x):
                return BAD_ARGS, 1
            data = bytes.fromhex(x)
        self.seq += 1
        put = min(len(data), KD_RING_RX - len(self.rx))
        self.rx += data[:put]
        if self.echo:
            self.tx += bytes(b - 32 if 97 <= b <= 122 else b for b in self.rx)
            self.rx.clear()
        got = bytes(self.tx[:mx])
        del self.tx[:mx]
        s = "kd: got=%d sent=%d pend=%d free=%d seq=%d\n" % (len(got), put, len(self.tx), KD_RING_RX - len(self.rx), self.seq)
        if got:
            s += "kd-data: %s\n" % got.hex()
        return s, 0


class Dram:
    """Sparse guest RAM behind rd64 / crc32 with the monitor's DRAM clamp (the DBG region is a hole), plus canned el2regs / el2cpus / el2brk /
    bootargs / `hwprobe agxlog` text."""

    def __init__(self, size=1 << 30):
        self.base, self.size = DRAM_BASE, size
        self.mem = {}                       # 4 KiB page index -> bytearray
        self.regs = {}                      # vcpu -> "pc=0x... ttbr1=0x... tcr=0x..." (the part after `guest: `)
        self.text = {"el2cpus": "", "el2brk": "", "hwprobe agxlog": ""}
        self.reads = []                     # every rd64 / crc32 line served (tests assert on this)

    def in_dram(self, pa, n=1):
        end = pa + n
        return (self.base <= pa and end <= self.base + self.size) and not (pa < DBG_BASE + DBG_SIZE and end > DBG_BASE)

    def write(self, pa, data):
        for i, b in enumerate(data):
            pg = self.mem.setdefault((pa + i) >> 12, bytearray(4096))
            pg[(pa + i) & 0xFFF] = b

    def write64(self, pa, v):
        self.write(pa, v.to_bytes(8, "little"))

    def read(self, pa, n):
        out = bytearray()
        for i in range(n):
            pg = self.mem.get((pa + i) >> 12)
            out.append(pg[(pa + i) & 0xFFF] if pg else 0)
        return bytes(out)

    def handle(self, line):
        w = line.split()
        if not w:
            return None
        c = w[0]
        if c == "rd64":
            a = _num(w[1]) if len(w) == 2 else None
            if a is None:
                return BAD_ARGS, 1
            self.reads.append(line)
            if not self.in_dram(a & ~7, 8):
                return "fault ESR 0x96000010\n", 1
            return "0x%016x\n" % int.from_bytes(self.read(a & ~7, 8), "little"), 0
        if c == "crc32":
            a, n = (_num(w[1]), _num(w[2])) if len(w) == 3 else (None, None)
            if a is None or not n:
                return BAD_ARGS, 1
            self.reads.append(line)
            if not self.in_dram(a, n):
                return "range is not DRAM\n", 1
            return "crc32 0x%08x len 0x%x\n" % (zlib.crc32(self.read(a, n)), n), 0
        if c == "bootargs":
            return "mem_size: 0x%x\nmem_base: 0x%x\n" % (self.size, self.base), 0
        if c == "el2regs" and len(w) == 2:
            v = _num(w[1])
            if v is None:
                return BAD_ARGS, 1
            if v not in self.regs:
                return "vcpu%d: not sampled yet\n" % v, 0
            return "vcpu%d guest: %s\n" % (v, self.regs[v]), 0
        if c in ("el2cpus", "el2brk") and len(w) == 1:
            return self.text[c], 0
        if line == "hwprobe agxlog":
            return self.text["hwprobe agxlog"], 0
        return None


def chain(*handlers):
    """First handler that answers (not None) wins."""
    def run(line):
        for h in handlers:
            r = h(line)
            if r is not None:
                return r
        return None
    return run
