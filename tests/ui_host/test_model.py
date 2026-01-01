# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import ctypes, pathlib, subprocess

HERE = pathlib.Path(__file__).resolve().parent
UIP = dict(INIT=0, BOOT=1, LOGS=2, SYSTEM=3, SETTINGS=4)
K = dict(LEFT=1, RIGHT=2, UP=3, DOWN=4, ENTER=5, ESC=6, TAB=7, SPACE=8, F1=9, F2=10, F3=11, F4=12, PGUP=13, PGDN=14,
         END=15)
WIN, USB, MAC, FW, OPTIONS = 0, 1, 2, 3, 4
G = dict(page=0, sel=1, timeout=2, ptr_x=3, ptr_y=4, log_count=5, log_dropped=6, visible=7, pending=8, dirty_sel=9,
         dirty_log=10, win_enabled=11, prev_page=12)


def lib():
    subprocess.run(["make", "-C", str(HERE), "-s"], check=True)
    L = ctypes.CDLL(str(HERE / "build" / "libuihost.so"))
    L.uih_get.restype = ctypes.c_uint32
    L.uih_get.argtypes = [ctypes.c_int]
    L.uih_log.argtypes = [ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p]
    L.uih_log_get.argtypes = [ctypes.c_uint, ctypes.c_char_p, ctypes.c_char_p]
    L.uih_status_text.argtypes = [ctypes.c_int, ctypes.c_char_p]
    L.uih_status_set.argtypes = [ctypes.c_uint32, ctypes.c_int, ctypes.c_int]
    L.uih_model_reset()
    return L


def get(L, name):
    v = L.uih_get(G[name])
    return v - (1 << 32) if name.startswith("ptr") and v >= 1 << 31 else v


def press(L, *keys):
    for k in keys:
        L.uih_push_key(K[k])
    L.uih_step()


def log_get(L, i):
    src, msg = ctypes.create_string_buffer(8), ctypes.create_string_buffer(146)
    lv = L.uih_log_get(i, src, msg)
    return lv, src.value.decode(), msg.raw.split(b"\0")[0]


def test_default_selection_is_the_firmware_menu_without_a_window_and_no_autoboot():
    L = lib()
    L.uih_boot_ready()
    assert get(L, "page") == UIP["BOOT"] and get(L, "sel") == FW and get(L, "timeout") == 0
    assert get(L, "win_enabled") == 0


def test_arrow_keys_skip_disabled_entries():
    L = lib()
    L.uih_boot_ready()
    press(L, "LEFT")
    assert get(L, "sel") == MAC
    press(L, "LEFT")
    assert get(L, "sel") == MAC  # Windows and USB are disabled: no move
    press(L, "RIGHT")
    assert get(L, "sel") == FW
    press(L, "RIGHT")
    assert get(L, "sel") == OPTIONS
    press(L, "RIGHT")
    assert get(L, "sel") == OPTIONS  # no wrap past the end
    assert get(L, "dirty_sel") >= 3


def test_f_keys_switch_pages_and_esc_returns():
    L = lib()
    L.uih_boot_ready()
    press(L, "F2")
    assert get(L, "page") == UIP["LOGS"]
    press(L, "ESC")
    assert get(L, "page") == UIP["BOOT"]
    press(L, "F3")
    assert get(L, "page") == UIP["SYSTEM"]
    press(L, "F4")
    assert get(L, "page") == UIP["SETTINGS"]
    press(L, "F1")
    assert get(L, "page") == UIP["BOOT"]
    press(L, "TAB")
    assert get(L, "page") == UIP["LOGS"]


def test_tab_from_init_opens_logs_and_esc_goes_back_to_init():
    L = lib()
    assert get(L, "page") == UIP["INIT"]
    press(L, "TAB")
    assert get(L, "page") == UIP["LOGS"]
    press(L, "ESC")
    assert get(L, "page") == UIP["INIT"]


def test_enter_on_an_entry_nothing_takes_over_logs_it():
    L = lib()
    L.uih_boot_ready()
    press(L, "LEFT", "ENTER")  # macOS: this harness has no launcher behind the hook
    n = get(L, "log_count")
    lv, src, msg = log_get(L, n - 1)
    assert lv == 2 and b"cannot be started here" in msg  # WARN
    assert get(L, "page") == UIP["BOOT"]


def test_enter_on_options_opens_settings():
    L = lib()
    L.uih_boot_ready()
    press(L, "RIGHT", "ENTER")  # Firmware menu -> Options
    assert get(L, "page") == UIP["SETTINGS"]


def test_log_ring_overwrites_oldest_and_counts_dropped():
    L = lib()
    for i in range(5000):
        L.uih_log(1, b"t", f"line {i}".encode())
    cap = get(L, "log_count")
    assert cap == 400 and get(L, "log_dropped") == 5000 - cap
    assert log_get(L, cap - 1)[2] == b"line 4999"
    assert log_get(L, 0)[2] == f"line {5000 - cap}".encode()


def test_log_sanitises_and_truncates():
    L = lib()
    L.uih_log(1, b"t", b"a\x07b\nc")
    assert log_get(L, 0)[2] == b"a?b?c"
    L.uih_log(1, b"t", b"\xff\xfe")
    assert log_get(L, 1)[2] == b"??"
    L.uih_log(1, b"t", "café · ok".encode())
    assert log_get(L, 2)[2] == "café · ok".encode()  # valid UTF-8 kept
    L.uih_log(1, b"t", b"a" * 300)
    m = log_get(L, 3)[2]
    assert len(m) <= 145 and m.endswith("…".encode())
    L.uih_log(1, b"t", ("·" * 100).encode())  # multibyte cut must not split a character
    m = log_get(L, 4)[2]
    m.decode("utf-8")
    assert m.endswith("…".encode())
    L.uih_log(1, b"averyverylongsource", b"x")
    assert log_get(L, 5)[1] == "averyve"  # 7 chars + NUL


def test_event_queue_drops_oldest_when_full():
    L = lib()
    for _ in range(64):
        assert L.uih_push_key(K["LEFT"]) == 0
    assert L.uih_push_key(K["RIGHT"]) == 1
    assert get(L, "pending") == 64


def test_pointer_clamped_to_panel():
    L = lib()
    L.uih_push_ptr(32000, 32000, 0)
    L.uih_push_ptr(32000, 32000, 0)
    L.uih_step()
    assert (get(L, "ptr_x"), get(L, "ptr_y")) == (3455, 2233)
    for _ in range(4):
        L.uih_push_ptr(-32000, -32000, 1)
    L.uih_step()
    assert (get(L, "ptr_x"), get(L, "ptr_y")) == (0, 0)


def test_level_filter_hides_debug_by_default():
    L = lib()
    L.uih_log(0, b"t", b"dbg")
    L.uih_log(1, b"t", b"info")
    L.uih_log(3, b"t", b"err")
    assert get(L, "log_count") == 3 and get(L, "visible") == 2


def test_status_n_a_when_invalid():
    L = lib()
    out = ctypes.create_string_buffer(64)
    for f in range(5):
        L.uih_status_text(f, out)
        assert out.value == b"n/a"
    L.uih_status_set(1 << 1, 18, 18)
    L.uih_status_text(1, out)
    assert out.value == b"18 / 18"
    L.uih_status_text(0, out)
    assert out.value == b"n/a"
