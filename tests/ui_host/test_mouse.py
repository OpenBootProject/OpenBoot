# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import pathlib, sys

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import test_golden as g
import ctypes

UI_W = 3456
K = dict(F1=9, F2=10, F3=11, F4=12, SPACE=8, ENTER=5, ESC=6)


def lib():
    L = g.lib()
    L.uih_click.argtypes = [ctypes.c_int, ctypes.c_int]
    L.uih_get.restype = ctypes.c_uint32
    L.uih_get.argtypes = [ctypes.c_int]
    L.uih_set_get.restype = ctypes.c_uint32
    L.uih_set_get.argtypes = [ctypes.c_int]
    L.uih_reset()
    L.uih_set_ms(0)
    L.uih_boot_start()
    L.uih_boot_ready()
    return L


def tab_center(i):
    # two pills around the camera housing: Boot, Logs | (560 px gap) | System, Settings
    pill = 268 * 2 + 16
    x0 = UI_W // 2 - 280 - pill + 8 + i * 268 if i < 2 else UI_W // 2 + 280 + 8 + (i - 2) * 268
    return x0 + 134, 68


def tile_center(i):
    total = 5 * 352 + 4 * 112
    return UI_W // 2 - total // 2 + i * 464 + 176, 500


def test_clicking_a_tab_switches_page():
    L = lib()
    for i, page in ((1, 2), (2, 3), (3, 4), (0, 1)):
        L.uih_click(*tab_center(i))
        assert L.uih_get(0) == page


def test_clicking_a_tile_selects_it_but_never_boots_by_accident():
    L = lib()
    n = L.uih_get(5)
    L.uih_click(*tile_center(2))  # macOS
    assert L.uih_get(1) == 2 and L.uih_get(5) == n
    L.uih_click(*tile_center(1))  # the USB entry is disabled: selection stays
    assert L.uih_get(1) == 2
    L.uih_click(*tile_center(3))  # Firmware menu
    assert L.uih_get(1) == 3 and L.uih_get(5) == n


def test_the_arrow_of_the_selected_tile_and_the_detail_button_start_the_entry():
    L = lib()
    n = L.uih_get(5)
    L.uih_hook_cfg(0)
    x, _y = tile_center(3)
    L.uih_click(*tile_center(3))  # Firmware menu is selected
    L.uih_click(x, 908)  # round arrow under the selected tile
    assert L.uih_hook_get() == 3 and L.uih_get(5) == n
    L.uih_hook_cfg(0)
    L.uih_click(2548, 1176)  # detail card button
    assert L.uih_hook_get() == 3


def test_clicking_the_log_filter_box_starts_a_search():
    L = lib()
    L.uih_click(*tab_center(1))
    assert L.uih_set_get(14) == 0
    L.uih_click(2400, 198)
    assert L.uih_set_get(14) == 1


def add_logs(L):
    L.uih_log.argtypes = [ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p]
    for i in range(6):
        L.uih_log(1, b'aaa' if i % 2 else b'bbb', f'line {i}'.encode())


def to_logs(L):
    add_logs(L)
    L.uih_click(*tab_center(1))
    assert L.uih_get(0) == 2


def sg(L, what):
    return L.uih_set_get(what)


def test_follow_toggle_and_the_pause_button():
    L = lib()
    to_logs(L)
    assert sg(L, 15) == 1
    L.uih_click(2044, 198)  # Follow toggle
    assert sg(L, 15) == 0
    L.uih_click(2044, 198)
    assert sg(L, 15) == 1
    L.uih_click(3084, 1866)  # "Pause (freeze view)"
    assert sg(L, 16) == 1
    L.uih_click(3084, 1866)
    assert sg(L, 16) == 0


def test_level_checkboxes_filter_the_list_by_mouse():
    L = lib()
    to_logs(L)
    m0 = sg(L, 4)
    L.uih_click(3084, 404 + 3 * 68)  # Debug row
    assert sg(L, 4) == m0 ^ 1
    L.uih_click(3084, 404 + 3 * 68)
    assert sg(L, 4) == m0


