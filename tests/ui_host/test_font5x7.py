# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""tools/ui/gen_font5x7.py renders the SEC 5x7 bring-up font from Source Code Pro (OFL): shape, determinism, notice, tracked output."""
import pathlib, re, sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "ui"))
import gen_font5x7 as g  # noqa: E402

HDR = ROOT / "uefi/OpenBootPkg/Sec/font5x7.h"
SEC = ROOT / "uefi/OpenBootPkg/Sec/OpenBootSec.c"


def test_glyph_table_shape():
    t = g.render_glyphs()
    assert len(t) == 95
    assert all(len(gl) == 5 and all(0 <= b < 128 for b in gl) for gl in t)


def test_space_blank_and_letters_inked():
    t = g.render_glyphs()
    glyph = lambda ch: t[ord(ch) - 32]
    assert not any(glyph(" "))
    for ch in "AMg0#@!|":
        assert any(glyph(ch)), ch
    assert glyph("A") != glyph("B") and glyph("0") != glyph("O")
    # capitals stay within the top six rows
    assert not any(b & 0x40 for b in glyph("H"))


def test_render_is_deterministic_and_has_notice():
    a, b = g.render_header(), g.render_header()
    assert a == b
    # REUSE-IgnoreStart
    assert "SPDX-License-Identifier: OFL-1.1" in a
    # REUSE-IgnoreEnd
    assert "Source Code Pro" in a and "Adobe" in a
    assert "static const UINT8  mFont5x7[95][5]" in a


def _table(text):
    return [int(x, 16) for x in re.findall(r"0x[0-9a-fA-F]{2}", text[text.index("mFont5x7[95][5]"):])]


def test_tracked_header_is_generated_output():
    # The tracked table is rendered by the maintainer's FreeType; another FreeType (the CI runner's) may flip an anti-aliased edge pixel
    # at the threshold. Everything but the table must match exactly, and the table may differ by at most 4 pixels of 3325.
    got, want = g.render_header(), HDR.read_text()
    strip = lambda t: re.sub(r"0x[0-9a-fA-F]{2}", "0x..", t)
    assert strip(got) == strip(want)
    a, b = _table(got), _table(want)
    assert len(a) == len(b) == 95 * 5
    assert sum(bin(x ^ y).count("1") for x, y in zip(a, b)) <= 4


def test_sec_uses_the_generated_table_only():
    text = SEC.read_text()
    assert '#include "font5x7.h"' in text
    assert not re.search(r"mFont5x7\[\]\[5\]\s*=", text)
