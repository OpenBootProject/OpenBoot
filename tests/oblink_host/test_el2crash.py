# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""tools/el2crash over oblinkd: the stage-1 walker, the module-list walker and the `crash` report against a synthetic guest (page tables, an nt
image with a PsLoadedModuleList export, an LDR list, a CONTEXT, a stack) served by the fake device's DRAM model."""
import importlib.util
import os
import struct

import pytest

pytest.importorskip("serial")

from oblink.fakemon import Dram, DRAM_BASE, chain
from oblink.server import serve
from test_link import Env, attach

ROOT = os.path.join(os.path.dirname(__file__), "..", "..")
spec = importlib.util.spec_from_file_location("el2crash", os.path.join(ROOT, "tools", "el2crash", "el2crash.py"))
E = importlib.util.module_from_spec(spec)
spec.loader.exec_module(E)

NT = 0xFFFFF80000000000
AGX = 0xFFFFF80001000000
POOL = 0xFFFFA00000000000
CTX = POOL + 0x100000
EXREC = POOL + 0x101000
STACK = POOL + 0x200000
SP = STACK + 0x1800
PC = AGX + 0x100
PT_BASE = DRAM_BASE + 0x100000
DATA_BASE = DRAM_BASE + 0x400000


class Synth:
    """Builds guest memory in the Dram model: a 4-level TTBR1 tree (T1SZ 16, 4 KiB granule) and pages on demand."""

    def __init__(self, dram):
        self.d = dram
        self.next_pt = PT_BASE
        self.next_data = DATA_BASE
        self.root = self._table()
        self.va_pa = {}

    def _table(self):
        pa = self.next_pt
        self.next_pt += 0x1000
        return pa

    def map_page(self, va, pa=None):
        va &= ~0xFFF
        if va in self.va_pa:
            return self.va_pa[va]
        if pa is None:
            pa = self.next_data
            self.next_data += 0x1000
        table = self.root
        for sh in (39, 30, 21):
            idx = (va >> sh) & 0x1FF
            ent = int.from_bytes(self.d.read(table + idx * 8, 8), "little")
            if not ent & 1:
                nt = self._table()
                self.d.write64(table + idx * 8, nt | 3)
                ent = nt | 3
            table = ent & 0x0000FFFFFFFFF000
        self.d.write64(table + ((va >> 12) & 0x1FF) * 8, pa | 0x403)
        self.va_pa[va] = pa
        return pa

    def write(self, va, data):
        off = 0
        while off < len(data):
            pa = self.map_page(va + off)
            n = min(0x1000 - ((va + off) & 0xFFF), len(data) - off)
            self.d.write(pa + ((va + off) & 0xFFF), data[off:off + n])
            off += n

    def w64(self, va, v):
        self.write(va, struct.pack("<Q", v))


