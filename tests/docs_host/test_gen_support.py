# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Generated multi-device pages: feature matrix, device list, SoC codenames."""
import shutil
import tomllib

import pytest

import gen_ref
import gen_support
from conftest import ROOT

SRC = ROOT / "docs-src"


def body_rows(page):
    return [ln for ln in page.splitlines() if ln.startswith("|")]


def test_device_list_has_one_row_per_descriptor():
    page = gen_support.device_list(ROOT)
    assert "| Marketing name | Model id | Board product | Board id | SoC | Chip id | Tier |" in page
    rows = [r for r in body_rows(page) if "t6050" in r.lower() or "t6051" in r.lower()]
    assert len(rows) == 3
    r50 = next(r for r in rows if "T6050" in r and "J716s" in r)
    assert "Mac17,8" in r50 and "J716s" in r50 and "`0x0c`" in r50 and "`0x6050`" in r50
    assert "supported" in r50
    k116 = next(r for r in rows if "K116c" in r)
    assert "Mac17,10" in k116 and "`0x06`" in k116 and "`0x6050`" in k116 and "experimental" in k116
    r51 = next(r for r in rows if "T6051" in r)
    assert "experimental" in r51 and "| - |" in r51      # model id unknown


def test_device_list_links_device_pages():
    page = gen_support.device_list(ROOT)
    assert "../m5/devices/t6050-j716s.md" in page
    assert "../m5/devices/t6051-j716s.md" in page


def test_soc_codenames_table():
    page = gen_support.soc_codenames(ROOT)
    assert "| SoC | Chip id | Marketing name | Family | Descriptors |" in page
    assert "| T6050 | `0x6050` | M5 Pro, M5 Max | M5 Series |" in page
    assert "| T6051 | `0x6051` |" in page
    assert "never seen on real hardware" in page


def test_family_page_columns_and_vocabulary():
    page = gen_support.family_page(ROOT, "m5")
    assert "Mac17,8 (J716s)" in page and "T6051 on J716s (unverified)" in page
    assert "| Descriptor tier | supported | experimental |" in page
    allowed = set(gen_support.STATES)
    feats = tomllib.loads((SRC / "_notes" / "features.toml").read_text())
    for f in feats["feature"]:
        for dev, cell in f["status"].items():
            assert cell["state"] in allowed, (f["id"], dev)
    assert "no estimates" in page.lower() or "no etas" in page.lower()


def test_works_needs_evidence_and_shows_it():
    page = gen_support.family_page(ROOT, "m5")
    assert "works [" in page
    assert "hardware results" in page.lower()
    feats = tomllib.loads((SRC / "_notes" / "features.toml").read_text())
    for f in feats["feature"]:
        for cell in f["status"].values():
            if cell["state"] == "works":
                assert cell.get("evidence"), f["id"]


def test_t6051_claims_nothing_works():
    feats = tomllib.loads((SRC / "_notes" / "features.toml").read_text())
    for f in feats["feature"]:
        assert f["status"]["t6051/j716s"]["state"] in ("-", "not started"), f["id"]


def test_family_without_descriptor_has_no_pages():
    for fam in ("m1", "m2", "m3", "m4"):
        with pytest.raises(ValueError):
            gen_support.family_page(ROOT, fam)
        with pytest.raises(ValueError):
            gen_support.family_index(ROOT, fam)
    pages = gen_support.generate_support(ROOT)
    assert not [p for p in pages if p.startswith(("m1/", "m2/", "m3/", "m4/"))]


def test_hardware_index_lists_every_generation_and_names_the_empty_ones():
    page = gen_support.hardware_index(ROOT)
    for t in ("M1 Series", "M2 Series", "M3 Series", "M4 Series", "M5 Series"):
        assert t in page
    rows = [r for r in body_rows(page) if r.startswith("| M")]
    assert len(rows) == 5
    assert all("no descriptor yet" in r for r in rows if r.startswith(("| M1", "| M2", "| M3", "| M4")))
    m5 = next(r for r in rows if r.startswith("| M5"))
    assert "../m5/index.md" in m5 and "T6050 (supported)" in m5


def test_status_words_defines_every_state():
    page = gen_support.status_words(ROOT)
    for s in gen_support.STATES:
        assert f"`{s}`" in page
    assert "No ETAs" in page or "no ETAs" in page


def test_family_index_lists_pages_that_exist_only():
    page = gen_support.family_index(ROOT, "m5")
    assert "(status.md)" in page and "(hardware.md)" in page
    assert "[T6050]" not in page.split("## SoCs")[0]
    assert "| T6050 | M5 Pro |" in page


def test_feature_rows_link_the_generation_page_only_when_it_exists(tmp_path):
    r = _copy_root(tmp_path)
    page = gen_support.family_page(r, "m5")
    assert "| Boot image at EL2 |" in page                                              # no m5/boot.md in the copy
    assert "[Internal storage](drivers/storage.md)" in page                       # source under _notes/pages
    (r / "docs-src" / "m5").mkdir(exist_ok=True)
    (r / "docs-src" / "m5" / "boot.md").write_text("x")
    assert "[Boot image at EL2](boot.md)" in gen_support.family_page(r, "m5")
    assert "[Boot menu and persistent settings](../boot/menu-and-settings.md)" in gen_support.family_page(ROOT, "m5")


