# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import ctypes, pathlib, sys

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import test_golden as g

K = dict(LEFT=1, RIGHT=2, UP=3, DOWN=4, ENTER=5, ESC=6, TAB=7, F4=12)
G = dict(focus=0, timeout=1, unsaved=2, log_level=3, mask=4, usb=5, remember=6, cat=7, ts=8, ptr_active=9,
         holdkey=13, search=14, kbl_idx=19, kbl_last=20)
CTL_TIMEOUT0, CTL_USB0, CTL_LOG0, CTL_REMEMBER, CTL_SAVE, CTL_CAT0 = 10, 20, 30, 40, 50, 0


def lib():
    L = g.lib()
    L.uih_set_get.restype = ctypes.c_uint32
    L.uih_set_get.argtypes = [ctypes.c_int]
    L.uih_ctl_center.argtypes = [ctypes.c_int, ctypes.POINTER(ctypes.c_int)]
    L.uih_click.argtypes = [ctypes.c_int, ctypes.c_int]
    L.uih_get.restype = ctypes.c_uint32
    L.uih_get.argtypes = [ctypes.c_int]
    L.uih_writes.restype = ctypes.c_uint64
    L.uih_flush.restype = ctypes.c_uint32
    L.uih_flush.argtypes = [ctypes.c_uint64]
    L.uih_render(4)  # Settings page with the fixture state (focus on row 1)
    return L


def val(L, k):
    return L.uih_set_get(G[k])


def press(L, *keys):
    for k in keys:
        L.uih_push_key(K[k])
    L.uih_step()


def center(L, ctl):
    xy = (ctypes.c_int * 2)()
    assert L.uih_ctl_center(ctl, xy) == 0, ctl
    return xy[0], xy[1]


def test_focus_walks_every_row_including_the_hold_key_row():
    L = lib()
    assert val(L, "focus") == 1  # timeout row
    press(L, "DOWN")
    assert val(L, "focus") == 2  # remember
    press(L, "DOWN")
    assert val(L, "focus") == 3  # hold-key override is a normal row now
    press(L, "ENTER")
    assert val(L, "holdkey") == 0  # Enter toggles it
    press(L, "UP", "UP")
    assert val(L, "focus") == 1


def test_left_right_changes_timeout_and_marks_unsaved():
    L = lib()
    u0, t0 = val(L, "unsaved"), val(L, "timeout")
    press(L, "RIGHT")
    assert val(L, "timeout") == min(3, t0 + 1) and val(L, "unsaved") == u0 + 1
    press(L, "LEFT", "LEFT", "LEFT", "LEFT")
    assert val(L, "timeout") == 0  # clamps, no wrap


def test_log_level_applies_live_and_is_not_unsaved():
    L = lib()
    press(L, "DOWN", "DOWN", "DOWN", "DOWN")  # remember -> hold-key -> usb mode -> log level
    assert val(L, "focus") == 5
    u0 = val(L, "unsaved")
    press(L, "RIGHT")  # Info -> Debug (segment order Error, Warn, Info, Debug)
    assert val(L, "log_level") == 0 and val(L, "mask") == 0xF
    press(L, "LEFT", "LEFT", "LEFT")
    assert val(L, "log_level") == 3 and val(L, "mask") == 0x8
    assert val(L, "unsaved") == u0


def test_toggle_with_enter_and_usb_mode_selection():
    L = lib()
    press(L, "DOWN")
    r0 = val(L, "remember")
    press(L, "ENTER")
    assert val(L, "remember") == 1 - r0
    press(L, "DOWN", "DOWN")  # hold-key -> usb mode
    press(L, "RIGHT")
    assert val(L, "usb") == 1


def test_save_button_writes_the_timeout_and_marks_it_saved():
    L = lib()
    assert val(L, "unsaved") >= 1
    x, y = center(L, CTL_TIMEOUT0 + 2)  # the fixture's unsaved count is not a pick: the maintainer picks 10 s
    L.uih_click(x, y)
    x, y = center(L, CTL_SAVE)
    L.uih_click(x, y)
    assert L.uih_nv_calls() == 1  # one ob-timeout write through the writer (test_menu.py checks the variable)
    assert val(L, "unsaved") == 0


