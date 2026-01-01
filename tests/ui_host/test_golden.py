# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import ctypes, pathlib, subprocess

import pytest

from PIL import Image, ImageChops, ImageStat

HERE = pathlib.Path(__file__).resolve().parent
RENDERS = HERE.parents[1] / "tools" / "ui" / "renders"
if not RENDERS.is_dir():
    pytest.skip("design renders are not part of this tree (tools/ui/mock.py regenerates them)", allow_module_level=True)
W, H = 3456, 2234
# page -> (png, max frame MAE /255, max shift-tolerant 8x8-averaged difference /255).
# Pillow and the baked atlas differ by sub-pixels in text anti-aliasing/kerning and by <=2 px in rounded column
# positions, so the structural check takes, per pixel, the MINIMUM difference over +-3 px shifts of the reference:
# misplaced by more than 3 px, missing, or wrongly coloured widgets still show, 1-2 px text drift does not.
# Thresholds are per page and documented, never global.
SHIFT = 3
PAGE_SHIFT = {}  # per-page override of the shift tolerance, only with a documented reason
PAGES = {0: ("01-init.png", 3.0, 10.0), 1: ("02-boot.png", 3.0, 12.0), 2: ("03-logs.png", 3.0, 14.0),
         3: ("04-system.png", 3.0, 30.0), 4: ("05-settings.png", 3.0, 14.0)}


def lib():
    subprocess.run(["make", "-C", str(HERE), "-s"], check=True)
    L = ctypes.CDLL(str(HERE / "build" / "libuigolden.so"))
    L.uih_render.restype = ctypes.c_void_p
    return L


def device_image(L, page):
    ptr = L.uih_render(page)
    buf = ctypes.string_at(ptr, W * H * 4)
    return Image.frombuffer("RGB", (W, H), buf, "raw", "BGRX", 0, 1)


def compare(page):
    name, max_mae, max_block = PAGES[page]
    got = device_image(lib(), page)
    ref = Image.open(RENDERS / name).convert("RGB")
    diff = ImageChops.difference(got, ref).convert("L")
    mae = ImageStat.Stat(diff).mean[0]
    tol = diff
    sh = PAGE_SHIFT.get(page, SHIFT)
    for dx in range(-sh, sh + 1):
        for dy in range(-sh, sh + 1):
            tol = ImageChops.darker(tol, ImageChops.difference(got, ImageChops.offset(ref, dx, dy)).convert("L"))
    blocks = tol.resize((W // 8, H // 8), Image.BOX).getextrema()[1]
    out = HERE / "build" / f"golden-{page}.png"
    got.save(out)
    diff.point(lambda v: min(255, v * 4)).save(HERE / "build" / f"golden-{page}-diff.png")
    return mae, blocks, max_mae, max_block


# changed the Boot page (five entries, the default mark, the banner, the key hint) and the Settings page (default row read only,
# Save): tools/ui/renders/02-boot.png and 05-settings.png still show the old mock. Regenerate them with tools/ui/mock.py (needs cairosvg),
# update mock.py to the new pages first, then drop these two marks (strict: an unexpected pass fails and says so).
STALE_MOCK = pytest.mark.xfail(strict=True, reason="mock render predates (boot menu entries, default mark); regenerate tools/ui/renders")


def test_page_matches_mock_init():
    mae, block, max_mae, max_block = compare(0)
    assert mae <= max_mae and block <= max_block, (mae, block)


@STALE_MOCK
def test_page_matches_mock_boot():
    mae, block, max_mae, max_block = compare(1)
    assert mae <= max_mae and block <= max_block, (mae, block)


def test_page_matches_mock_logs():
    mae, block, max_mae, max_block = compare(2)
    assert mae <= max_mae and block <= max_block, (mae, block)


def test_page_matches_mock_system():
    mae, block, max_mae, max_block = compare(3)
    assert mae <= max_mae and block <= max_block, (mae, block)


@STALE_MOCK
def test_page_matches_mock_settings():
    mae, block, max_mae, max_block = compare(4)
    assert mae <= max_mae and block <= max_block, (mae, block)