def build_guest(dram, bugcheck=True):
    s = Synth(dram)
    # nt image: MZ, PE at 0x80, export directory with PsLoadedModuleList
    hdr = bytearray(0x200)
    hdr[0:2] = b"MZ"
    struct.pack_into("<I", hdr, 0x3C, 0x80)
    struct.pack_into("<I", hdr, 0x80, 0x4550)
    struct.pack_into("<H", hdr, 0x80 + 0x18, 0x20B)
    struct.pack_into("<II", hdr, 0x80 + 0x18 + 0x70, 0x1000, 0x100)
    s.write(NT, bytes(hdr))
    ed = bytearray(0x28)
    struct.pack_into("<IIIII", ed, 0x14, 1, 1, 0x1040, 0x1050, 0x1060)
    s.write(NT + 0x1000, bytes(ed))
    s.write(NT + 0x1040, struct.pack("<I", 0x2000))
    s.write(NT + 0x1050, struct.pack("<I", 0x1070))
    s.write(NT + 0x1060, struct.pack("<H", 0))
    s.write(NT + 0x1070, b"PsLoadedModuleList\0")
    head = NT + 0x2000
    ents = [(POOL + 0x1000, NT, 0x400000, "ntoskrnl.exe"), (POOL + 0x2000, AGX, 0x20000, "agxkmd.sys")]
    s.w64(head, ents[0][0])
    s.w64(head + 8, ents[-1][0])
    for i, (va, base, size, name) in enumerate(ents):
        raw = bytearray(0x68)
        nxt = ents[i + 1][0] if i + 1 < len(ents) else head
        struct.pack_into("<Q", raw, 0, nxt)
        struct.pack_into("<QQI", raw, 0x30, base, base + 0x1000, size)
        nm = name.encode("utf-16le")
        full = ("\\SystemRoot\\system32\\" + name).encode("utf-16le")
        struct.pack_into("<HHxxxxQ", raw, 0x58, len(nm), len(nm) + 2, va + 0x200)
        struct.pack_into("<HHxxxxQ", raw, 0x48, len(full), len(full) + 2, va + 0x300)
        s.write(va, bytes(raw))
        s.write(va + 0x200, nm)
        s.write(va + 0x300, full)
    # a stack with a frame-pointer chain: fp0 -> fp1 -> 0
    fp0, fp1 = SP + 0x100, SP + 0x200
    s.write(fp0, struct.pack("<QQ", fp1, NT + 0x4321))
    s.write(fp1, struct.pack("<QQ", 0, AGX + 0x2222))
    s.write(SP + 0x300, struct.pack("<Q", NT + 0x5000))       # a stray return address for the raw scan
    s.write(STACK + 0x1FF0, b"\0" * 8)
    # CONTEXT (CTX_SIZE 0x390)
    ctx = bytearray(0x390)
    struct.pack_into("<II", ctx, 0, 0x400000, 0x5)
    for i in range(29):
        struct.pack_into("<Q", ctx, 8 + 8 * i, 0x1000 + i)
    struct.pack_into("<QQQQ", ctx, 0xF0, fp0, NT + 0x1234, SP, PC)
    s.write(CTX, bytes(ctx))
    # EXCEPTION_RECORD64 at p2
    ex = bytearray(0x98)
    struct.pack_into("<IIQQI", ex, 0, 0xC0000005, 0, 0, PC, 2)
    struct.pack_into("<QQ", ex, 0x20, 1, 0x28)
    s.write(EXREC, bytes(ex))
    for v in range(17):
        dram.regs[v] = "pc=0x%x ttbr1=0x%x tcr=0x%x" % (PC, s.root, 16 << 16)
    if bugcheck:
        dram.text["hwprobe agxlog"] = "boot ok\nBUGCHECK 0x3b p1 0xc0000005 p2 0x%x p3 0x%x p4 0x0\n" % (EXREC, CTX)
    dram.text["el2cpus"] = "cpu 0 in wfi\n"
    dram.text["el2brk"] = "no breakpoints\n"
    return s


@pytest.fixture
def stack(tmp_path):
    dr = Dram(size=1 << 30)
    guest = build_guest(dr)
    e = Env(monitor=dr.handle)
    attach(e)
    srv = serve(e.d, "127.0.0.1", 0)
    E.CACHE = str(tmp_path / "cache.json")
    E.BIN = str(tmp_path / "nobin")
    E.SYMS = str(tmp_path / "nosyms")
    mon = E.OblinkMon("127.0.0.1:%d" % srv.server_address[1])
    yield e, dr, guest, mon, tmp_path
    mon.close()
    srv.shutdown()
    srv.server_close()
    e.close()


def test_mon_factory_selects_transport(monkeypatch):
    monkeypatch.setenv("EL2CRASH_LINK", "kis")
    assert type(E.Mon()).__name__ == "KisMon"
    monkeypatch.setenv("EL2CRASH_LINK", "bogus")
    with pytest.raises(SystemExit):
        E.Mon()


def test_no_write_command_is_ever_sent(stack):
    e, dr, guest, mon, tmp = stack
    with pytest.raises(AssertionError):
        mon.cmd("wr64 0x10000000000 1")
    with pytest.raises(AssertionError):
        mon.cmd("  wr8 0x1 1")
    assert e.dev.mon_log == []


def test_clamp_reply_is_text_not_an_exception(stack):
    e, dr, guest, mon, tmp = stack
    assert "range is not DRAM" in mon.cmd("crc32 0x%x 8" % (DRAM_BASE + (1 << 31)))


