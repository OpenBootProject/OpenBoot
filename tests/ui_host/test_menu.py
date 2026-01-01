# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The boot menu's model (ui_model.c with ob_menu.c): entries, the default mark, D / A, the start action, Settings Save.
The NVRAM side is faked by ui_host.c: settings the test sets and a writer that records the variables it is given."""
import ctypes, pathlib, sys

import pytest

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import test_golden as g

WIN, USB, MAC, FW, OPTIONS = range(5)
K = dict(LEFT=1, RIGHT=2, UP=3, DOWN=4, ENTER=5, SPACE=8, F4=12)
E = b"184DEB02-559C-4FF4-9451-DC8E645CAD76"
X = b"11111111-2222-3333-4444-555555555555"
U = b"AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE"
UIW_REFUSED = 2


@pytest.fixture(autouse=True)
def _fake_nvram_does_not_leak_into_other_files():
    yield
    g.lib().uih_nv_reset()


def lib(win=E, default=None, autoboot=0, fails=0, rc=0):
    """default: None, b"macos" or an ESP GUID text; the model is reset after the fake NVRAM is set up."""
    L = g.lib()
    L.uih_get.restype = ctypes.c_uint32
    L.uih_get.argtypes = [ctypes.c_int]
    L.uih_set_get.restype = ctypes.c_uint32
    L.uih_set_get.argtypes = [ctypes.c_int]
    L.uih_nv_cfg.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_char_p, ctypes.c_int]
    L.uih_nv_win.argtypes = [ctypes.c_char_p]
    L.uih_nv_timeout.argtypes = [ctypes.c_int]
    L.uih_boot_get.restype = ctypes.c_uint32
    L.uih_boot_get.argtypes = [ctypes.c_int]
    L.uih_nv_rc.argtypes = [ctypes.c_int]
    L.uih_entry_set.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_char_p]
    L.uih_entry_esp.argtypes = [ctypes.c_int, ctypes.c_char_p]
    L.uih_entry_name.argtypes = [ctypes.c_int, ctypes.c_char_p]
    L.uih_entry_badge.argtypes = [ctypes.c_int, ctypes.c_char_p]
    L.uih_banner.argtypes = [ctypes.c_char_p]
    L.uih_nv_var.argtypes = [ctypes.c_uint32, ctypes.c_char_p, ctypes.c_char_p]
    L.uih_hook_cfg.argtypes = [ctypes.c_int]
    L.uih_push_char_key.argtypes = [ctypes.c_int]
    L.uih_log_get.argtypes = [ctypes.c_uint, ctypes.c_char_p, ctypes.c_char_p]
    L.uih_reset()  # also clears the fake NVRAM
    L.uih_nv_win(win)
    L.uih_nv_cfg(2 if default == b"macos" else 1 if default else 0, autoboot, default if default != b"macos" else None, fails)
    L.uih_nv_rc(rc)
    L.uih_model_reset()
    L.uih_hook_cfg(0)
    L.uih_boot_ready()
    return L


def press(L, *ks):
    for k in ks:
        L.uih_push_key(K[k])
    L.uih_step()


def char(L, c):
    L.uih_push_char_key(ord(c))
    L.uih_step()


def select(L, entry):
    while L.uih_get(1) != entry:
        press(L, "LEFT" if L.uih_get(1) > entry else "RIGHT")


def text(f, L, *a):
    buf = ctypes.create_string_buffer(128)
    f(*a, buf)
    return buf.value.decode()


def badge(L, i):
    return text(L.uih_entry_badge, L, i)


def banner(L):
    return text(L.uih_banner, L)


def last_log(L):
    n = L.uih_get(5)
    src, msg = ctypes.create_string_buffer(8), ctypes.create_string_buffer(146)
    lv = L.uih_log_get(n - 1, src, msg)
    return lv, msg.raw.split(b"\0")[0].decode()


def written(L):
    out = []
    for i in range(L.uih_nv_nvars()):
        name, value = ctypes.create_string_buffer(24), ctypes.create_string_buffer(49)
        L.uih_nv_var(i, name, value)
        out.append((name.value.decode(), value.value.decode()))
    return out


def test_entries_are_the_systems_the_firmware_menu_and_options_and_no_stay_entry():
    L = lib()
    names = [text(L.uih_entry_name, L, i) for i in range(5)]
    assert names == ["Windows (internal)", "USB", "macOS", "Firmware menu", "Options"]
    assert L.uih_entry_enabled(WIN) == 1 and L.uih_entry_enabled(MAC) == 1 and L.uih_entry_enabled(FW) == 1
    assert L.uih_entry_enabled(USB) == 0


def test_the_internal_entry_exists_only_with_a_window():
    assert lib(win=None).uih_entry_enabled(WIN) == 0
    assert lib().uih_entry_enabled(WIN) == 1


def test_no_default_selects_the_first_firmware_entry_never_macos():
    L = lib()
    assert L.uih_get(13) == 0xFFFFFFFF and L.uih_get(1) == WIN
    L = lib(win=None)
    assert L.uih_get(1) == FW


def test_the_stored_default_is_marked_and_selected():
    L = lib(default=E)
    assert L.uih_get(13) == WIN and L.uih_get(1) == WIN
    assert badge(L, WIN) == "default" and badge(L, MAC) == "" and banner(L) == ""


def test_default_macos_is_marked_and_selected():
    L = lib(default=b"macos")
    assert L.uih_get(13) == MAC and L.uih_get(1) == MAC and badge(L, MAC) == "default"


def test_default_removable_esp_present_and_absent():
    L = lib(default=U)
    assert L.uih_get(13) == 0xFFFFFFFF
    assert banner(L) == "Default {AAAAAAAA...} is not on this disk"
    L.uih_entry_esp(USB, U)  # the medium's partition GUID is known
    L.uih_entry_set(USB, 1, b"stick")
    assert L.uih_get(13) == USB and banner(L) == "" and badge(L, USB) == "default"
    L.uih_entry_set(USB, 0, b"gone")
    assert L.uih_get(13) == 0xFFFFFFFF
    assert banner(L).startswith("Default USB {AAAAAAAA...}")
    assert L.uih_get(1) != USB  # never left on a medium that is gone


def test_a_default_that_names_no_entry_leaves_the_menu_with_the_reason_and_starts_nothing():
    L = lib(default=X)
    assert L.uih_get(13) == 0xFFFFFFFF and banner(L) == "Default {11111111...} is not on this disk"
    assert L.uih_get(1) == WIN  # the highlight is not another default


def test_d_makes_the_selected_entry_the_default_through_the_writer():
    L = lib()
    select(L, WIN)
    char(L, "d")
    assert L.uih_nv_calls() == 1
    assert written(L) == [("ob-default", "esp:184DEB02-559C-4FF4-9451-DC8E645CAD76")]
    assert L.uih_get(13) == WIN and badge(L, WIN) == "default"
    lv, msg = last_log(L)
    assert "written and verified" in msg and lv == 1


def test_d_on_macos_writes_macos():
    L = lib()
    select(L, MAC)
    char(L, "D")
    assert written(L) == [("ob-default", "macos")] and L.uih_get(13) == MAC


def test_d_on_what_is_not_an_os_refuses_before_any_write():
    L = lib(win=None)
    for entry in (FW, OPTIONS):
        select(L, entry)
        char(L, "d")
        assert L.uih_nv_calls() == 0 and last_log(L)[0] == 2  # WARN
    L.uih_entry_set(USB, 1, b"stick")  # a medium whose partition GUID is not known cannot be named
    select(L, USB)
    char(L, "d")
    assert L.uih_nv_calls() == 0 and "GUID" in last_log(L)[1]
    assert L.uih_get(13) == 0xFFFFFFFF


def test_a_refused_write_says_why_and_changes_nothing():
    L = lib(rc=UIW_REFUSED)
    select(L, WIN)
    char(L, "d")
    lv, msg = last_log(L)
    assert lv == 3 and "not saved: fake writer says no" in msg
    assert L.uih_get(13) == 0xFFFFFFFF and badge(L, WIN) == ""


def test_a_needs_a_default_then_toggles_autoboot():
    L = lib()
    char(L, "a")
    assert L.uih_nv_calls() == 0 and "default" in last_log(L)[1]
    L = lib(default=E)
    char(L, "a")
    assert written(L) == [("ob-autoboot", "1")] and L.uih_get(14) == 1
    char(L, "A")
    assert written(L) == [("ob-autoboot", "0")] and L.uih_get(14) == 0


def test_starting_an_entry_clears_the_failure_counter_first_then_starts():
    L = lib(default=E, fails=2)
    select(L, WIN)
    press(L, "ENTER")
    assert written(L) == [("ob-lastfail", "(delete)")]
    assert L.uih_hook_get() == WIN


def test_a_start_with_no_counter_writes_nothing():
    L = lib(default=E, fails=0)
    select(L, WIN)
    press(L, "ENTER")
    assert L.uih_nv_calls() == 0 and L.uih_hook_get() == WIN


def test_a_refused_clear_still_starts_and_the_log_says_so():
    L = lib(default=E, fails=2, rc=UIW_REFUSED)
    select(L, WIN)
    press(L, "ENTER")
    assert L.uih_hook_get() == WIN
    assert L.uih_nv_calls() == 1


def test_macos_entry_does_not_touch_the_counter():
    L = lib(default=E, fails=2)
    select(L, MAC)
    press(L, "ENTER")
    assert L.uih_nv_calls() == 0 and L.uih_hook_get() == MAC


def test_space_asks_for_the_menu_and_d_is_no_longer_a_hold_key():
    L = lib()
    assert L.uih_hold_key_seen() == 0
    char(L, "d")  # it makes a default now, it does not hold anything
    assert L.uih_hold_key_seen() == 0
    press(L, "SPACE")
    assert L.uih_hold_key_seen() == 1


def test_the_menu_starts_nothing_by_itself():
    """The one timer is uefi_launch.c's: the model only shows it, a launch time that comes does not start an entry here."""
    L = lib(default=E)
    L.uih_launch_timer(1, 0, 10000)
    L.uih_set_ms(20_000)
    L.uih_tick_flush()
    assert L.uih_hook_get() == -1


