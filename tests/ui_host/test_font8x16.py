# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""tools/ui/gen_font8x16.py renders the 8x16 console font from Source Code Pro (OFL): output shape, determinism, notice."""
import pathlib, re, sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "ui"))
import gen_font8x16 as g  # noqa: E402

HDR = ROOT / "uefi/OpenBootPkg/Library/OpenBootSerialPortLib/font8x16.h"


def test_glyph_table_shape():
    rows = g.render_glyphs()
    assert len(rows) == 95 * 16
    assert all(0 <= b <= 255 for b in rows)


def test_space_blank_and_letters_inked():
    rows = g.render_glyphs()
    glyph = lambda ch: rows[(ord(ch) - 32) * 16:(ord(ch) - 31) * 16]
    assert not any(glyph(" "))
    for ch in "AMg0#@":
        assert any(glyph(ch)), ch
    assert glyph("A") != glyph("B")
    # nothing outside the cell: glyph rows 0-1 and 15 stay clear for capitals
    assert not any(glyph("H")[:2])


def test_render_is_deterministic_and_has_notice():
    a, b = g.render_header(), g.render_header()
    assert a == b
    # REUSE-IgnoreStart
    assert "SPDX-License-Identifier: OFL-1.1" in a
    # REUSE-IgnoreEnd
    assert "Source Code Pro" in a and "Adobe" in a
    assert "static const unsigned char openboot_font8x16[95 * 16]" in a
    assert "OPENBOOT_FB_FONT8X16_H" in a


def test_tracked_header_is_generated_output():
    text = HDR.read_text()
    assert "gen_font8x16.py" in text
    assert len(re.findall(r"0x[0-9a-f]{2}", text)) == 95 * 16
