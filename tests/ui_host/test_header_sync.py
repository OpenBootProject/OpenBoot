# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The tracked openboot/src/ui_assets.h must equal what tools/ui/gen_ui_assets.py would write, and
the generated icon set must carry the OpenBoot paw, not a platform logo. Pure logic: cairosvg is
stubbed because only the header text (ids and counts) is compared; no pixels are rendered."""
import pathlib, sys, types

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "ui"))
SRC = ROOT / "openboot" / "src"


def _gen():
    try:
        import cairosvg  # noqa: F401
    except ImportError:
        sys.modules.setdefault("cairosvg", types.ModuleType("cairosvg"))
    import gen_ui_assets
    return gen_ui_assets


def test_header_text_matches_tracked_header():
    g = _gen()
    assert g.render_header() == (SRC / "ui_assets.h").read_text()


def test_icon_set_has_logo_and_no_platform_logo():
    g = _gen()
    names = {i["name"] for i in g.ICON_SET}
    assert "paw" in names and "apple" not in names
    assert (ROOT / "tools" / "assets" / "paw.svg").is_file()


def test_write_if_changed_keeps_mtime(tmp_path):
    g = _gen()
    p = tmp_path / "x.h"
    assert g.write_if_changed(p, "a\n") is True
    t = p.stat().st_mtime_ns
    assert g.write_if_changed(p, "a\n") is False
    assert p.stat().st_mtime_ns == t
    assert g.write_if_changed(p, "b\n") is True


def test_no_platform_logo_identifiers():
    for rel in ("openboot/src/ui_view_init.c", "openboot/src/ui_view_boot.c", "openboot/src/ui_view_chrome.c",
                "tools/ui/mock.py", "tools/ui/uikit.py", "tools/ui/gen_ui_assets.py", "openboot/src/ui_assets.h"):
        text = (ROOT / rel).read_text().lower()
        assert "apple" not in text, rel
