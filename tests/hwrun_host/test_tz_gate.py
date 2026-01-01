# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""tz-gate.sh and the choice of its modes (review M-5 of the EL2 XN branch): a ref that contains the XN merge also owes the region-id-15 unmap,
and, unless the flags turn the deny set off, the three guard bands, the deny summary and the exec pool line. No hardware."""
import pathlib, subprocess

import test_hwrun as T

hw = T.hw
GATE = pathlib.Path(hw.__file__).resolve().parent / "tz-gate.sh"

BASE = """MMU: Unmapping TZ region-id-2 at 0x10bd9a60000..0x10bff260000
MMU: Unmapping TZ region-id-4 at 0x10bc8aa8000..0x10bcaaf0000
tz-s2: unmap 0x10bd9a60000 size 0x25800000, 153600 pages
tz-s2: unmap 0x10bc8aa8000 size 0x2048000, 8264 pages
"""
ID15 = """MMU: Unmapping TZ region-id-15 at 0x10bd15f0000..0x10bd15f4000
tz-s2: unmap 0x10bd15f0000 size 0x4000, 4 pages
"""
DENY = """MMU: EL2 exec pool 0x1000634c000..0x1000654c000 (the REGION_RX_EL1 view covers only it)
MMU: Unmapping the guard band of TZ region-id-2 at 0x10bd9a20000..0x10bd9a60000
MMU: Unmapping the guard band of TZ region-id-4 at 0x10bc8a68000..0x10bc8aa8000
MMU: Unmapping the guard band of TZ region-id-15 at 0x10bd15b0000..0x10bd15f0000
MMU: EL2 deny: 65 carve-out entries above 0x10bc89f8000 (0x8738000 bytes) leave EL2's map, 23 kept (framebuffer, display DART tables), 0 not 16 KiB aligned left mapped
tz-s2: unmap 0x10bd9a20000 size 0x40000, 64 pages (guard band)
tz-s2: unmap 0x10bc8a68000 size 0x40000, 64 pages (guard band)
tz-s2: unmap 0x10bd15b0000 size 0x40000, 64 pages (guard band)
"""


def gate(tmp_path, text, *modes):
    con = tmp_path / "console.log"
    con.write_text(text)
    r = subprocess.run(["bash", str(GATE), str(con)] + list(modes), capture_output=True, text=True)
    return r.returncode, r.stdout


def test_the_old_gate_is_unchanged_for_an_old_image(tmp_path):
    assert gate(tmp_path, BASE)[0] == 0
    assert gate(tmp_path, BASE, "--no-launch")[0] == 0


def test_xn_modes_pass_on_a_console_with_every_line(tmp_path):
    assert gate(tmp_path, BASE + ID15 + DENY, "--xn", "--xn-default")[0] == 0


def test_xn_requires_the_id15_unmap_and_its_stage2_line(tmp_path):
    rc, out = gate(tmp_path, BASE + DENY, "--xn")
    assert rc == 1 and "region-id-15 at 0x10bd15f0000" in out
    rc, out = gate(tmp_path, BASE + ID15.split("\n")[0] + "\n", "--xn")
    assert rc == 1 and "tz-s2: unmap 0x10bd15f0000 size 0x4000, 4 pages" in out
    assert gate(tmp_path, BASE + ID15, "--xn")[0] == 0           # the deny lines are not owed without --xn-default


def test_xn_default_requires_bands_deny_summary_and_pool(tmp_path):
    for line in DENY.strip().split("\n"):
        rc, out = gate(tmp_path, BASE + ID15 + DENY.replace(line + "\n", ""), "--xn", "--xn-default")
        assert rc == 1, line
    rc, out = gate(tmp_path, BASE + ID15 + DENY.replace("EL2 deny: 65", "EL2 deny: 0"), "--xn", "--xn-default")
    assert rc == 0                                                # the count is the ADT's, not the gate's


def test_no_launch_does_not_owe_the_stage2_lines_of_the_new_unmaps(tmp_path):
    mmu = "".join(l + "\n" for l in (BASE + ID15 + DENY).split("\n") if l.startswith("MMU:"))
    assert gate(tmp_path, mmu, "--no-launch", "--xn", "--xn-default")[0] == 0


def run_with(monkeypatch, tmp_path, flags, contains):
    """The modes a real Run asks tz-gate.sh for: which refs and flags owe which lines."""
    r = T.hw.Run.__new__(T.hw.Run)
    r.flags = flags
    monkeypatch.setattr(hw, "sh", lambda argv, **k: subprocess.CompletedProcess(argv, 0 if contains else 1, "", ""))
    r.sha = "x" * 40
    return r.tz_gate_modes()


def test_modes_follow_the_ref_and_the_flags(monkeypatch, tmp_path):
    base = "USE_CLANG=1 ARCH=aarch64-linux-gnu"
    assert run_with(monkeypatch, tmp_path, base, True) == ["--xn", "--xn-default"]
    assert run_with(monkeypatch, tmp_path, base, False) == []                       # a ref without the XN merge owes none of it
    assert run_with(monkeypatch, tmp_path, base + " EL2_DRAM_DENY=0", True) == ["--xn"]
    assert run_with(monkeypatch, tmp_path, base + " EL2_TZ_BANDS=0", True) == ["--xn"]
    assert run_with(monkeypatch, tmp_path, base + " EL2_EXEC_POOL=0", True) == ["--xn"]
    assert run_with(monkeypatch, tmp_path, base + " EL2_DRAM_XN=0", True) == ["--xn"]
    assert run_with(monkeypatch, tmp_path, base + " EL2_EXEC_POOL_MIB=8", True) == ["--xn", "--xn-default"]