def test_dram_ranges_found(stack):
    e, dr, guest, mon, tmp = stack
    g = E.Guest(mon)
    ranges = g.find_dram()
    assert ranges[0] == (DRAM_BASE, E.DBG_BASE)
    assert g.in_dram(DRAM_BASE + 0x1000) and not g.in_dram(E.DBG_BASE + 0x1000) and not g.in_dram(DRAM_BASE + (1 << 31))


def test_stage1_walk(stack):
    e, dr, guest, mon, tmp = stack
    g = E.Guest(mon)
    g.load_tt()
    assert g.va2pa(NT + 0x2008) == guest.va_pa[NT + 0x2000 & ~0xFFF] + 8
    assert g.va2pa(CTX + 0x10) == guest.va_pa[CTX & ~0xFFF] + 0x10
    assert g.q(NT) & 0xFFFF == 0x5A4D
    with pytest.raises(E.GuestFault):
        g.va2pa(0xFFFFB00000000000)                      # nothing mapped there
    with pytest.raises(E.GuestFault):
        g.va2pa(0x1000)                                  # not the TTBR1 half
    guest.map_page(0xFFFFC00000000000, DRAM_BASE + (1 << 31))      # a descriptor that points outside DRAM
    g.pcache.clear()
    with pytest.raises(E.GuestFault, match="outside DRAM"):
        g.va2pa(0xFFFFC00000000000)


def test_module_list(stack):
    e, dr, guest, mon, tmp = stack
    g = E.Guest(mon)
    r = g.load_tt()
    m = E.Modules(g)
    m.load(r["pc"], use_cache=False)
    assert m.nt == NT
    assert [(x.name, x.base, x.size) for x in m.list] == [("ntoskrnl.exe", NT, 0x400000), ("agxkmd.sys", AGX, 0x20000)]
    assert m.sym(PC).startswith("agxkmd.sys+0x100")
    assert m.find(0x1234) is None


def test_crash_report(stack, capsys):
    e, dr, guest, mon, tmp = stack
    g = E.Guest(mon)
    args = type("A", (), {"out": str(tmp / "out")})
    E.cmd_crash(args, g, None)
    out = open(str(tmp / "out" / "crash.txt")).read()
    assert "BUGCHECK 0x3b p1 0xc0000005" in out
    assert "TTBR1 from vcpu0" in out
    assert "modules: 2, nt 0x%x" % NT in out
    assert "CONTEXT @ 0x%x" % CTX in out and "Pc  0x%016x  agxkmd.sys+0x100" % PC in out
    assert "EXCEPTION_RECORD @ 0x%x: code 0xc0000005" % EXREC in out
    assert "[0] fp" in out and "[1] fp" in out
    assert os.path.getsize(str(tmp / "out" / "context.bin")) == E.CTX_SIZE
    assert os.path.exists(str(tmp / "out" / "stack-8k.bin"))
    assert open(str(tmp / "out" / "modules.txt")).read().count("\n") >= 2
    # read only, and only through the DRAM clamp's ranges
    allowed = ("rd64", "crc32", "el2regs", "el2cpus", "el2brk", "bootargs", "hwprobe")
    assert all(c.split()[0] in allowed for c in e.dev.mon_log)
    ranges = g.dram
    for line in dr.reads:
        a = int(line.split()[1], 0)
        if line.startswith("rd64"):
            assert any(lo <= a < hi for lo, hi in ranges), line


def test_crash_without_bugcheck_saves_monitor_state(tmp_path):
    dr = Dram(size=1 << 30)
    build_guest(dr, bugcheck=False)
    e = Env(monitor=dr.handle)
    attach(e)
    srv = serve(e.d, "127.0.0.1", 0)
    try:
        mon = E.OblinkMon("127.0.0.1:%d" % srv.server_address[1])
        E.cmd_crash(type("A", (), {"out": str(tmp_path / "o")}), E.Guest(mon), None)
        assert "no BUGCHECK line" in open(str(tmp_path / "o" / "crash.txt")).read()
        mon.close()
    finally:
        srv.shutdown()
        srv.server_close()
        e.close()


def test_link_down_is_a_connection_error(stack):
    e, dr, guest, mon, tmp = stack
    e.unplug()
    import time
    end = time.monotonic() + 5
    while e.d.link is not None and time.monotonic() < end:
        time.sleep(0.02)
    with pytest.raises(ConnectionError):
        mon.cmd("bootargs")