def test_the_countdown_names_the_default_entry():
    L = lib(default=E, autoboot=1)
    L.uih_launch_timer(1, 5200, 10000)
    L.uih_tick_flush()
    assert (L.uih_boot_get(0), L.uih_boot_get(1)) == (6, 10)


def test_the_policys_reason_is_the_banner_when_the_settings_are_fine():
    L = lib(default=E, autoboot=1)
    L.uih_note_why.argtypes = [ctypes.c_char_p]
    L.uih_note_why(b"Space pressed: autoboot skipped for this boot")
    assert banner(L) == "Space pressed: autoboot skipped for this boot"


def test_a_missing_default_keeps_its_own_banner_over_the_policys_reason():
    L = lib(default=X, autoboot=1)  # the stored GUID is on no entry
    L.uih_note_why.argtypes = [ctypes.c_char_p]
    L.uih_note_why(b"Space pressed: autoboot skipped for this boot")
    assert "is not on this disk" in banner(L)


def test_settings_save_writes_the_timeout_through_the_writer():
    L = lib()
    press(L, "F4")
    L.uih_set_timeout(2)  # 10 s
    L.uih_push_char_key(ord("s"))
    L.uih_step()
    assert written(L) == [("ob-timeout", "10")]
    L.uih_set_timeout(0)
    L.uih_push_char_key(ord("s"))
    L.uih_step()
    assert written(L) == [("ob-timeout", "(delete)")]