def test_click_selects_a_segment_and_focuses_its_row():
    L = lib()
    x, y = center(L, CTL_TIMEOUT0 + 3)  # "30 s"
    L.uih_click(x, y)
    assert val(L, "timeout") == 3 and val(L, "focus") == 1
    x, y = center(L, CTL_USB0 + 2)  # "OS"
    L.uih_click(x, y)
    assert val(L, "usb") == 2 and val(L, "focus") == 4


def test_click_on_toggle_and_category():
    L = lib()
    r0 = val(L, "remember")
    L.uih_click(*center(L, CTL_REMEMBER))
    assert val(L, "remember") == 1 - r0
    L.uih_click(*center(L, CTL_CAT0 + 3))
    assert val(L, "cat") == 3


def test_tab_cycles_categories_and_esc_leaves_the_page():
    L = lib()
    c0 = val(L, "cat")
    press(L, "TAB")
    assert val(L, "cat") == (c0 + 1) % 6
    press(L, "ESC")
    assert L.uih_get(0) != 4  # left Settings


def test_pointer_move_repaints_only_a_small_area_and_enables_the_cursor():
    L = lib()
    while L.uih_flush(10**9):
        pass
    w0 = L.uih_writes()
    L.uih_push_ptr(5, 5, 0)
    L.uih_step()
    while L.uih_flush(10**9):
        pass
    assert val(L, "ptr_active") == 1
    assert 0 < L.uih_writes() - w0 < 30_000


def test_unsaved_counts_changed_fields_not_actions():
    L = lib()
    u0, t0 = val(L, "unsaved"), val(L, "timeout")
    L.uih_click(*center(L, CTL_TIMEOUT0 + 3))
    L.uih_click(*center(L, CTL_TIMEOUT0 + 2))
    L.uih_click(*center(L, CTL_TIMEOUT0 + 3))
    assert val(L, "unsaved") == u0 + 1  # one field changed, however many times it was touched
    L.uih_click(*center(L, CTL_TIMEOUT0 + t0))
    assert val(L, "unsaved") == u0  # back to the original value: nothing is unsaved any more
    L.uih_click(*center(L, CTL_USB0 + 2))
    L.uih_click(*center(L, CTL_USB0 + 1))
    assert val(L, "unsaved") == u0 + 1
    press(L, "RIGHT", "RIGHT", "RIGHT")  # the focus is on USB mode now: clamps at the end, no extra counts
    assert val(L, "unsaved") == u0 + 1


CTL_DROPDOWN = 43


def test_default_row_opens_no_list_and_points_at_the_boot_page():
    L = lib()
    u0, n0 = val(L, "unsaved"), L.uih_get(5)
    L.uih_click(*center(L, CTL_DROPDOWN))
    assert val(L, "unsaved") == u0 and L.uih_nv_calls() == 0  # nothing changed, nothing written
    assert L.uih_get(5) == n0 + 1  # the hint: choose it on the Boot page


CTL_KBL0 = 70


def test_keyboard_backlight_setting_lives_in_the_input_category_and_applies_immediately():
    L = lib()
    assert val(L, "kbl_idx") == 1  # default 30 %
    L.uih_click(*center(L, CTL_CAT0 + 3))  # Input
    assert val(L, "cat") == 3
    u0 = val(L, "unsaved")
    L.uih_click(*center(L, CTL_KBL0 + 2))  # 60 %
    assert val(L, "kbl_idx") == 2 and val(L, "kbl_last") == 60
    L.uih_click(*center(L, CTL_KBL0 + 3))
    assert val(L, "kbl_last") == 100
    L.uih_click(*center(L, CTL_KBL0 + 0))
    assert val(L, "kbl_idx") == 0 and val(L, "kbl_last") == 0
    assert val(L, "unsaved") == u0  # live setting: nothing to save or reboot for
    press(L, "RIGHT", "RIGHT")
    assert val(L, "kbl_idx") == 2 and val(L, "kbl_last") == 60


def test_backlight_controls_are_not_active_in_other_categories():
    L = lib()
    L.uih_click(*center(L, CTL_CAT0 + 1))  # Boot
    n = val(L, "kbl_last")
    assert L.uih_ctl_center(CTL_KBL0, (ctypes.c_int * 2)()) != 0  # the controls do not even exist there
    L.uih_click(2900, 700)
    assert val(L, "kbl_last") == n and val(L, "kbl_idx") == 1
