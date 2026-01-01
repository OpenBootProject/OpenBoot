# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Device-side MTP logic (openboot/src/ui_mtp_core.c) built for the host: RTKit AP side, DockChannel frames, HID keyboard."""
import ctypes
import pathlib
import struct
import subprocess

import pytest

HERE = pathlib.Path(__file__).resolve().parent
SRC = HERE.parents[1] / "openboot" / "src"
U8, U16, U32, U64 = ctypes.c_uint8, ctypes.c_uint16, ctypes.c_uint32, ctypes.c_uint64


class Msg(ctypes.Structure):
    _fields_ = [("ep", U32), ("msg", U64)]


class Rtkit(ctypes.Structure):
    _fields_ = [("next", U64), ("free16", U32), ("eps", U32), ("started", U32), ("iop_power", U32), ("ap_sent", U32),
                ("booted", U32), ("hello", U32), ("unhandled", U32), ("pool_fail", U32), ("want_ep", U32), ("eps_hi", U32), ("buf_iova", U64 * 9), ("buf_pages", U32 * 9),
                ("crashed", U32), ("crash_msg", U64)]


class Frame(ctypes.Structure):
    _fields_ = [("size", U32), ("seq", U8), ("iface", U8), ("type", U8)]


class Dc(ctypes.Structure):
    _fields_ = [("kbd_init", U32), ("enable_sent", U32), ("kbd_ready", U32), ("prev", U8 * 8), ("reports", U32),
                ("gpio_reqs", U32), ("acks", U32), ("touch_enable_sent", U32), ("touch_ready", U32), ("touch_reports", U32),
                ("touch_new", U32), ("touch_len", U32), ("touch_raw", U8 * 128), ("trace_n", U32), ("trace", U8 * 256), ("desc", U8 * (8 * 512)), ("desc_len", U16 * 8), ("t_mode", ctypes.c_int32), ("t_ax", ctypes.c_int32), ("t_ay", ctypes.c_int32), ("t_remx", ctypes.c_int32), ("t_remy", ctypes.c_int32), ("t_buttons", ctypes.c_int32), ("now_ms", U32), ("t_down_ms", U32), ("t_x0", ctypes.c_int32), ("t_y0", ctypes.c_int32), ("t_moved", ctypes.c_int32), ("t_tap", ctypes.c_int32), ("ev_n", U32), ("ev", U8 * (64 * 16)), ("ifcnt", U32 * 8), ("sig", U32), ("oth_n", U32), ("oth_len", U32), ("oth_raw", U8 * 16)]


class Budget(ctypes.Structure):
    _fields_ = [("n", U32), ("last_ms", U32)]


class Ev(ctypes.Structure):
    _fields_ = [("type", U8), ("key", U8), ("mods", U16), ("dx", ctypes.c_int16), ("dy", ctypes.c_int16),
                ("buttons", U8), ("wheel", ctypes.c_int8)]


@pytest.fixture(scope="module")
def L():
    out = HERE / "build" / "libuimtp.so"
    out.parent.mkdir(exist_ok=True)
    subprocess.run(["clang", "-O1", "-g", "-fPIC", "-DUI_HOST", f"-I{SRC}", f"-I{HERE}", "-Wall", "-ffreestanding", "-fno-builtin",
                    "-fno-jump-tables", "-shared", "-o", str(out), str(SRC / "ui_mtp_core.c")], check=True)
    lib = ctypes.CDLL(str(out))
    lib.mtp_rtkit_init.argtypes = [ctypes.POINTER(Rtkit), U64, U32]
    lib.mtp_rtkit_handle.argtypes = [ctypes.POINTER(Rtkit), U32, U64, ctypes.POINTER(Msg)]
    lib.mtp_rtkit_handle.restype = U32
    lib.mtp_frame_hdr.argtypes = [ctypes.c_char_p, ctypes.POINTER(Frame)]
    lib.mtp_frame_hdr.restype = ctypes.c_int
    lib.mtp_csum.argtypes = [ctypes.c_char_p, U32]
    lib.mtp_csum.restype = U32
    lib.mtp_dc_rx.argtypes = [ctypes.POINTER(Dc), U32, ctypes.c_char_p, U32, ctypes.POINTER(Ev), U32, ctypes.POINTER(U32)]
    lib.mtp_dc_rx.restype = U32
    lib.mtp_build_enable.argtypes = [ctypes.c_char_p, U32, U32]
    lib.mtp_build_enable.restype = U32
    lib.mtp_build_frame.argtypes = [ctypes.c_char_p, U32, U32, U32, ctypes.c_char_p, U32]
    lib.mtp_build_frame.restype = U32
    lib.mtp_budget_take.argtypes = [ctypes.POINTER(Budget), U32, U32, U32]
    lib.mtp_budget_take.restype = ctypes.c_bool
    lib.mtp_asc_notable.argtypes = [U32, U32, U32, U32]
    lib.mtp_asc_notable.restype = ctypes.c_bool
    return lib


