# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The diagnostics band (ui.h ui_diag_*): the lines, their repeat into the log, and the pinned red band over the bottom of every page."""
import ctypes
import pathlib
import sys

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import test_golden as g

W, H = 3456, 2234
BAND_BG = 0x2a1214  # the band's fill (ui_view_chrome.c ui_paint_diag)
RED = 0xf85149      # C_RED, its ring and the error level


def lib():
    L = g.lib()
    L.uih_diag_set.argtypes = [ctypes.c_uint, ctypes.c_char_p]
    L.uih_diag_get.argtypes = [ctypes.c_uint, ctypes.c_char_p]
    L.uih_diag_get.restype = ctypes.c_int
    L.uih_diag_tick.argtypes = [ctypes.c_uint32]
    L.uih_log_get.argtypes = [ctypes.c_uint, ctypes.c_char_p, ctypes.c_char_p]
    L.uih_log_get.restype = ctypes.c_int
    L.uih_get.restype = ctypes.c_uint32
    L.uih_model_reset()
    return L


def diag_records(L):
    out = []
    i = 0
    while True:
        src, msg = ctypes.create_string_buffer(8), ctypes.create_string_buffer(160)
        lv = L.uih_log_get(i, src, msg)
        if lv < 0:
            return out
        if src.value == b"diag":
            out.append((lv, msg.value.decode()))
        i += 1


def px(L, page, x, y, diag):
    ctypes.c_int.in_dll(L, "uih_diag_fixture").value = 1 if diag else 0
    ptr = L.uih_render(page)
    v = ctypes.cast(ptr, ctypes.POINTER(ctypes.c_uint32))[y * W + x]
    return v & 0xffffff  # BGRX word: 0x00RRGGBB


def test_set_logs_once_as_an_error_and_clears_with_an_empty_text():
    L = lib()
    L.uih_diag_set(0, b"DEBUG CORE FAILED: x")
    L.uih_diag_set(3, b"MTP failed")
    assert diag_records(L) == [(3, "DEBUG CORE FAILED: x"), (3, "MTP failed")]  # level 3 = ERROR
    buf = ctypes.create_string_buffer(256)
    assert L.uih_diag_get(0, buf) == 20 and buf.value == b"DEBUG CORE FAILED: x"
    L.uih_diag_set(0, b"")
    assert L.uih_diag_get(0, buf) == 0
    assert len(diag_records(L)) == 2  # a clear is not logged
    L.uih_diag_set(7, b"no such slot")  # out of range: ignored
    assert len(diag_records(L)) == 2
    L.uih_diag_set(3, b"")


def test_the_text_is_cut_at_the_line_length_and_a_slot_replaces_its_line():
    L = lib()
    L.uih_diag_set(1, b"x" * 400)
    buf = ctypes.create_string_buffer(512)
    assert L.uih_diag_get(1, buf) == 199  # UI_DIAG_LEN - 1
    L.uih_diag_set(1, b"short")
    assert L.uih_diag_get(1, buf) == 5 and buf.value == b"short"
    L.uih_diag_set(1, b"")


def test_the_lines_come_back_into_the_log_every_5_s_twelve_times_then_stop():
    L = lib()
    L.uih_set_ms(0)
    L.uih_diag_set(0, b"line a")
    L.uih_diag_set(2, b"line c")
    base = len(diag_records(L))
    assert base == 2
    L.uih_diag_tick(4999)
    assert len(diag_records(L)) == base  # not yet
    t = 5000
    for n in range(1, 13):
        L.uih_diag_tick(t)
        assert len(diag_records(L)) == base + 2 * n  # both lines, newest again
        L.uih_diag_tick(t + 100)  # within the period: nothing
        assert len(diag_records(L)) == base + 2 * n
        t += 5000
    L.uih_diag_tick(t + 60000)
    assert len(diag_records(L)) == base + 24  # twelve repeats, no more
    L.uih_diag_set(0, b"")
    L.uih_diag_set(2, b"")
    L.uih_diag_tick(t + 120000)
    assert len(diag_records(L)) == base + 24  # nothing set: nothing repeated


def test_the_band_is_painted_over_the_bottom_of_the_boot_and_init_pages_only_while_a_line_is_set():
    L = lib()
    # inside the band's left margin, left of the text: its fill; without lines the page's own pixels
    for page in (0, 1):
        with_band = px(L, page, 60, 1960, True)
        without = px(L, page, 60, 1960, False)
        assert with_band == BAND_BG, hex(with_band)
        assert without != BAND_BG
    # the band's red ring at its top edge
    ring = px(L, 1, 1000, 1901, True)
    assert ring == RED, hex(ring)
    ctypes.c_int.in_dll(L, "uih_diag_fixture").value = 0
