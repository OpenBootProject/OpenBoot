# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The menu palette lives in openboot/src/ui_theme.h; uikit.py (mock renders) must carry the same values,
no blue may appear in it, and the text pairs must keep WCAG AA (4.5:1)."""
import colorsys
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "ui"))
import uikit  # noqa: E402

HDR = (ROOT / "openboot/src/ui_theme.h").read_text()
THEME = {m[0]: int(m[1], 16) for m in re.findall(r"#define (C_[A-Z0-9_]+) 0x([0-9a-f]{6})\b", HDR)}
PY = {"C_BG_TOP": uikit.BG_TOP, "C_BG_BOT": uikit.BG_BOT, "C_SURF": uikit.SURF, "C_SURF2": uikit.SURF2,
      "C_SURF3": uikit.SURF3, "C_BORDER": uikit.BORDER, "C_BORDER_HI": uikit.BORDER_HI, "C_FG": uikit.FG,
      "C_FG2": uikit.FG2, "C_MUTED": uikit.MUTED, "C_DIM": uikit.DIM, "C_INFO": uikit.INFO, "C_ACCENT": uikit.ACCENT, "C_BRAND": uikit.BRAND,
      "C_ACCENT_HI": uikit.ACCENT_HI, "C_ON_ACCENT": uikit.ON_ACCENT, "C_GREEN": uikit.GREEN,
      "C_GREEN_HI": uikit.GREEN_HI, "C_WARN": uikit.WARN, "C_RED": uikit.RED, "C_TILE_TOP": uikit.TILE_TOP,
      "C_TILE_BOT": uikit.TILE_BOT, "C_TILE_OFF_TOP": uikit.TILE_OFF_TOP, "C_TILE_OFF_BOT": uikit.TILE_OFF_BOT}


def rgb(h):
    return (h >> 16 & 255, h >> 8 & 255, h & 255)


def lum(c):
    f = lambda v: v / 12.92 if v <= 0.03928 else ((v + 0.055) / 1.055) ** 2.4
    r, g, b = (f(v / 255) for v in c)
    return 0.2126 * r + 0.7152 * g + 0.0722 * b


def ratio(a, b):
    x, y = sorted((lum(a), lum(b)), reverse=True)
    return (x + 0.05) / (y + 0.05)


def blend(fg, bg, alpha):
    return tuple(round((f * alpha + b * (255 - alpha)) / 255) for f, b in zip(fg, bg))


def test_python_palette_matches_header():
    for k, v in PY.items():
        assert rgb(THEME[k]) == tuple(v), k


def test_no_blue_in_theme():
    for k, h in THEME.items():
        hue, sat, val = colorsys.rgb_to_hsv(*(v / 255 for v in rgb(h)))
        if sat > 0.3 and val > 0.25:
            assert not (0.5 <= hue <= 0.8), f"{k} is blue"  # 180..288 degrees


def test_no_blue_literals_in_views():
    for f in ROOT.glob("openboot/src/ui_*.c"):
        if f.name in ("ui_assets.c", "ui_mtp_probe.c", "ui_mtp_core.c"):
            continue
        for ln, line in enumerate(f.read_text().splitlines(), 1):
            for h in re.findall(r"0x([0-9a-fA-F]{6})\b", line):
                hue, sat, val = colorsys.rgb_to_hsv(*(v / 255 for v in rgb(int(h, 16))))
                assert not (sat > 0.3 and val > 0.25 and 0.5 <= hue <= 0.8), f"{f.name}:{ln} blue literal {h}"


def test_text_contrast_aa():
    sel = blend(rgb(THEME["C_ACCENT"]), rgb(THEME["C_SURF"]), 17)  # selection wash on a card (alpha 11..17)
    pairs = {
        "text on background": (THEME["C_FG"], THEME["C_BG_TOP"]),
        "text on card": (THEME["C_FG"], THEME["C_SURF"]),
        "secondary on card": (THEME["C_FG2"], THEME["C_SURF"]),
        "muted on card": (THEME["C_MUTED"], THEME["C_SURF"]),
        "muted on raised": (THEME["C_MUTED"], THEME["C_SURF3"]),
        "hint on background": (THEME["C_DIM"], THEME["C_BG_TOP"]),
        "hint on card": (THEME["C_DIM"], THEME["C_SURF"]),
        "text on accent": (THEME["C_ON_ACCENT"], THEME["C_ACCENT"]),
        "accent on card": (THEME["C_ACCENT"], THEME["C_SURF"]),
        "accent hi on card": (THEME["C_ACCENT_HI"], THEME["C_SURF"]),
        "text on accent hi": (THEME["C_ON_ACCENT"], THEME["C_ACCENT_HI"]),
        "info on card": (THEME["C_INFO"], THEME["C_SURF"]),
        "ok on card": (THEME["C_GREEN_HI"], THEME["C_SURF"]),
        "warn on card": (THEME["C_WARN"], THEME["C_SURF"]),
        "error on card": (THEME["C_RED"], THEME["C_SURF"]),
    }
    for name, (a, b) in pairs.items():
        assert ratio(rgb(a), rgb(b)) >= 4.5, name
    assert ratio(rgb(THEME["C_FG"]), sel) >= 4.5
    assert ratio(rgb(THEME["C_MUTED"]), sel) >= 4.5


def test_accent_calm_and_distinct():
    def hsv(h):
        return colorsys.rgb_to_hsv(*(v / 255 for v in rgb(h)))
    assert THEME["C_BRAND"] == 0xffb000
    assert hsv(THEME["C_ACCENT"])[1] < 0.72 and hsv(THEME["C_ACCENT"])[2] < 0.85
    assert abs(hsv(THEME["C_ACCENT"])[0] - hsv(THEME["C_WARN"])[0]) * 360 >= 12