def mgmt(typ, data=0):
    return (typ << 52) | data


def host(L, pages=16):
    r = Rtkit()
    L.mtp_rtkit_init(ctypes.byref(r), 0x10000004000, pages)
    return r


def handle(L, r, ep, msg):
    out = (Msg * 8)()
    n = L.mtp_rtkit_handle(ctypes.byref(r), ep, msg, out)
    return [(out[i].ep, out[i].msg) for i in range(n)]


def test_hello_is_acked_with_the_peers_max_version(L):
    r = host(L)
    assert handle(L, r, 0, mgmt(1, (12 << 16) | 11)) == [(0, mgmt(2, (12 << 16) | 12))]


def test_epmap_done_starts_only_openboot_endpoints_in_order_not_tracekit(L):
    r = host(L)
    out = handle(L, r, 0, mgmt(8, (1 << 51) | 0x51F))  # eps 0,1,2,3,4,8,10
    assert out[0] == (0, mgmt(8, 1 << 51))
    assert [m for _e, m in out[1:]] == [mgmt(5, (e << 32) | 2) for e in (3, 1, 2, 4, 8)]


def test_epmap_not_last_asks_for_more(L):
    assert handle(L, host(L), 0, mgmt(8, 0b11)) == [(0, mgmt(8, 1))]


def test_ap_power_on_only_after_iop_power_ack(L):
    r = host(L)
    handle(L, r, 0, mgmt(8, (1 << 51) | 0x1F))
    assert r.ap_sent == 0
    assert handle(L, r, 0, mgmt(7, 0x20)) == [(0, mgmt(0xB, 0x20))]
    assert handle(L, r, 0, mgmt(7, 0x20)) == []  # not twice
    handle(L, r, 0, mgmt(0xB, 0x20))
    assert r.booted == 1


def test_buffer_requests_get_16k_aligned_iovas_and_exhaustion_is_flagged(L):
    r = host(L, 3)
    assert handle(L, r, 1, mgmt(1, 5 << 44)) == [(1, mgmt(1, (5 << 44) | 0x10000004000))]  # 20K -> 2 pages
    assert handle(L, r, 2, mgmt(1, 1 << 44)) == [(2, mgmt(1, (1 << 44) | 0x1000000C000))]
    assert handle(L, r, 4, mgmt(1, 9 << 44)) == [] and r.pool_fail == 1  # needs 3, none left
    assert handle(L, r, 1, mgmt(1, (2 << 44) | 0x10000010000)) == []  # firmware preallocated: nothing to say


def test_a_buffer_the_firmware_names_is_its_own_and_is_not_answered(L):
    r = host(L)
    assert handle(L, r, 1, 0x10210000004000) == [] and r.crashed == 0 and r.next == 0x10000004000  # nothing handed out yet: not a crash either
    assert handle(L, r, 3, (1 << 52) | (2 << 44) | 0x10000050000) == []
    assert handle(L, r, 8, (1 << 56) | (5 << 48) | 0xff8010000014) == []  # an oslog GetBuf that names its buffer (m1n1's oslog.py: the IOP announcing it): nothing sent
    assert r.next == 0x10000004000 and r.free16 == 16


def test_oslog_buffer_uses_its_own_layout(L):
    r = host(L)
    iova = 0x10000004000
    assert handle(L, r, 8, (1 << 56) | (6 << 48)) == [(8, (1 << 56) | (6 << 48) | (iova >> 12))]


def test_syslog_log_and_ioreport_report_are_acked_by_echo(L):
    r = host(L)
    assert handle(L, r, 2, mgmt(5, 7)) == [(2, mgmt(5, 7))]
    assert handle(L, r, 4, mgmt(8)) == [(4, mgmt(8))]
    assert handle(L, r, 4, mgmt(0xC)) == [(4, mgmt(0xC))]
    assert handle(L, r, 2, mgmt(8, (80 << 24) | 16)) == []  # SYSLOG_INIT: no answer