def test_status_block_selects_rows_by_page():
    block = gen_support.status_block(ROOT, "m5", "m5/drivers/usb-c.md")
    assert "| USB-C ports |" in block and "| USB4 and Thunderbolt |" in block
    assert "Wi-Fi" not in block
    with pytest.raises(ValueError):
        gen_support.status_block(ROOT, "m5", "m5/drivers/nothing.md")


def _copy_root(tmp_path):
    r = tmp_path / "root"
    shutil.copytree(ROOT / "devices", r / "devices")
    shutil.copytree(SRC / "_notes", r / "docs-src" / "_notes")
    (r / "docs-src" / "m5").mkdir(exist_ok=True)
    shutil.copy(SRC / "m5" / "hardware-results.md", r / "docs-src" / "m5" / "hardware-results.md")
    return r


def test_bad_state_is_rejected(tmp_path):
    r = _copy_root(tmp_path)
    p = r / "docs-src" / "_notes" / "features.toml"
    p.write_text(p.read_text().replace('state = "works"', 'state = "ok"', 1))
    with pytest.raises(ValueError):
        gen_support.family_page(r, "m5")


def test_works_without_evidence_is_rejected(tmp_path):
    r = _copy_root(tmp_path)
    p = r / "docs-src" / "_notes" / "features.toml"
    p.write_text(p.read_text().replace("evidence = ", "evidencex = "))
    with pytest.raises(ValueError):
        gen_support.family_page(r, "m5")


def test_unknown_device_in_status_is_rejected(tmp_path):
    r = _copy_root(tmp_path)
    p = r / "docs-src" / "_notes" / "features.toml"
    p.write_text(p.read_text().replace('"t6051/j716s"', '"t9999/x"'))
    with pytest.raises(ValueError):
        gen_support.family_page(r, "m5")


def test_descriptor_without_family_is_rejected(tmp_path):
    r = _copy_root(tmp_path)
    p = r / "docs-src" / "_notes" / "hardware.toml"
    p.write_text(p.read_text().replace('soc_dirs = ["t6050", "t6051"]', 'soc_dirs = ["t6050"]'))
    with pytest.raises(ValueError):
        gen_support.device_list(r)


def test_generate_all_includes_support_pages_and_is_current():
    pages = gen_ref.generate_all(ROOT)
    for rel in ("hardware/index.md", "hardware/status-words.md", "hardware/device-list.md",
                "hardware/soc-codenames.md", "m5/index.md", "m5/status.md", "m5/hardware.md",
                "m5/devices/t6050-j716s.md", "devices/schema.md"):
        assert rel in pages, rel
        assert (SRC / rel).read_text() == pages[rel], f"{rel}: run python3 tools/docs/gen_ref.py"


def test_help_wanted_rows_are_unclaimed():
    page = (SRC / "developers" / "help-wanted.md").read_text()
    rows = [r for r in body_rows(page) if not r.startswith("|---") and "Task" not in r]
    assert len(rows) >= 6
    assert all(r.rstrip().endswith(("| Unclaimed |", "| In progress (not released) |", "| Open, help wanted |")) for r in rows)


def test_top_level_sections():
    nav = tomllib.loads((SRC / "nav.toml").read_text())
    assert [s["title"] for s in nav["section"]] == [
        "Home", "Supported hardware", "Apple M5 series", "How it works", "Drivers", "For Users",
        "For Developers", "Project"]


def test_no_navigation_entry_for_a_generation_without_descriptor():
    nav = (SRC / "nav.toml").read_text()
    for fam in ("m1/", "m2/", "m3/", "m4/"):
        assert f'"{fam}' not in nav


def test_missing_hardware_results_page_is_an_error(tmp_path):
    r = _copy_root(tmp_path)
    (r / "docs-src" / "m5" / "hardware-results.md").unlink()
    with pytest.raises(ValueError, match="hardware-results"):
        gen_support.family_page(r, "m5")


def test_evidence_area_missing_from_results_is_an_error(tmp_path):
    r = _copy_root(tmp_path)
    p = r / "docs-src" / "m5" / "hardware-results.md"
    p.write_text(p.read_text().replace("## Display", "## Screen"))
    with pytest.raises(ValueError, match="Display"):
        gen_support.family_page(r, "m5")


def test_evidence_cells_link_to_the_results_area():
    page = gen_support.family_page(ROOT, "m5")
    assert '[Hardware results, area "Display"](hardware-results.md#display)' in page
    block = gen_support.status_block(ROOT, "m5", "m5/drivers/display.md")
    assert '(../hardware-results.md#display)' in block


def test_slug_matches_the_renderer():
    import render
    for t in ("Debug link (OBLink)", "Virtual GIC and guest interrupts", "Boot image at EL2"):
        assert gen_support.render_slug(t) == render.slugify(t)
