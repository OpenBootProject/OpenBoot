# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The firmware gate lines of an installed-object run (installer plan 5.4): trackpad blob and N1 firmware from the slot, and the key-set line."""
import test_hwrun as T

hw = T.hw
GOOD = {"mtfw": True, "wlan": True, "keyset": "lab"}


def test_all_three_lines_pass():
    assert hw.fw_gate_problem(GOOD) is None
    assert hw.fw_gate_problem(GOOD, "lab") is None


def test_each_missing_line_fails_and_is_named():
    assert "mtfw: load ok src=slot" in hw.fw_gate_problem({"wlan": True, "keyset": "lab"})
    assert "wlan: fw ok src=esp pin=slot" in hw.fw_gate_problem({"mtfw": True, "keyset": "lab"})
    assert "sb: keyset" in hw.fw_gate_problem({"mtfw": True, "wlan": True})
    msg = hw.fw_gate_problem({})
    assert "mtfw" in msg and "wlan" in msg and "keyset" in msg


def test_a_refused_firmware_is_named():
    msg = hw.fw_gate_problem({"mtfw": True, "keyset": "lab", "wlan_refused": "wlan: fw refused sha256"})
    assert "fw refused sha256" in msg


def test_the_key_set_must_be_the_expected_one():
    assert "key set" in hw.fw_gate_problem(GOOD, "prod")
    assert hw.fw_gate_problem(dict(GOOD, keyset=" lab "), "lab") is None


def test_the_lines_are_recognised_exactly():
    assert hw.FW_MTFW_LINE.match("mtfw: load ok src=slot (0 touch reports, 194 ms after upload)")
    assert not hw.FW_MTFW_LINE.match("mtfw: load ok src=embedded (0 touch reports, 194 ms after upload)")
    assert hw.FW_WLAN_LINE.match("wlan: fw ok src=esp pin=slot sha=0a1b2c3d")
    assert not hw.FW_WLAN_LINE.match("wlan: fw gate unpinned src=monitor sha=0a1b2c3d")
    assert hw.FW_WLAN_REFUSED.match("wlan: fw refused no-pin")
    assert hw.FW_KEYSET_LINE.match("sb: keyset lab").group(1) == "lab"


def test_the_event_feed_collects_the_lines_from_console_and_ring():
    ev = hw.Events()
    ev.console(1.0, "[uptime 5.0] mtfw: load ok src=slot (0 touch reports, 194 ms after upload)")
    ev.console(2.0, "wlan: fw ok src=esp pin=slot sha=0a1b2c3d")
    ev.console(3.0, "sb: keyset lab")
    ev.console(4.0, "sb: keyset second")      # the first one counts
    assert ev.fw_gate == {"mtfw": True, "wlan": True, "keyset": "lab"}
    assert hw.fw_gate_problem(ev.fw_gate, "lab") is None
    ev2 = hw.Events()
    ev2.console(1.0, "wlan: fw refused sha256")
    assert ev2.fw_gate == {"wlan_refused": "wlan: fw refused sha256"}