def frame(iface, flags, body, seq=0, typ=0x12):
    msg = struct.pack("<HHI", flags, len(body), 0) + body
    msg += bytes((-len(msg)) % 4)
    hdr = struct.pack("<BBHBBH", 8, typ, len(msg), seq, iface, 0)
    cs = (0xFFFFFFFF - sum(struct.unpack(f"<{(len(hdr) + len(msg)) // 4}I", hdr + msg))) & 0xFFFFFFFF
    return hdr, msg, cs


def test_frame_header_and_checksum_match_the_python_host(L):
    hdr, msg, cs = frame(2, 0, bytes([1, 0, 0, 4, 0, 0, 0, 0, 0, 0]), seq=7)
    f = Frame()
    assert L.mtp_frame_hdr(hdr, ctypes.byref(f)) == 0
    assert (f.iface, f.seq, f.size) == (2, 7, len(msg))
    assert L.mtp_csum(hdr + msg, len(hdr) + len(msg)) == cs
    assert L.mtp_frame_hdr(bytes([9]) + hdr[1:], ctypes.byref(f)) == -1  # desync
    big = struct.pack("<BBHBBH", 8, 0x12, 60000, 0, 0, 0)
    assert L.mtp_frame_hdr(big, ctypes.byref(f)) == -2 and f.size == 60000  # too large to buffer: caller skips it


def rx(L, d, iface, flags, body):
    _h, msg, _c = frame(iface, flags, body)
    evs = (Ev * 8)()
    n, act = U32(0), U32(0)
    act = L.mtp_dc_rx(ctypes.byref(d), iface, msg, len(msg), evs, 8, ctypes.byref(n))
    return act, [(evs[i].key, evs[i].mods) for i in range(n.value)]


def kbd(mods, *keys):
    return bytes([1, mods, 0]) + bytes(keys) + bytes(6 - len(keys)) + bytes([0])


def test_keyboard_initmsg_requests_enable_once_then_ready(L):
    d = Dc()
    init = bytes([0xF0, 0, 0, 2]) + b"keyboard".ljust(16, b"\0") + struct.pack("<H", 0)
    assert rx(L, d, 0, 0, init)[0] == 1  # MTP_ACT_ENABLE_KBD
    assert rx(L, d, 0, 0, init)[0] == 0  # only once
    other = bytes([0xF0, 0, 0, 3]) + b"stm".ljust(16, b"\0") + struct.pack("<H", 0)
    assert rx(L, d, 0, 0, other)[0] == 0
    rx(L, d, 0, 0, bytes([0xF1, 2, 0, 0]))
    assert d.kbd_ready == 1


def test_keyboard_reports_become_ui_events_edge_triggered(L):
    d = Dc()
    CHAR, ENTER, LEFT = 16, 5, 1
    assert rx(L, d, 2, 0, kbd(0, 0x04))[1] == [(CHAR, ord("a"))]
    assert rx(L, d, 2, 0, kbd(0, 0x04))[1] == []  # held
    assert rx(L, d, 2, 0, kbd(0, 0x04, 0x05))[1] == [(CHAR, ord("b"))]
    assert rx(L, d, 2, 0, kbd(0))[1] == []
    assert rx(L, d, 2, 0, kbd(0x02, 0x04))[1] == [(CHAR, ord("A"))]
    assert rx(L, d, 2, 0, kbd(0x20, 0x1E))[1] == [(CHAR, ord("!"))]
    assert rx(L, d, 2, 0, kbd(0))[1] == []
    assert rx(L, d, 2, 0, kbd(0, 0x28, 0x50))[1] == [(ENTER, 0), (LEFT, 0)]
    assert rx(L, d, 2, 0, kbd(0, 0x68))[1] == []  # F13 unmapped


def test_gpio_requests_and_acks_are_counted_not_acted_on(L):
    d = Dc()
    assert rx(L, d, 0, 0, bytes([0xA0, 2, 1, 0, 0, 0, 0, 0]))[0] == 0 and d.gpio_reqs == 1
    rx(L, d, 0, 0x80, bytes([0xB4]))
    assert d.acks == 1


def test_enable_frame_equals_the_python_host_frame(L):
    buf = ctypes.create_string_buffer(32)
    n = L.mtp_build_enable(buf, 5, 2)
    hdr, msg, cs = frame(0, 0x80, bytes([0xB4, 2]), seq=5, typ=0x11)
    assert buf.raw[:n] == hdr + msg + struct.pack("<I", cs)


