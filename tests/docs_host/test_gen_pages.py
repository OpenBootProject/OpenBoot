# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Composed pages (generated blocks in hand-written pages) and the scaffold of a new generation."""
import shutil

import pytest

import gen_pages
from conftest import ROOT

SRC = ROOT / "docs-src"


def copy_root(tmp_path):
    r = tmp_path / "root"
    shutil.copytree(ROOT / "devices", r / "devices")
    shutil.copytree(SRC / "_notes", r / "docs-src" / "_notes")
    (r / "docs-src" / "m5").mkdir(exist_ok=True)
    shutil.copy(SRC / "m5" / "hardware-results.md", r / "docs-src" / "m5" / "hardware-results.md")
    return r


def test_generic_page_links_every_generation_page_of_the_stream():
    pages = gen_pages.compose_all(ROOT)
    page = pages["drivers/input.md"]
    assert "## Generations" in page and "[M5 Series](../m5/drivers/input.md)" in page
    assert "@generations@" not in page


def test_generic_page_stays_neutral_in_the_generated_block():
    block = gen_pages.generations_block(ROOT, "input")
    assert "T6050" not in block and "M5 Pro" not in block


def test_generation_page_gets_status_block_and_back_link():
    page = gen_pages.compose_all(ROOT)["m5/drivers/storage.md"]
    assert "@status@" not in page and "@generic@" not in page
    assert "| Internal storage | experimental |" in page
    assert "(../../drivers/storage.md)" in page
    assert "[Status words](../../hardware/status-words.md)" in page


def test_display_is_its_own_stream():
    pages = gen_pages.compose_all(ROOT)
    assert "m5/drivers/display.md" in pages and "drivers/display.md" in pages
    assert "| Display output (through the display coprocessor) | works |" in pages["m5/drivers/display.md"]
    assert "| Display output" not in pages["m5/drivers/gpu.md"]
    assert "| GPU (Windows display driver and Direct3D) |" in pages["m5/drivers/gpu.md"]


def test_missing_marker_is_an_error(tmp_path):
    r = copy_root(tmp_path)
    p = r / "docs-src" / "_notes" / "pages" / "drivers" / "input.md"
    p.write_text(p.read_text().replace("@generations@", ""))
    with pytest.raises(ValueError, match="@generations@"):
        gen_pages.compose_all(r)


def test_duplicate_marker_is_an_error(tmp_path):
    r = copy_root(tmp_path)
    p = r / "docs-src" / "_notes" / "pages" / "m5" / "drivers" / "input.md"
    p.write_text(p.read_text() + "\n@status@\n")
    with pytest.raises(ValueError, match="@status@"):
        gen_pages.compose_all(r)


def test_scaffold_creates_draft_pages_and_never_overwrites(tmp_path):
    r = copy_root(tmp_path)
    made = gen_pages.scaffold(r, "m1")
    assert "m1/boot.md" in made and "m1/platform.md" in made and "m1/cpu-power.md" in made
    assert "_notes/pages/m1/drivers/input.md" in made and "_notes/pages/m1/drivers/display.md" in made
    text = (r / "docs-src" / "m1" / "boot.md").read_text()
    assert 'status = "draft"' in text and 'last_verified = "not verified"' in text
    src = (r / "docs-src" / "_notes" / "pages" / "m1" / "drivers" / "gpu.md").read_text()
    for sec in gen_pages.SECTIONS:
        assert f"## {sec}\n" in src
    assert src.count("@status@") == 1 and src.count("@generic@") == 1
    with pytest.raises(ValueError, match="never overwrites"):
        gen_pages.scaffold(r, "m1")


def test_scaffold_rejects_unknown_family(tmp_path):
    with pytest.raises(ValueError):
        gen_pages.scaffold(copy_root(tmp_path), "m9")
