# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import ctypes, sys, pathlib

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import test_golden as g


def lib():
    L = g.lib()
    L.uih_set_ms.argtypes = [ctypes.c_uint32]
    L.uih_log.argtypes = [ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p]
    L.uih_stage_name_dt.argtypes = [ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p]
    L.uih_fb_hash.restype = ctypes.c_uint32
    L.uih_writes.restype = ctypes.c_uint64
    L.uih_flush.restype = ctypes.c_uint32
    L.uih_flush.argtypes = [ctypes.c_uint64]
    L.uih_get.restype = ctypes.c_uint32
    L.uih_get.argtypes = [ctypes.c_int]
    L.uih_set_get.restype = ctypes.c_uint32
    L.uih_set_get.argtypes = [ctypes.c_int]
    return L


def test_slow_stage_does_not_overflow_the_dt_field():
    L = lib()
    L.uih_reset()
    L.uih_set_ms(0)
    L.uih_boot_start()
    L.uih_stage_cp(48)  # USB link stage starts running (HPM powered)
    L.uih_set_ms(150_000)  # the port needs two and a half minutes to come up
    L.uih_stage_cp(27)
    name, dt = ctypes.create_string_buffer(32), ctypes.create_string_buffer(16)
    L.uih_stage_name_dt(5, name, dt)
    assert dt.value == b"150000 ms"
    L.uih_stage_name_dt(6, name, dt)
    assert name.value == b"Input devices"  # the neighbour must be intact


def test_logs_page_stays_correct_after_the_ring_wrapped():
    L = lib()
    L.uih_render(2)  # Logs page, follow on
    for i in range(450):
        L.uih_log(1, b"t", f"line {i}".encode())
    L.uih_set_ms(5000)
    L.uih_tick_flush()  # the 1 Hz stale-list repaint
    incremental = L.uih_fb_hash()
    L.uih_dirty_all_flush()  # ground truth: a full redraw of the same state
    assert L.uih_fb_hash() == incremental


def test_wrapped_ring_does_not_repaint_the_whole_list_per_append():
    L = lib()
    L.uih_render(2)
    for i in range(450):
        L.uih_log(1, b"t", f"line {i}".encode())
    L.uih_set_ms(5000)
    L.uih_tick_flush()
    w0 = L.uih_writes()
    L.uih_log(1, b"t", b"one more")
    while L.uih_flush(10**9):
        pass
    assert L.uih_writes() - w0 < 500_000  # counters only; the list waits for the 1 Hz repaint


def test_system_refresh_repaints_only_the_uptime_row():
    L = lib()
    L.uih_render(3)
    L.uih_set_ms(5000)
    L.uih_refresh_force()
    L.uih_tick_flush()
    w0 = L.uih_writes()
    L.uih_set_ms(6000)
    L.uih_refresh_force()
    while L.uih_flush(10**9):
        pass
    assert 0 < L.uih_writes() - w0 < 80_000


def test_hidden_settings_categories_do_not_change_values():
    L = lib()
    L.uih_render(4)
    L.uih_push_key(7)  # Tab -> next category (Display)
    L.uih_step()
    assert L.uih_set_get(7) != 1
    t0, u0 = L.uih_set_get(1), L.uih_set_get(2)
    for k in (2, 2, 5):
        L.uih_push_key(k)
    L.uih_step()
    assert (L.uih_set_get(1), L.uih_set_get(2)) == (t0, u0)


def test_overlong_utf8_is_sanitised_not_decoded_to_nul():
    L = lib()
    L.uih_reset()
    L.uih_model_reset()
    n0 = L.uih_get(5)
    L.uih_log(1, b"t", b"a\xe0\x80\x80b")
    src, msg = ctypes.create_string_buffer(8), ctypes.create_string_buffer(146)
    L.uih_log_get.argtypes = [ctypes.c_uint, ctypes.c_char_p, ctypes.c_char_p]
    L.uih_log_get(n0, src, msg)
    assert msg.raw.split(b"\0")[0] == b"a???b"