def test_multitouch_initmsg_requests_enable_once_and_reports_are_captured_raw(L):
    d = Dc()
    init = bytes([0xF0, 0, 0, 1]) + b"multi-touch".ljust(16, b"\0") + struct.pack("<H", 0)
    assert rx(L, d, 0, 0, init)[0] == 2  # MTP_ACT_ENABLE_TOUCH
    assert rx(L, d, 0, 0, init)[0] == 0
    rx(L, d, 0, 0, bytes([0xF1, 1, 0, 0]))
    assert d.touch_ready == 1
    rep = bytes([0x75]) + bytes(range(1, 100))
    assert rx(L, d, 1, 0, rep)[1] == []
    assert (d.touch_reports, d.touch_new, d.touch_len) == (1, 1, 100)
    assert bytes(d.touch_raw[:3]) == bytes([0x75, 1, 2]) and len(d.touch_raw) == 128


def test_build_enable_for_touch_device(L):
    buf = ctypes.create_string_buffer(32)
    n = L.mtp_build_enable(buf, 6, 1)
    hdr, msg, cs = frame(0, 0x80, bytes([0xB4, 1]), seq=6, typ=0x11)
    assert buf.raw[:n] == hdr + msg + struct.pack("<I", cs)


def test_hello_version_is_clamped_to_12_and_the_range_must_contain_it(L):
    r = host(L)
    assert handle(L, r, 0, mgmt(1, (13 << 16) | 11)) == [(0, mgmt(2, (12 << 16) | 12))]
    r = host(L)
    assert handle(L, r, 0, mgmt(1, (14 << 16) | 13)) == [] and r.unhandled == 1  # min above what we speak
    r = host(L)
    assert handle(L, r, 0, mgmt(1, (11 << 16) | 9)) == [] and r.unhandled == 1  # max below 12 (macOS _handleHello)


def test_hello_of_the_m5_and_the_boundaries_of_the_version_range(L):
    r = host(L)
    assert handle(L, r, 0, 0x100000000C000C) == [(0, mgmt(2, (12 << 16) | 12))]  # what the M5 sends: min = max = 12
    assert r.hello == 1
    r = host(L)
    assert handle(L, r, 0, mgmt(1, (12 << 16) | 10)) == [(0, mgmt(2, (12 << 16) | 12))]  # max == 12 is in range
    r = host(L)
    assert handle(L, r, 0, mgmt(1, (11 << 16) | 11)) == [] and r.unhandled == 1 and r.hello == 0  # max 11 < 12


def test_log_budget_gives_a_burst_then_one_line_per_period(L):
    b = Budget()
    assert [L.mtp_budget_take(ctypes.byref(b), 1000 + i, 3, 60000) for i in range(5)] == [True, True, True, False, False]
    assert not L.mtp_budget_take(ctypes.byref(b), 1000 + 59999, 3, 60000)  # a period after the last burst line, less 1 ms
    assert L.mtp_budget_take(ctypes.byref(b), 1002 + 60000, 3, 60000)
    assert not L.mtp_budget_take(ctypes.byref(b), 1002 + 60000 + 1, 3, 60000)
    assert L.mtp_budget_take(ctypes.byref(b), 1002 + 120000, 3, 60000)


def test_log_budget_survives_the_millisecond_counter_wrapping(L):
    b = Budget()
    assert L.mtp_budget_take(ctypes.byref(b), 0xFFFFFFF0, 1, 100)
    assert not L.mtp_budget_take(ctypes.byref(b), 0xFFFFFFF0 + 99, 1, 100)
    assert L.mtp_budget_take(ctypes.byref(b), (0xFFFFFFF0 + 100) & 0xFFFFFFFF, 1, 100)


def test_asc_state_is_news_only_for_a_control_change_or_an_odd_status(L):
    n = L.mtp_asc_notable
    for a in (0x4C, 0x4D, 0x6C, 0x6D, 0x48):  # the running IOP toggles these by itself
        for b in (0x4C, 0x4D, 0x6C, 0x6D, 0x48):
            assert not n(0x10, a, 0x10, b)
    assert not n(0x10, 0x6C, 0x10, 0x68)  # 0x68 also shows up while running (pass log, E5)
    assert n(0x10, 0x4C, 0x0, 0x4C)  # CPU_CONTROL changed
    assert n(0x10, 0x4C, 0x10, 0x6A)  # status left the normal set (iBoot's halted value)
    assert not n(0x10, 0x6A, 0x10, 0x6A)  # the same odd value is not repeated
    assert n(0x10, 0x6A, 0x10, 0x00)  # a different odd value is