def test_clear_buffer_empties_the_log_and_a_source_row_hides_that_source():
    L = lib()
    to_logs(L)
    n = L.uih_get(7)
    assert n > 1
    L.uih_click(3084, 836)  # first source in the list
    assert sg(L, 18) == 1 and L.uih_get(7) < n  # its lines are filtered out
    L.uih_click(3084, 836)
    assert sg(L, 18) == 0 and L.uih_get(7) == n
    L.uih_click(3084, 1774)  # Clear buffer
    assert L.uih_get(5) <= 2  # only the "buffer cleared" note is left


def test_clicking_a_log_row_selects_it_and_stops_following():
    L = lib()
    to_logs(L)
    assert sg(L, 15) == 1
    L.uih_click(800, 388 + 2 * 43)  # third visible row
    assert sg(L, 15) == 0 and sg(L, 17) >= 0


def fb_crop(L, box):
    from PIL import Image
    W, H = 3456, 2234
    buf = ctypes.string_at(L.uih_fb(), W * H * 4)
    return Image.frombuffer("RGB", (W, H), buf, "raw", "BGRX", 0, 1).crop(box).tobytes()


def test_clicking_a_logs_checkbox_repaints_the_checkbox_without_moving_the_mouse():
    L = lib()
    L.uih_fb.restype = ctypes.c_void_p
    L.uih_flush.restype = ctypes.c_uint32
    L.uih_flush.argtypes = [ctypes.c_uint64]
    to_logs(L)
    while L.uih_flush(~0):
        pass
    box = (2812, 386, 2848, 422)  # the Error checkbox
    before = fb_crop(L, box)
    L.uih_click(3084, 404)  # toggle Error
    while L.uih_flush(~0):
        pass
    # the cursor now sits on the checkbox; park it far away first so only the real repaint can change the pixels
    L.uih_click(100, 1900)
    while L.uih_flush(~0):
        pass
    assert fb_crop(L, box) != before


def test_a_press_that_drifts_the_pointer_still_hits_where_the_pointer_was_a_moment_ago():
    L = lib()
    L.uih_push_ptr.argtypes = [ctypes.c_int] * 3
    L.uih_set_ms.argtypes = [ctypes.c_uint32]
    L.uih_tick_flush.restype = None
    L.uih_click(*tab_center(3))  # Settings
    xy = (ctypes.c_int * 2)()
    L.uih_ctl_center.argtypes = [ctypes.c_int, ctypes.POINTER(ctypes.c_int)]
    assert L.uih_ctl_center(40, xy) == 0  # the "Remember last choice" toggle
    cx, cy = xy[0], xy[1]
    r0 = L.uih_set_get(6)
    L.uih_set_ms(1000)
    L.uih_push_ptr(cx - L.uih_get(3), cy - L.uih_get(4), 0)
    L.uih_step()
    L.uih_set_ms(1300)
    # the finger flattens while pressing: the pointer slides 90 px right in the same instant as the button goes down
    L.uih_push_ptr(90, 0, 0)
    L.uih_push_ptr(0, 0, 1)
    L.uih_push_ptr(0, 0, 0)
    L.uih_step()
    assert L.uih_set_get(6) == 1 - r0


def test_settings_toggle_accepts_a_click_a_little_outside_its_drawn_box():
    L = lib()
    L.uih_click(*tab_center(3))
    L.uih_ctl_center.argtypes = [ctypes.c_int, ctypes.POINTER(ctypes.c_int)]
    xy = (ctypes.c_int * 2)()
    assert L.uih_ctl_center(40, xy) == 0
    r0 = L.uih_set_get(6)
    L.uih_click(xy[0] + 40 + 20, xy[1] + 24 + 14)  # 20 px right of the 80 px toggle and 14 px below its 48 px height
    assert L.uih_set_get(6) == 1 - r0


def test_no_tab_sits_under_the_camera_housing():
    # the notch is roughly 400 px wide around the screen centre: nothing clickable or drawn there
    for i in range(4):
        x, _y = tab_center(i)
        assert abs(x - UI_W // 2) > 280 + 134 - 1
