# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import ctypes, pathlib, sys

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import test_golden as g
from PIL import Image

K = dict(F1=9, F2=10, SPACE=8, ENTER=5, ESC=6)
W, H = 3456, 2234


def lib():
    L = g.lib()
    L.uih_set_ms.argtypes = [ctypes.c_uint32]
    L.uih_boot_get.restype = ctypes.c_uint32
    L.uih_boot_get.argtypes = [ctypes.c_int]
    L.uih_log_get.argtypes = [ctypes.c_uint, ctypes.c_char_p, ctypes.c_char_p]
    L.uih_get.restype = ctypes.c_uint32
    L.uih_get.argtypes = [ctypes.c_int]
    L.uih_ui_state.restype = ctypes.c_uint32
    L.uih_ui_state.argtypes = [ctypes.c_int]
    L.uih_reset()
    L.uih_set_ms(0)
    L.uih_boot_start()
    return L


def last_log(L):
    n = L.uih_get(5)
    src, msg = ctypes.create_string_buffer(8), ctypes.create_string_buffer(146)
    lv = L.uih_log_get(n - 1, src, msg)
    return lv, src.value.decode(), msg.raw.split(b"\0")[0].decode()


def recent(L, k=4):
    n = L.uih_get(5)
    out = []
    for i in range(max(0, n - k), n):
        src, msg = ctypes.create_string_buffer(8), ctypes.create_string_buffer(146)
        lv = L.uih_log_get(i, src, msg)
        out.append((lv, src.value.decode(), msg.raw.split(b"\0")[0].decode()))
    return out


def test_checkpoints_write_real_boot_events_to_the_log():
    L = lib()
    for cp, (src, text) in {19: ("pmgr", "ATC0 USB"), 21: ("dart", "DMA"), 48: ("hpm", "power"), 6: ("usb", "DWC3")}.items():
        L.uih_stage_cp(cp)
        assert any(s == src and text.lower() in m.lower() and lv == 1 for lv, s, m in recent(L)), (cp, recent(L))


def test_error_checkpoints_are_logged_as_errors():
    L = lib()
    for cp in (38, 51, 53):
        L.uih_stage_cp(cp)
        lv, s, m = last_log(L)
        assert lv == 3, (cp, lv, m)


def test_usb1_progress_checkpoints_are_not_logged():
    """The host controller's bring-up ids (70..199, openboot_xhci.c) used to put a bare 'USB1 checkpoint N' line on the screen each: they log nothing now."""
    L = lib()
    for cp in (70, 73, 80, 96, 100, 110, 116, 120, 124, 170, 176, 179, 199):
        before = L.uih_get(5)
        L.uih_stage_cp(cp)
        assert L.uih_get(5) == before, (cp, recent(L))


def test_unknown_checkpoint_adds_nothing_and_first_contact_is_logged_once():
    L = lib()
    n = L.uih_get(5)
    L.uih_stage_cp(999)
    assert L.uih_get(5) == n
    L.uih_contact()
    hosts = [r for r in recent(L, 8) if "host attached" in r[2]]
    assert len(hosts) == 1
    n1 = L.uih_get(5)
    L.uih_contact()
    assert L.uih_get(5) == n1  # logged once


def test_timestamps_toggle_hides_the_time_column():
    L = lib()
    L.uih_render(2)
    L.uih_set_ts(0)
    L.uih_dirty_all_flush()
    img = Image.frombuffer("RGB", (W, H), ctypes.string_at(L.uih_fb(), W * H * 4), "raw", "BGRX", 0, 1) if False else None
    L.uih_fb.restype = ctypes.c_void_p
    buf = ctypes.string_at(L.uih_fb(), W * H * 4)
    img = Image.frombuffer("RGB", (W, H), buf, "raw", "BGRX", 0, 1).crop((100, 380, 290, 2050))
    assert max(b for _r, _g, b in img.getdata()) < 60  # no timestamp glyphs (DIM text is ~150; the amber selection wash has low blue)
    L.uih_set_ts(1)
    L.uih_dirty_all_flush()
    buf = ctypes.string_at(L.uih_fb(), W * H * 4)
    img = Image.frombuffer("RGB", (W, H), buf, "raw", "BGRX", 0, 1).crop((100, 380, 290, 2050))
    assert max(b for _r, _g, b in img.getdata()) > 60