def test_build_frame_matches_python_host_for_any_iface_flags_and_body(L):
    for iface, flags, body in ((0, 0x80, bytes([0x95, 2, 0, 1]) + bytes(12)), (1, 0x40, bytes([0x40, 1, 1, 2])), (0, 0x80, b"\x01")):
        buf = ctypes.create_string_buffer(96)
        n = L.mtp_build_frame(buf, 9, iface, flags, body, len(body))
        hdr, msg, cs = frame(iface, flags, body, seq=9, typ=0x11)
        assert buf.raw[:n] == hdr + msg + struct.pack("<I", cs)


def test_trace_keeps_non_keyboard_frames_and_skips_key_reports(L):
    d = Dc()
    rx(L, d, 2, 0, kbd(0, 0x04))
    assert d.trace_n == 0  # key reports would flood the ring
    rx(L, d, 0, 0, bytes([0xA0, 2, 1, 0, 0, 0, 0, 0]))
    rx(L, d, 1, 0, bytes([0x75]) + bytes(40))
    assert d.trace_n == 2
    e0, e1 = bytes(d.trace[0:32]), bytes(d.trace[32:64])
    assert e0[:3] == bytes([0, 0, 8]) and e0[4] == 0xA0 and e0[5] == 2
    assert e1[:3] == bytes([1, 0, 41]) and e1[4] == 0x75


def test_buffer_table_remembers_where_each_endpoint_got_its_buffer(L):
    r = host(L)
    handle(L, r, 1, mgmt(1, 5 << 44))  # crashlog, 2 pages
    handle(L, r, 2, mgmt(1, 1 << 44))  # syslog, 1 page
    handle(L, r, 8, (1 << 56) | (6 << 48))  # oslog
    assert (r.buf_iova[1], r.buf_pages[1]) == (0x10000004000, 2)
    assert (r.buf_iova[2], r.buf_pages[2]) == (0x1000000C000, 1)
    assert (r.buf_iova[8], r.buf_pages[8]) == (0x10000010000, 2)
    assert r.buf_iova[4] == 0


def test_initmsg_descriptors_are_kept_whole_per_device(L):
    d = Dc()
    body = bytes([0xF0, 0, 0, 1]) + b"multi-touch".ljust(16, b"\0") + struct.pack("<H", 0) + bytes(range(200))
    rx(L, d, 0, 0, body)
    assert d.desc_len[1] == len(body)
    assert bytes(d.desc[512:512 + len(body)]) == body
    assert d.desc_len[2] == 0


def test_trace_entry_keeps_the_return_code_of_acks(L):
    d = Dc()
    body = bytes([0x95])
    msg = struct.pack("<HHI", 0x80, len(body), 0xE00002BC) + body + bytes(3)
    evs = (Ev * 2)()
    n = U32(0)
    L.mtp_dc_rx(ctypes.byref(d), 0, msg, len(msg), evs, 2, ctypes.byref(n))
    e = bytes(d.trace[0:32])
    assert e[:3] == bytes([0, 0x80, 1]) and e[4] == 0x95
    assert struct.unpack("<I", e[28:32])[0] == 0xE00002BC


def test_extra_endpoint_from_the_upper_epmap_group_is_started(L):
    # SMC: system endpoints in group 0, the SMC endpoint 0x20 in group 1 (bit 0 of the second EPMAP message)
    r = host(L)
    L.mtp_rtkit_want_ep.argtypes = [ctypes.POINTER(Rtkit), U32]
    L.mtp_rtkit_want_ep(ctypes.byref(r), 0x20)
    assert handle(L, r, 0, mgmt(8, 0b10111)) == [(0, mgmt(8, 1))]  # eps 0,1,2,4; not last
    out = handle(L, r, 0, mgmt(8, (1 << 51) | (1 << 32) | 1))  # base 1, ep 0x20, last
    assert out[0] == (0, mgmt(8, (1 << 51) | (1 << 32)))
    assert [m for _e, m in out[1:]] == [mgmt(5, (e << 32) | 2) for e in (1, 2, 4, 0x20)]


