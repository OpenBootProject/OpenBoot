# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The Apple-entries accept page of the boot menu (ui_model.c with ob_menu_accept_page and ob_menu_accept_vars): the page lines after a refused internal launch, the
C key that stores ob-apple-accept through the one writer. The accept state and the writer are faked by ui_host.c."""
import ctypes, pathlib, subprocess

import pytest

HERE = pathlib.Path(__file__).resolve().parent
OFFER, ACCEPTED = 1, 2
UIW_REFUSED = 2


def lib():
    subprocess.run(["make", "-C", str(HERE), "-s"], check=True)
    L = ctypes.CDLL(str(HERE / "build" / "libuigolden.so"))
    L.uih_get.restype = ctypes.c_uint32
    L.uih_get.argtypes = [ctypes.c_int]
    L.uih_log_get.argtypes = [ctypes.c_uint, ctypes.c_char_p, ctypes.c_char_p]
    L.uih_nv_win.argtypes = [ctypes.c_char_p]
    L.uih_nv_cfg.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_char_p, ctypes.c_int]
    L.uih_nv_rc.argtypes = [ctypes.c_int]
    L.uih_nv_var.argtypes = [ctypes.c_uint32, ctypes.c_char_p, ctypes.c_char_p]
    L.uih_push_char_key.argtypes = [ctypes.c_int]
    L.uih_hook_cfg.argtypes = [ctypes.c_int]
    L.uih_acc_set.argtypes = [ctypes.c_int]
    L.uih_acc_val.argtypes = [ctypes.c_char_p]
    L.uih_reset()
    L.uih_nv_win(b"184DEB02-559C-4FF4-9451-DC8E645CAD76")
    L.uih_nv_cfg(0, 0, None, 0)
    L.uih_model_reset()
    L.uih_hook_cfg(0)
    L.uih_boot_ready()
    return L


@pytest.fixture(autouse=True)
def _reset_fake_nvram():
    yield
    L = ctypes.CDLL(str(HERE / "build" / "libuigolden.so"))
    L.uih_nv_reset()


def char(L, c):
    L.uih_push_char_key(ord(c))
    L.uih_step()


def logs(L):
    out = []
    for i in range(L.uih_get(5)):
        src, msg = ctypes.create_string_buffer(8), ctypes.create_string_buffer(146)
        L.uih_log_get(i, src, msg)
        out.append((src.value.decode(), msg.raw.split(b"\0")[0].decode()))
    return out


def written(L):
    out = []
    for i in range(L.uih_nv_nvars()):
        name, value = ctypes.create_string_buffer(24), ctypes.create_string_buffer(49)
        L.uih_nv_var(i, name, value)
        out.append(name.value.decode())
    return out


def test_a_refused_internal_launch_shows_the_apple_entries_page_when_an_accept_is_on_offer():
    L = lib()
    L.uih_acc_set(OFFER)
    L.uih_show_accept()
    lines = [m for s, m in logs(L) if s == "apple"]
    assert lines[0] == "Apple entries changed"
    assert any(m == "~ Apple entry 2 last LBA 0x0000000000000023 -> 0x0000000000000013" for m in lines)
    assert any("press C" in m for m in lines)
    assert L.uih_nv_calls() == 0  # showing writes nothing


@pytest.mark.parametrize("state", [-1, 0, ACCEPTED, 3])
def test_no_page_without_an_offer(state):
    L = lib()
    L.uih_acc_set(state)
    L.uih_show_accept()
    assert [m for s, m in logs(L) if s == "apple"] == []


def test_c_stores_the_accept_value_bound_to_install_and_live_set():
    L = lib()
    L.uih_acc_set(OFFER)
    char(L, "c")
    assert L.uih_nv_calls() == 1 and written(L) == ["ob-apple-accept"]
    val = ctypes.create_string_buffer(120)
    L.uih_acc_val(val)
    want = b"OBACC1" + bytes(range(0x10, 0x20)) + bytes(range(0x80, 0xA0))
    assert val.value.decode() == want.hex().upper()
    assert "written and verified" in [m for s, m in logs(L) if s == "nvram"][-1]


@pytest.mark.parametrize("state", [-1, 0, ACCEPTED, 3])
def test_c_writes_nothing_without_an_offer(state):
    L = lib()
    L.uih_acc_set(state)
    char(L, "C")
    assert L.uih_nv_calls() == 0
    assert any(s == "apple" for s, m in logs(L))


def test_c_failed_write_is_reported_and_not_claimed_as_accepted():
    L = lib()
    L.uih_acc_set(OFFER)
    L.uih_nv_rc(UIW_REFUSED)
    char(L, "c")
    assert L.uih_nv_calls() == 1
    assert "not saved" in [m for s, m in logs(L) if s == "nvram"][-1]
    assert not any("accepted: start again" in m for s, m in logs(L))
