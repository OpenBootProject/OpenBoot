# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""tools/prof/prof.py against replies written in the monitor's own format (dbg_mon.c prof_dump / prof_page)."""
import base64, binascii, os, struct, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "tools", "prof"))
import prof  # noqa: E402

T1 = 0x0055_0000_1234_5000  # ASID 0x55
T2 = 0x0066_0000_8888_0000


def rec(pc, ttbr=T1, vcpu=0, el=0, lr=0, t=0, insn=None):
    b = prof.REC_BASE.pack(pc, lr, ttbr, t, vcpu, el, 2 if insn else 0)
    return b + (struct.pack("<8I", *insn) if insn else b"")


def dump_text(recs, frm=0, stride=32, crc=None):
    data = b"".join(recs)
    out = ["=== monitor prof dump %d" % frm, "prof dump gen=1 from=%d n=%d kept=%d stride=%d" % (frm, len(recs), frm + len(recs), stride)]
    for i in range(0, len(recs), 3):
        out.append("P %08x %s" % (frm + i, base64.b64encode(b"".join(recs[i:i + 3])).decode()))
    out.append("prof dump end next=%d crc=0x%08x" % (frm + len(recs), binascii.crc32(data) if crc is None else crc))
    return [l + "\n" for l in out]


def page_text(va, data):
    out = ["prof page va=0x%x pa=0x80000000 tcr=0x10 crc=0x%08x" % (va, binascii.crc32(data))]
    for off in range(0, 4096, 96):
        out.append("G %08x %s" % (off, base64.b64encode(data[off:off + 96]).decode()))
    out.append("prof page end")
    return [l + "\n" for l in out]


def test_parse_two_blocks_by_index():
    a = [rec(0x7ff600001000 + 4 * i) for i in range(7)]
    b = [rec(0x7ff600002000, vcpu=3)] * 2
    recs, pages, bad = prof.parse_text(dump_text(a) + dump_text(b, frm=7))
    assert not bad and not pages
    assert sorted(recs) == list(range(9))
    assert recs[6].pc == 0x7ff600001018 and recs[8].vcpu == 3 and recs[0].asid == 0x55 and recs[0].insn is None


def test_bad_crc_drops_block():
    recs, _, bad = prof.parse_text(dump_text([rec(0x1000)], crc=1) + dump_text([rec(0x2000)], frm=1))
    assert list(recs) == [1] and len(bad) == 1


def test_insn_records():
    r = rec(0x4000, insn=list(range(8)))
    recs, _, _ = prof.parse_text(dump_text([r] * 4, stride=64))
    assert recs[3].insn == tuple(range(8))


def test_page_capture_and_crc():
    data = bytes(range(256)) * 16
    _, pages, bad = prof.parse_text(page_text(0x7ff612340000, data))
    assert pages == {0x7ff612340000: data} and not bad
    broken = page_text(0x1000, data)
    broken[1] = "G 00000000 " + base64.b64encode(b"\0" * 96).decode() + "\n"
    _, pages, bad = prof.parse_text(broken)
    assert not pages and bad


def test_aggregation_page_func_module(tmp_path):
    rs = [rec(0x7ff600001010)] * 5 + [rec(0x7ff600001f00)] * 2 + [rec(0x180001234, ttbr=T2)] * 3
    f = tmp_path / "h.txt"
    f.write_text("".join(dump_text(rs)))
    recs, _, _ = prof.load([str(f)])
    pages = dict(prof.aggregate(recs, prof.keyfn("page", [], [])))
    assert pages == {"0x7ff600001000": 7, "0x180001000": 3}
    mods = [(0x180000000, 0x200000, "xtajit64.dll")]
    syms = [(0x180001200, "lookup"), (0x180000000, "base")]
    syms.sort()
    func = dict(prof.aggregate(recs, prof.keyfn("func", mods, syms)))
    assert func["lookup+0x34"] == 3 and func["0x7ff600001000"] == 5 and func["0x7ff600001f00"] == 2
    mod = dict(prof.aggregate(recs, prof.keyfn("module", mods, syms)))
    assert mod["xtajit64.dll"] == 3 and mod["private-0x7ff600000000"] == 7
    ttbr = dict(prof.aggregate(recs, prof.keyfn("ttbr", [], [])))
    assert ttbr["ttbr=0x12345000 asid=0x55"] == 7


def run(*args):
    return subprocess.run([sys.executable, "-I", os.path.join(HERE, "..", "..", "tools", "prof", "prof.py")] + list(args),
                          capture_output=True, text=True, check=True).stdout


def test_cli_pages_and_extract(tmp_path):
    rs = [rec(0x7ff600003004)] * 4 + [rec(0x7ff600001000)] * 2 + [rec(0x7ff600009000, ttbr=T2)] * 9 + [rec(0xfffff80000001000, el=1)] * 20
    f = tmp_path / "h.txt"
    f.write_text("".join(dump_text(rs) + page_text(0x7ff600003000, b"\x1f\x20\x03\xd5" * 1024)))
    out = run("pages", str(f), "-n", "2", "--ttbr", hex(T1))
    assert out.splitlines() == ["prof page 0x%x 0x7ff600003000" % T1, "prof page 0x%x 0x7ff600001000" % T1]
    assert run("pages", str(f), "-n", "1").split()[2] == hex(T2)  # the dominant EL0 process
    assert "35 samples" in run("top", str(f))
    assert "15 samples" in run("top", str(f), "--el0")
    d = tmp_path / "pages"
    out = run("extract", str(f), "-o", str(d))
    assert open(out.strip(), "rb").read() == b"\x1f\x20\x03\xd5" * 1024
    assert run("dump-cmds", "--kept", "600").splitlines() == ["prof dump 0", "prof dump 259", "prof dump 518"]


def test_listing_moved_to_va():
    lst = "Disassembly of section .text:\n\n       0: d65f03c0     \tret\n      20: 38400402     \tldrb\tw2, [x0], #0x0\n"
    out = prof.LISTING_ADDR.sub(lambda m: "%s%x:" % (m[1], 0x7ffaf9ad8000 + int(m[2], 16)), lst)
    assert "7ffaf9ad8000: d65f03c0" in out and "7ffaf9ad8020: 38400402" in out and "section .text:" in out


def test_extract_disasm_matches_page(tmp_path):
    import shutil
    if not shutil.which("llvm-objdump") or not shutil.which("llvm-objcopy"):
        return
    f = tmp_path / "h.txt"
    f.write_text("".join(page_text(0x7ff600003000, b"\x1f\x20\x03\xd5" * 1023 + b"\xc0\x03\x5f\xd6")))
    run("extract", str(f), "-o", str(tmp_path / "p"), "--disasm")
    txt = (tmp_path / "p" / "00007ff600003000.txt").read_text()
    assert "7ff600003000: d503201f" in txt and "7ff600003ffc: d65f03c0" in txt and "ret" in txt
