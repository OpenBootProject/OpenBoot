# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import os, pathlib, re, subprocess, sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "ui"))
sys.path.insert(0, str(ROOT / "tools"))
import gen_mtfw_blob as G

PLIST = pathlib.Path(os.environ.get("MTFW_PLIST") or subprocess.run(
    ["make", "-s", "--no-print-directory", "-C", str(ROOT / "openboot"), "mtfw-plist"], capture_output=True, text=True).stdout.strip())


def test_generated_c_embeds_exactly_the_cbor_blob():
    if not PLIST.exists():
        import pytest
        pytest.skip("macOS firmware dump not available")
    blob = G.blob_from_plist(PLIST)
    assert len(blob) == 81388
    src = G.c_source(blob)
    assert "ui_mtfw_blob_len = 81388" in src
    assert "ui_mtfw_blob_crc32 = 0x6282d8d8" in src
    assert "ui_mtfw_blob[81392]" in src
    got = bytes(int(x, 16) for x in re.findall(r"0x([0-9a-f]{2}),", src))
    assert got == blob + bytes(4)


def test_c_source_for_a_tiny_blob_is_well_formed():
    src = G.c_source(b"\x01\x02\x03")
    assert "ui_mtfw_blob[8]" in src and "0x01,0x02,0x03,0x00,0x00,0x00,0x00,0x00," in src


def test_main_refuses_a_missing_plist(tmp_path):
    assert G.main(["x", "/nonexistent", str(tmp_path / "out.c")]) == 2
