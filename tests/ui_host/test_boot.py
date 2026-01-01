# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import ctypes, pathlib, subprocess

HERE = pathlib.Path(__file__).resolve().parent


def lib():
    subprocess.run(["make", "-C", str(HERE), "-s"], check=True)
    L = ctypes.CDLL(str(HERE / "build" / "libuigolden.so"))
    L.uih_ui_state.restype = ctypes.c_uint32
    L.uih_ui_state.argtypes = [ctypes.c_int]
    L.uih_set_ms.argtypes = [ctypes.c_uint32]
    L.uih_sys_state.argtypes = [ctypes.c_int, ctypes.c_char_p]
    return L


def test_selftest_ok_on_real_atlas_and_detects_corruption():
    L = lib()
    assert L.uih_selftest_real() == 0
    assert L.uih_selftest_corrupt() != 0


def test_boot_start_paints_init_and_sets_ui_ok():
    L = lib()
    L.uih_reset()
    L.uih_set_ms(0)
    L.uih_boot_start()
    assert L.uih_ui_state(0) == 1 and L.uih_ui_state(1) == 0
    assert L.uih_ui_state(2) == 0  # Init page
    assert L.uih_writes() > 3456 * 2234 // 2  # the first paint covers the screen


def test_stage_progress_never_raises_the_fallback():
    L = lib()
    L.uih_reset()
    L.uih_set_ms(0)
    L.uih_boot_start()
    L.uih_set_ms(2500)
    L.uih_stage_cp(2)  # old checkpoint 2 = PMGR common mapped -> Power domains running
    L.uih_set_ms(4000)
    L.uih_tick()
    assert L.uih_ui_state(1) == 0


def test_checkpoint_mapping_marks_stages():
    L = lib()
    L.uih_reset()
    L.uih_set_ms(0)
    L.uih_boot_start()
    for cp in (0, 2, 3, 19, 7, 20, 21, 48):
        L.uih_stage_cp(cp)
    assert L.uih_stage_state(0) == 2 and L.uih_stage_state(1) == 2  # SPTM + FB
    assert L.uih_stage_state(3) == 2  # power domains done at checkpoint 19
    assert L.uih_stage_state(4) == 2  # DART done at checkpoint 21
    assert L.uih_stage_state(5) == 1  # USB link running after HPM power-up
    L.uih_stage_cp(38)  # DWC3 init failed
    assert L.uih_stage_state(5) == 3


def test_boot_page_opens_when_the_usb_port_is_listening_without_any_host():
    L = lib()
    for cp in (0, 19, 21, 48, 49):
        L.uih_stage_cp(cp)
    assert L.uih_ui_state(2) == 0  # still initialising: the link is not listening yet
    L.uih_stage_cp(27)  # debug channel up: the hardware is ready
    assert L.uih_ui_state(2) == 1  # Boot page, no host needed
    assert all(L.uih_stage_state(i) == 2 for i in range(8))


def test_host_contact_only_changes_the_usb_status():
    L = lib()
    for cp in (0, 19, 21, 27):
        L.uih_stage_cp(cp)
    assert L.uih_ui_state(2) == 1  # already on Boot
    import ctypes
    out = ctypes.create_string_buffer(16)
    L.uih_refresh_force()
    L.uih_sys_state(5, out)
    assert out.value == b"Waiting"
    L.uih_contact()  # any valid host request, e.g. REQ_PROXY or MEMREAD
    L.uih_refresh_force()
    L.uih_sys_state(5, out)
    assert out.value == b"Connected"
    assert L.uih_ui_state(2) == 1  # the page does not change
    L.uih_contact()  # idempotent


def test_debug_ready_reaches_boot_page():
    L = lib()
    L.uih_debug_ready.argtypes = [ctypes.c_char_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint32]
    L.uih_reset()
    L.uih_set_ms(0)
    L.uih_boot_start()
    assert L.uih_ui_state(2) == 0  # Init page
    L.uih_debug_ready(b"t", 1, 18, 2)  # UI_DBG_STARTED, one of 18 cores up
    assert L.uih_ui_state(2) == 1  # Boot page


def test_raw_heartbeat_and_input_survive_stalled_timer_and_mtp_failure():
    L = lib()
    L.uih_heartbeat.restype = ctypes.c_uint32
    L.uih_debug_ready.argtypes = [ctypes.c_char_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint32]
    L.uih_mtp_set.argtypes = [ctypes.c_uint32] * 3
    L.uih_writes.restype = ctypes.c_uint64
    L.uih_debug_ready(b"heartbeat-test", 18, 18, 2)
    L.uih_set_ms(1000)  # deliberately frozen hardware clock
    L.uih_mtp_set(7, 0, 0)  # D_FAIL: degraded input must not disable the UI loop
    first = L.uih_heartbeat()
    writes = L.uih_writes()
    selected = L.uih_get(1)
    for _ in range(16):
        L.uih_tick()
    assert L.uih_heartbeat() - first == 16
    assert L.uih_writes() > writes  # heartbeat repaint happens even though ui_clock_ms() is unchanged
    L.uih_push_key(1)
    L.uih_step()
    assert L.uih_get(1) != selected
    L.uih_flush.argtypes = [ctypes.c_uint64]
    L.uih_flush.restype = ctypes.c_uint32
    L.uih_freeze_ticks(1)  # ui_flush must also have a non-timer escape bound
    L.uih_dirty_all()
    assert L.uih_flush(4000) > 0
    L.uih_freeze_ticks(0)


def test_parked_secondaries_are_the_normal_cpu_stage():
    # OpenBoot runs on the boot core and the debug core; the other cores stay parked until an OS starts them
    # through PSCI, as m1n1 does. 2 of 18 online is the expected state, not an error.
    L = lib()
    L.uih_reset()
    L.uih_set_ms(0)
    L.uih_boot_start()
    L.uih_debug_ready(b"t", 2, 18, 2)  # UI_DBG_STARTED
    assert L.uih_stage_state(4) == 2
    L.uih_debug_ready(b"t", 0, 0, 2)  # no CPU list at all
    assert L.uih_stage_state(4) == 3
