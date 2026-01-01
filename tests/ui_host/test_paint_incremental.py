# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""A selection change repaints only a few rectangles: the result must equal a fresh full repaint of the same state."""
import ctypes, pathlib, subprocess

HERE = pathlib.Path(__file__).resolve().parent
W, H = 3456, 2234
UIK_LEFT, UIK_RIGHT = 1, 2


def lib():
    subprocess.run(["make", "-C", str(HERE), "-s"], check=True)
    L = ctypes.CDLL(str(HERE / "build" / "libuigolden.so"))
    L.uih_render.restype = ctypes.c_void_p
    L.uih_fb.restype = ctypes.c_void_p
    L.uih_flush.argtypes = [ctypes.c_uint64]
    L.uih_flush.restype = ctypes.c_uint32
    L.uih_entry_set.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_char_p]
    return L


def settle(L):
    while L.uih_flush(10**12):
        pass


def snap(L):
    return ctypes.string_at(L.uih_fb(), W * H * 4)


def assert_matches_full(L):
    inc = snap(L)
    L.uih_dirty_all()
    settle(L)
    full = snap(L)
    assert inc == full, "incremental repaint differs from a full repaint"


def boot_page(L):
    L.uih_render(1)
    for i in (0, 1):
        L.uih_entry_set(i, 1, None)  # Windows and USB enabled too: selection can move across every entry
    L.uih_dirty_all()
    settle(L)


def test_selection_keys_match_full_repaint():
    L = lib()
    boot_page(L)
    for keys in ([UIK_RIGHT], [UIK_LEFT], [UIK_LEFT, UIK_LEFT], [UIK_RIGHT, UIK_RIGHT, UIK_LEFT]):
        for k in keys:
            L.uih_push_key(k)
            L.uih_step()
        settle(L)
        assert_matches_full(L)


def test_selection_changes_before_flush_match_full_repaint():
    L = lib()
    boot_page(L)
    for k in (UIK_LEFT, UIK_RIGHT, UIK_RIGHT, UIK_LEFT, UIK_LEFT):  # several changes queued, one flush
        L.uih_push_key(k)
        L.uih_step()
    settle(L)
    assert_matches_full(L)


def test_partial_flush_then_more_changes_match_full_repaint():
    L = lib()
    boot_page(L)
    L.uih_push_key(UIK_LEFT)
    L.uih_step()
    L.uih_flush(2000)  # a few tiles only (host ticks = FB words)
    L.uih_push_key(UIK_RIGHT)
    L.uih_step()
    L.uih_flush(1500)
    L.uih_push_key(UIK_RIGHT)
    L.uih_step()
    settle(L)
    assert_matches_full(L)


def test_entry_enable_and_subtitle_change_match_full_repaint():
    L = lib()
    boot_page(L)
    L.uih_entry_set(0, 0, b"not installed")
    settle(L)
    assert_matches_full(L)
    L.uih_entry_set(0, 1, b"macOS 26.1")
    settle(L)
    assert_matches_full(L)
    L.uih_entry_set(L.uih_get(1), 0, None)  # disabling the selected entry moves the highlight
    settle(L)
    assert_matches_full(L)


def test_selection_change_repaints_far_less_than_the_screen():
    L = lib()
    boot_page(L)
    L.uih_clear_counts()
    L.uih_push_key(UIK_LEFT)
    L.uih_step()
    settle(L)
    L.uih_writes.restype = ctypes.c_uint64
    assert L.uih_writes() < 1_600_000  # was 2.5 Mpx (rect 600,340,2860,1440)


def test_default_mark_and_banner_changes_match_full_repaint():
    L = lib()
    L.uih_nv_win.argtypes = [ctypes.c_char_p]
    L.uih_nv_cfg.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_char_p, ctypes.c_int]
    L.uih_nv_win(b"184DEB02-559C-4FF4-9451-DC8E645CAD76")
    boot_page(L)
    L.uih_nv_cfg(1, 0, b"11111111-2222-3333-4444-555555555555", 0)  # a default no entry carries: the banner shows
    L.uih_entry_set(1, 1, b"stick")
    settle(L)
    assert_matches_full(L)
    L.uih_push_char_key(ord("d"))  # Windows becomes the default: the mark moves onto its tile, the banner goes
    L.uih_step()
    settle(L)
    assert_matches_full(L)
    L.uih_nv_reset()