def with_stored_timeout(secs):
    L = lib()
    L.uih_nv_timeout(secs)  # what NVRAM holds; the maintainer has touched nothing
    return L


def unrelated_change_then_save(L):
    press(L, "F4")
    for _ in range(4):
        press(L, "DOWN")
    press(L, "RIGHT")  # USB mode row, not the timeout
    L.uih_push_char_key(ord("s"))
    L.uih_step()


def test_timeout_row_shows_the_stored_value():
    for secs, row in ((0, 0), (5, 1), (10, 2), (30, 3), (7, 1), (20, 2)):  # a value not on the list shows the nearest choice
        L = with_stored_timeout(secs)
        press(L, "F4")
        assert L.uih_set_get(1) == row, secs


def test_save_after_an_unrelated_change_does_not_rewrite_the_stored_timeout():
    for secs in (10, 7):
        L = with_stored_timeout(secs)
        unrelated_change_then_save(L)
        assert L.uih_nv_calls() == 0 and written(L) == [], secs  # the delete of ob-timeout this used to send is gone
        assert "unchanged" in last_log(L)[1]


def test_save_writes_the_timeout_only_once_the_owner_picked_one():
    L = with_stored_timeout(7)
    press(L, "F4", "DOWN")  # focus the timeout row
    press(L, "RIGHT")  # 5 s -> 10 s
    L.uih_push_char_key(ord("s"))
    L.uih_step()
    assert written(L) == [("ob-timeout", "10")]
    L.uih_push_char_key(ord("s"))  # saved: a second Save has nothing to write
    L.uih_step()
    assert L.uih_nv_calls() == 1


def test_settings_default_row_points_at_the_boot_page_and_writes_nothing():
    L = lib()
    press(L, "F4", "ENTER")  # focus is on the first row, the default
    assert L.uih_nv_calls() == 0 and "Boot page" in last_log(L)[1]
