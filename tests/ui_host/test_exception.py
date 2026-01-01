# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import ctypes, pathlib, sys

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import test_golden as g
from PIL import Image

W, H = 3456, 2234
U64 = ctypes.c_uint64


def lib():
    L = g.lib()
    L.uih_exc_set.argtypes = [U64] * 5
    L.uih_set_ms.argtypes = [ctypes.c_uint32]
    L.uih_log_get.argtypes = [ctypes.c_uint, ctypes.c_char_p, ctypes.c_char_p]
    L.uih_get.restype = ctypes.c_uint32
    L.uih_get.argtypes = [ctypes.c_int]
    L.uih_sys_val.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_char_p]
    L.uih_fb.restype = ctypes.c_void_p
    L.uih_reset()
    L.uih_exc_set(0, 0, 0, 0, 0)
    L.uih_set_ms(0)
    L.uih_boot_start()
    return L


def last(L):
    n = L.uih_get(5)
    src, msg = ctypes.create_string_buffer(8), ctypes.create_string_buffer(146)
    lv = L.uih_log_get(n - 1, src, msg)
    return lv, src.value.decode(), msg.raw.split(b"\0")[0].decode()


def esr(ec, iss=0x10):
    return (ec << 26) | (1 << 25) | iss


def test_new_exception_is_logged_as_an_error_with_decoded_class():
    L = lib()
    n0 = L.uih_get(5)
    L.uih_tick_flush()
    assert L.uih_get(5) == n0  # nothing recorded yet
    L.uih_exc_set(1, esr(0x25), 0xFFFFFD0034AB12C0, 0x00000002947F0000, 0x600003C5)
    L.uih_tick_flush()
    lv, src, msg = last(L)
    assert lv == 3 and src == "fault"
    assert "#1" in msg and "data abort" in msg
    assert "ESR=0x" in msg and "ELR=0xfffffd0034ab12c0" in msg and "FAR=0x00000002947f0000" in msg


def test_same_record_is_not_logged_twice_and_a_second_one_is():
    L = lib()
    L.uih_exc_set(1, esr(0x25), 0x1000, 0x2000, 0)
    L.uih_tick_flush()
    n1 = L.uih_get(5)
    L.uih_tick_flush()
    L.uih_tick_flush()
    assert L.uih_get(5) == n1
    L.uih_exc_set(2, esr(0x2F, 0), 0x3000, 0, 0)  # SError
    L.uih_tick_flush()
    assert L.uih_get(5) == n1 + 1 and "#2" in last(L)[2] and "SError" in last(L)[2]


def test_class_names():
    L = lib()
    for ec, word in ((0x15, "SVC"), (0x3C, "BRK"), (0x21, "instruction abort"), (0x00, "unknown")):
        L.uih_exc_set(ec + 10, esr(ec), 1, 2, 3)
        L.uih_tick_flush()
        assert word.lower() in last(L)[2].lower(), (ec, last(L))
    L.uih_exc_set(99, esr(0x1A), 1, 2, 3)
    L.uih_tick_flush()
    assert "EC 0x1a" in last(L)[2]


def test_system_page_shows_the_last_exception():
    L = lib()
    out = ctypes.create_string_buffer(40)
    L.uih_refresh_force()
    L.uih_sys_val(2, 3, out)
    assert out.value == b"none"
    L.uih_exc_set(3, esr(0x25), 0xFFFFFD0034AB12C0, 0x10, 0)
    L.uih_tick_flush()
    L.uih_refresh_force()
    L.uih_sys_val(2, 3, out)
    assert b"#3" in out.value and b"EC 0x25" in out.value


def _red_in_top_bar(L):
    L.uih_dirty_all_flush()
    buf = ctypes.string_at(L.uih_fb(), W * H * 4)
    img = Image.frombuffer("RGB", (W, H), buf, "raw", "BGRX", 0, 1).crop((2300, 30, 3420, 92))
    return any(r > 200 and g < 100 and b < 100 for r, g, b in img.getdata())


def test_top_bar_shows_a_red_fault_dot_only_after_an_exception():
    L = lib()
    L.uih_boot_ready()
    assert not _red_in_top_bar(L)
    L.uih_exc_set(1, esr(0x25), 1, 2, 3)
    L.uih_tick_flush()
    assert _red_in_top_bar(L)
