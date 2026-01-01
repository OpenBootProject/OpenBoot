# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import ctypes, pathlib, subprocess, sys

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import test_golden as g

MACHINE, CPU, SECURE, MEMORY, DISPLAY, USB, INPUT, STORAGE, BUILD = range(9)


def lib():
    L = g.lib()
    L.uih_sys_val.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_char_p]
    L.uih_sys_state.argtypes = [ctypes.c_int, ctypes.c_char_p]
    L.uih_set_cpus.argtypes = [ctypes.c_int, ctypes.c_int]
    L.uih_set_ms.argtypes = [ctypes.c_uint32]
    L.uih_writes.restype = ctypes.c_uint64
    L.uih_flush.restype = ctypes.c_uint32
    L.uih_flush.argtypes = [ctypes.c_uint64]
    L.uih_debug_ready.argtypes = [ctypes.c_char_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint32]
    L.uih_reset()
    L.uih_set_ms(0)
    L.uih_boot_start()
    return L


def test_el2_ready_uses_real_platform_state():
    L = lib()
    L.uih_debug_ready(b"test-el2-build", 18, 18, 2)  # UI_DBG_STARTED
    L.uih_refresh_force()
    assert L.uih_ui_state(2) == 1  # Boot page
    assert all(L.uih_stage_state(i) == 2 for i in range(8))
    assert state(L, SECURE) == "OpenBoot" and val(L, SECURE, 0) == "OpenBoot · EL2"
    assert state(L, CPU) == "18 / 18 online"
    assert val(L, USB, 1) == "KIS 05ac:1881 · lldb"
    assert val(L, BUILD, 4) == "OpenBoot image · EL2"
    L.uih_debug_ready(b"test-el2-build", 1, 18, 3)  # UI_DBG_FAILED
    assert L.uih_stage_state(4) == 2 and L.uih_stage_state(5) == 3  # parked CPUs stay fine, the debug link fails


def val(L, card, row):
    b = ctypes.create_string_buffer(40)
    L.uih_sys_val(card, row, b)
    return b.value.decode()


def state(L, card):
    b = ctypes.create_string_buffer(16)
    L.uih_sys_state(card, b)
    return b.value.decode()


def test_unknown_sources_render_n_a_never_invented_values():
    L = lib()
    L.uih_refresh_force()
    assert val(L, SECURE, 1) == "n/a" and val(L, SECURE, 2) == "n/a"
    assert val(L, SECURE, 3) == "none"  # "Last exception": a real source now (the global exception handler)
    assert val(L, SECURE, 5) == "n/a"  # KC VA slide: no source yet
    assert all(val(L, MEMORY, r) == "n/a" for r in range(5))
    assert val(L, BUILD, 1) == "n/a" and val(L, BUILD, 2) == "n/a"
    assert val(L, DISPLAY, 0) == "n/a"  # no framebuffer reported yet
    assert state(L, DISPLAY) == "n/a"


def test_display_card_is_computed_from_real_geometry_once_reported():
    L = lib()
    L.uih_stage_cp(0)  # FB mapped checkpoint reports the geometry
    L.uih_refresh_force()
    assert val(L, DISPLAY, 0) == "3456 × 2234 · 32 bpp"
    assert val(L, DISPLAY, 1) == "13824 B"
    assert val(L, DISPLAY, 2) == "1885 / 2000"
    assert val(L, DISPLAY, 3) == "Device-nGnRnE (idx 3)"
    assert val(L, DISPLAY, 5) == "≤ 4 ms / loop"
    assert state(L, DISPLAY) == "FB mapped"


def test_cpu_card_is_cpu0_only_until_something_reports_the_others():
    L = lib()
    L.uih_refresh_force()
    assert state(L, CPU) == "CPU0 only"
    L.uih_set_cpus(18, 18)
    L.uih_refresh_force()
    assert state(L, CPU) == "18 / 18 online"


def test_input_card_follows_the_host_proxy():
    L = lib()
    L.uih_refresh_force()
    assert val(L, INPUT, 0) == "waiting" and state(L, INPUT) == "Limited"
    for cp in (0, 19, 21, 27, 57):  # first NOP: the host is talking to us
        L.uih_stage_cp(cp)
    L.uih_refresh_force()
    assert val(L, INPUT, 0) == "active" and val(L, INPUT, 1) == "no driver"
    assert val(L, USB, 5) == "host attached" and state(L, USB) == "Connected"


def test_refresh_dirties_only_changed_cards():
    L = lib()
    L.uih_render(3)  # System page, fully painted, fixture data
    w0 = L.uih_writes()
    L.uih_set_ms(5000)
    L.uih_refresh_force()  # real data replaces the fixture: every card changes once
    while L.uih_flush(10**9):
        pass
    first = L.uih_writes() - w0
    w1 = L.uih_writes()
    L.uih_set_ms(6000)
    L.uih_refresh_force()  # only the uptime row changes: the Build card
    while L.uih_flush(10**9):
        pass
    assert 0 < L.uih_writes() - w1 <= 1100 * 600 and L.uih_writes() - w1 < first // 3


def test_input_card_reports_the_built_in_keyboard_and_trackpad_driver():
    L = lib()
    L.uih_mtp_set.argtypes = [ctypes.c_uint32] * 3
    for cp in (0, 19, 21, 27, 57):
        L.uih_stage_cp(cp)
    L.uih_mtp_set(3, 0, 0)  # driver bring-up in progress (DART)
    L.uih_refresh_force()
    assert val(L, INPUT, 1) == "starting" and val(L, INPUT, 2) == "starting"
    L.uih_mtp_set(6, 2, 0)  # running, keyboard ready, no trackpad reports
    L.uih_refresh_force()
    assert val(L, INPUT, 1) == "ready" and val(L, INPUT, 2) == "no reports (needs firmware)"
    assert state(L, INPUT) == "OK"
    L.uih_mtp_set(6, 2, 40)
    L.uih_refresh_force()
    assert val(L, INPUT, 2) == "active"
    L.uih_mtp_set(7, 0, 0)  # failed
    L.uih_refresh_force()
    assert val(L, INPUT, 1) == "driver failed"


def test_no_proxy_wording():
    srcs = sorted(str(f) for f in (HERE.parents[1] / "openboot" / "src").glob("ui_*.c"))
    r = subprocess.run(["grep", "-niE", "proxy|proxyclient|CDC ACM", *srcs], capture_output=True, text=True)
    assert r.returncode == 1, r.stdout
