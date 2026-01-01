# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import ctypes, pathlib, subprocess, sys

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import test_golden as g

ROWS = 39
K = dict(UP=3, DOWN=4, ENTER=5, ESC=6, F2=10, PGUP=13, PGDN=14, END=15)


def logs_lib():
    L = g.lib()
    L.uih_logs_get.restype = ctypes.c_uint32
    L.uih_logs_get.argtypes = [ctypes.c_int]
    L.uih_log.argtypes = [ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p]
    L.uih_flush.restype = ctypes.c_uint32
    L.uih_flush.argtypes = [ctypes.c_uint64]
    L.uih_writes.restype = ctypes.c_uint64
    L.uih_render(2)  # Logs page with the 38-line fixture, follow on
    return L


def press(L, *keys):
    for k in keys:
        L.uih_push_key(K[k])
    L.uih_step()


def test_follow_append_dirties_only_the_new_row():
    L = logs_lib()
    w0 = L.uih_writes()
    L.uih_log(1, b"usb", b"one more line")
    while L.uih_flush(10**9):
        pass
    words = L.uih_writes() - w0
    assert 0 < words < 450_000  # a row + counters, not the 4.8 M-pixel list
    assert L.uih_logs_get(0) == 0  # still page 0


def test_follow_shows_the_last_rows_once_the_list_is_longer_than_the_window():
    L = logs_lib()
    for i in range(10):
        L.uih_log(1, b"t", f"filler {i}".encode())
    assert L.uih_logs_get(3) == 47
    assert L.uih_logs_get(0) == 47 - ROWS and L.uih_logs_get(1) == 1  # a tail window, never a mostly-empty page


def test_follow_with_a_full_ring_still_fills_the_whole_window():
    L = logs_lib()
    for i in range(600):
        L.uih_log(1, b"t", f"line {i}".encode())
    assert L.uih_logs_get(3) == 400 and L.uih_logs_get(0) == 400 - ROWS  # 39 rows visible, not 10


def test_a_burst_of_appends_triggers_one_throttled_repaint():
    L = logs_lib()
    L.uih_set_ms(10_000)
    L.uih_tick_flush()
    while L.uih_flush(10**9):
        pass
    w0 = L.uih_writes()
    for i in range(80):  # all within the same 100 ms slot
        L.uih_log(1, b"t", f"burst {i}".encode())
    L.uih_tick_flush()
    while L.uih_flush(10**9):
        pass
    list_px = 2740 * 1860
    assert L.uih_writes() - w0 < 2 * list_px  # at most one list repaint plus counters, not 80


def test_pgup_disables_follow_and_end_restores():
    L = logs_lib()
    for i in range(100):
        L.uih_log(1, b"t", f"line {i}".encode())
    press(L, "PGUP")
    assert L.uih_logs_get(1) == 0
    top = L.uih_logs_get(0)
    assert top < L.uih_logs_get(3) - ROWS
    press(L, "END")
    n = L.uih_logs_get(3)
    assert L.uih_logs_get(1) == 1 and L.uih_logs_get(0) == n - ROWS


def test_up_down_move_selection_and_scroll_the_window():
    L = logs_lib()
    press(L, "UP")
    assert L.uih_logs_get(1) == 0 and L.uih_logs_get(2) == L.uih_logs_get(3) - 2  # from the last row up one
    for _ in range(50):
        press(L, "UP")
    assert L.uih_logs_get(2) <= L.uih_logs_get(0) + ROWS - 1 and L.uih_logs_get(2) >= L.uih_logs_get(0)


def test_level_counts_come_from_the_ring():
    L = logs_lib()
    assert (L.uih_logs_get(4), L.uih_logs_get(5), L.uih_logs_get(6), L.uih_logs_get(7)) == (1, 4, 32, 0)


def test_search_is_case_insensitive_over_source_and_message():
    L = logs_lib()
    total = L.uih_logs_get(3)
    L.uih_push_char_key(ord("/"))
    L.uih_step()
    assert L.uih_logs_get(8) == 1
    for ch in "USB":
        L.uih_push_char_key(ord(ch))
    L.uih_step()
    n = L.uih_logs_get(3)
    assert 0 < n < total
    for _ in range(3):
        L.uih_push_char_key(8)  # backspace
    L.uih_step()
    assert L.uih_logs_get(3) == total
    press(L, "ESC")
    assert L.uih_logs_get(8) == 0


def test_opening_logs_in_follow_mode_shows_the_newest_records():
    L = logs_lib()
    L.uih_render(3)  # System page: logs accumulate while Logs is not shown
    for i in range(120):
        L.uih_log(1, b"t", f"background {i}".encode())
    press(L, "F2")
    assert L.uih_logs_get(1) == 1 and L.uih_logs_get(0) == L.uih_logs_get(3) - ROWS
