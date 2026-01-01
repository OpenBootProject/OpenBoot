# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import ctypes, pathlib, sys

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import test_golden as g

WIN, USB, MAC, FW, OPTIONS = range(5)
K = dict(LEFT=1, RIGHT=2, ENTER=5)


def lib():
    L = g.lib()
    L.uih_entry_set.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_char_p]
    L.uih_hook_cfg.argtypes = [ctypes.c_int]
    L.uih_get.restype = ctypes.c_uint32
    L.uih_get.argtypes = [ctypes.c_int]
    L.uih_log_get.argtypes = [ctypes.c_uint, ctypes.c_char_p, ctypes.c_char_p]
    L.uih_reset()
    L.uih_model_reset()
    L.uih_boot_ready()
    return L


def press(L, *ks):
    for k in ks:
        L.uih_push_key(K[k])
    L.uih_step()


def last_msg(L):
    n = L.uih_get(5)
    src, msg = ctypes.create_string_buffer(8), ctypes.create_string_buffer(146)
    L.uih_log_get(n - 1, src, msg)
    return msg.raw.split(b"\0")[0].decode()


def test_enabling_the_usb_entry_makes_it_selectable_and_updates_its_subtitle():
    L = lib()
    assert L.uih_entry_enabled(USB) == 0
    L.uih_entry_set(USB, 1, b"NVMe0 \xc2\xb7 EFI \xc2\xb7 found")
    assert L.uih_entry_enabled(USB) == 1
    press(L, "LEFT", "LEFT")
    assert L.uih_get(1) == USB  # selection can now land on the medium


def test_disabling_the_selected_entry_moves_the_selection_to_the_firmware_menu():
    L = lib()
    L.uih_entry_set(USB, 1, b"x")
    press(L, "LEFT", "LEFT")
    assert L.uih_get(1) == USB
    L.uih_entry_set(USB, 0, None)
    assert L.uih_get(1) == FW


def test_enter_calls_the_boot_hook_and_a_handled_entry_logs_nothing_else():
    L = lib()
    L.uih_entry_set(USB, 1, b"x")
    press(L, "LEFT", "LEFT")  # the medium
    L.uih_hook_cfg(0)  # the EFI side took the request
    n = L.uih_get(5)
    press(L, "ENTER")
    assert L.uih_hook_get() == USB
    assert "cannot be started" not in last_msg(L) and L.uih_get(5) == n


def test_unhandled_hook_falls_back_to_a_log_line():
    L = lib()
    L.uih_hook_cfg(-1)
    press(L, "LEFT", "ENTER")  # macOS (Windows and USB are disabled and skipped)
    assert L.uih_hook_get() == MAC
    assert "cannot be started here" in last_msg(L)