def test_smc_messages_match_openboot_smc_c(L):
    L.smc_msg_initialize.restype = U64
    L.smc_msg_initialize.argtypes = [U32]
    L.smc_msg_write_key.restype = U64
    L.smc_msg_write_key.argtypes = [U32, U32, U32]
    L.smc_msg_key_info.restype = U64
    L.smc_msg_key_info.argtypes = [U32, U32]
    assert L.smc_msg_initialize(0) == 0x17
    assert L.smc_msg_write_key(3, 0x7063494F, 8) == 0x11 | (3 << 12) | (8 << 16) | (0x7063494F << 32)
    assert L.smc_msg_key_info(2, 0x7063494F) == 0x13 | (2 << 12) | (0x7063494F << 32)
    L.smc_result.argtypes = [U64, ctypes.POINTER(U32), ctypes.POINTER(U32), ctypes.POINTER(U32)]
    L.smc_result.restype = U32
    rid, size, val = U32(), U32(), U32()
    res = L.smc_result((0xDEAD << 32) | (8 << 16) | (5 << 12) | 0x00, ctypes.byref(rid), ctypes.byref(size), ctypes.byref(val))
    assert (res, rid.value, size.value, val.value) == (0, 5, 8, 0xDEAD)


def touch_report(fingers, click=0, pressure=10):
    """fingers: [(x, y, major)] -> 38 + 30 n byte multi-touch report (Asahi layout, report id 0x75)."""
    b = bytearray(38 + 30 * len(fingers))
    b[0] = 0x75
    b[22] = len(fingers)
    b[23] = click
    for i, (x, y, maj) in enumerate(fingers):
        struct.pack_into("<BBHhhhhHHhHHHHHH", b, 38 + 30 * i, i + 1, 4, 0, x, y, 0, 0, 0, 0, 0, maj, 0, 0, 0, pressure, 0)
    return bytes(b)


def feed(L, d, rep):
    evs = (Ev * 8)()
    n = U32(0)
    L.mtp_dc_rx(ctypes.byref(d), 1, struct.pack("<HHI", 0, len(rep), 0) + rep, 8 + len(rep), evs, 8, ctypes.byref(n))
    return [(evs[i].type, evs[i].dx, evs[i].dy, evs[i].buttons) for i in range(n.value)]


def test_click_is_header_byte_23_bit_0_edge_triggered(L):
    d = Dc()
    assert feed(L, d, touch_report([(500, 500, 300)], click=0)) == []
    assert feed(L, d, touch_report([(500, 500, 300)], click=1)) == [(2, 0, 0, 1)]  # press
    assert feed(L, d, touch_report([(500, 500, 300)], click=1)) == []  # held, no repeat
    assert feed(L, d, touch_report([(500, 500, 300)], click=0)) == [(2, 0, 0, 0)]  # release
    assert d.oth_n == 0


def test_pressing_does_not_jump_the_pointer_and_dragging_with_the_button_down_works(L):
    d = Dc()
    feed(L, d, touch_report([(500, 500, 300)], click=0))
    assert feed(L, d, touch_report([(900, 700, 300)], click=1)) == [(2, 0, 0, 1)]  # the centre shifts while pressing: no motion
    ev = feed(L, d, touch_report([(1300, 700, 300)], click=1))
    assert len(ev) == 1 and ev[0][0] == 2 and ev[0][3] == 1 and ev[0][1] > 0  # a drag with the button held
    assert feed(L, d, touch_report([])) == [(2, 0, 0, 0)]  # all fingers gone: released


def test_an_ep1_buffer_message_after_the_crashlog_buffer_was_handed_out_is_the_crash_report(L):
    # hardware run sl-c24: the IOP asked for its crash-log buffer (0x10500000000000, 5 pages), got 0x10000004000, and 0.2 s later sent ep1 0x10210000004000: type 1, SIZE 2 pages, DVA 0x10000004000.
    # m1n1's rtkit_recv treats a second crash-log buffer message as `rtkit_crashed` (crash.py CrashLogMessage): it is the IOP saying it crashed, the log lies in our buffer. Not echoed.
    r = host(L)
    assert handle(L, r, 1, 0x10500000000000) == [(1, 0x10510000004000)] and r.buf_iova[1] == 0x10000004000 and r.crashed == 0
    assert handle(L, r, 1, 0x10210000004000) == [] and r.crashed == 1 and r.crash_msg == 0x10210000004000


def test_another_endpoints_second_buffer_message_is_not_a_crash(L):
    r = host(L)
    assert handle(L, r, 2, 0x10500000000000) == [(2, 0x10510000004000)]
    assert handle(L, r, 2, 0x10210000004000) == [] and r.crashed == 0