def test_o_opens_settings_from_the_boot_page():
    L = lib()
    L.uih_boot_ready()
    L.uih_push_char_key(ord("o"))
    L.uih_step()
    assert L.uih_boot_get(2) == 4


def test_no_countdown_without_a_launch_timer():
    L = lib()
    L.uih_boot_ready()
    L.uih_set_ms(1000)
    L.uih_tick_flush()
    assert L.uih_boot_get(1) == 0  # nothing is armed: the Boot page shows no timer


def test_the_countdown_shows_the_launch_timer():
    L = lib()
    L.uih_boot_ready()
    L.uih_launch_timer(1, 7300, 10000)
    L.uih_set_ms(1000)
    L.uih_tick_flush()
    assert (L.uih_boot_get(0), L.uih_boot_get(1)) == (8, 10)  # whole seconds, rounded up
    L.uih_launch_timer(1, 2000, 10000)
    L.uih_set_ms(1100)
    L.uih_tick_flush()
    assert L.uih_boot_get(0) == 2
    L.uih_launch_timer(1, 0, 10000)  # the launch time came: the poll starts the entry, this file starts nothing
    L.uih_hook_cfg(0)
    L.uih_set_ms(1200)
    L.uih_tick_flush()
    assert L.uih_hook_get() == -1


def test_the_countdown_ends_with_the_launch_timer():
    L = lib()
    L.uih_boot_ready()
    L.uih_launch_timer(1, 7300, 10000)
    L.uih_set_ms(1000)
    L.uih_tick_flush()
    L.uih_launch_timer(0, 0, 0)  # the policy chose the menu
    L.uih_set_ms(1100)
    L.uih_tick_flush()
    assert L.uih_boot_get(1) == 0


def test_space_is_the_menu_key_and_the_countdown_stays_gone():
    L = lib()
    L.uih_boot_ready()
    L.uih_launch_timer(1, 7300, 10000)
    L.uih_set_ms(1000)
    L.uih_tick_flush()
    assert L.uih_boot_get(1) == 10
    L.uih_push_key(K["SPACE"])
    L.uih_step()
    assert L.uih_boot_get(1) == 0 and L.uih_hold_key_seen() == 1
    L.uih_push_char_key(ord("o")); L.uih_step()  # Settings and back: the policy has the key, the timer does not return
    L.uih_push_key(K["ESC"]); L.uih_step()
    L.uih_set_ms(2000)
    L.uih_tick_flush()
    assert L.uih_boot_get(1) == 0


def test_waiting_for_the_host_is_not_a_stall():
    L = lib()
    for cp in (0, 19, 21, 27):
        L.uih_stage_cp(cp)
    L.uih_set_ms(120_000)  # two minutes without a host: legitimate, no failure strip
    L.uih_tick_flush()
    assert L.uih_ui_state(1) == 0


def test_boot_events_carry_over_from_init_to_the_boot_page():
    """What the Init tail showed must still be what 'Latest events' shows on the Boot page: stage milestones are
    DEBUG (hidden by default), so the last visible records are the real checkpoint events."""
    L = lib()
    for cp in (48, 49, 27):
        L.uih_stage_cp(cp)
    visible = [(s, m) for lv, s, m in recent(L, 12) if lv >= 1]
    assert [s for s, _ in visible[-3:]] == ["hpm", "hpm", "usb"], visible[-3:]
    assert "KIS debug channel up" in visible[-1][1] and "power state" in visible[-3:][0][1]
    assert not any(s == "boot" for s, _ in visible)  # milestones are not in the default view


def test_space_before_the_boot_page_is_the_menu_key_too():
    L = lib()
    assert L.uih_hold_key_seen() == 0
    L.uih_push_key(K["SPACE"])  # still on the Init page: the keyboard can come up before the Boot page does
    L.uih_step()
    assert L.uih_hold_key_seen() == 1
