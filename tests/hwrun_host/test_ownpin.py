# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""OB_SIDELOAD_OWN_PIN=1 in hw-run (owner decision 2026-12-06): a release window run of a lab image may give the sideloaded image a version 2 own slot with an N1 pin
(--shadow-slot); without the switch a release write run refuses --shadow-slot. The record goes to result.json. Pure functions; no hardware."""
import hashlib

import test_hwrun as T
import test_shadow_check as S

hw = T.hw
REASON = "internal Windows with Wi-Fi under a sideloaded TB image"
LAB = ["OB_PROFILE=release", "OB_LAB_HOLD=1", "OB_HOLD=1", "OB_SIDELOAD_OWN_PIN=1"]
N1_SHA = bytes.fromhex("dfe4ddd65be8cfbde37d0b96243aaddc2bf1afca2f7faa0927bcb0565039ebce")
ESP = bytes(range(0x40, 0x50))


def pinned(**over):
    f = dict(version=2, n1_size=31139056, n1_sha256=N1_SHA, esp_guid=ESP, install_id=bytes([0xb1] * 16))
    f.update(over)
    return S.slot_bytes(**f)


def slot_file(tmp_path, data, name="s.bin"):
    p = tmp_path / name
    p.write_bytes(data)
    return str(p)


# ---- --shadow-slot in a release write run
def test_a_release_write_run_refuses_shadow_slot_without_the_switch(tmp_path):
    p = slot_file(tmp_path, pinned())
    bad = hw.shadow_slot_check("boot", True, REASON, ["OB_PROFILE=release", "OB_LAB_HOLD=1"], p)
    assert bad and "OB_SIDELOAD_OWN_PIN=1" in bad
    assert hw.shadow_slot_check("boot", True, REASON, ["OB_PROFILE=release", "OB_SIDELOAD_OWN_PIN=0"], p)
    assert hw.shadow_slot_check("boot", True, REASON, LAB, p) is None


def test_the_read_only_gate_uses_of_shadow_slot_are_unchanged(tmp_path):
    p = slot_file(tmp_path, S.slot_bytes())
    assert hw.shadow_slot_check("boot", True, None, ["NVME_NO_WRITE=1"], p) is None          # the H1 gate
    assert hw.shadow_slot_check("boot", True, None, ["OB_PROFILE=release"], p) is None       # a release read-only run (classify_run decides the rest)
    assert hw.shadow_slot_check("boot", True, "why", ["NVME_NO_WRITE=1"], p) is not None


# ---- own_pin_check
def test_no_switch_no_check(tmp_path):
    assert hw.own_pin_check(None, ["OB_PROFILE=release"], None) is None
    assert hw.own_pin_check(REASON, ["OB_PROFILE=release", "OB_SIDELOAD_OWN_PIN=0"], None) is None


def test_the_switch_with_a_pinned_slot_in_a_lab_window_run_is_accepted(tmp_path):
    assert hw.own_pin_check(REASON, LAB, slot_file(tmp_path, pinned())) is None


def test_the_switch_needs_a_release_window_run(tmp_path):
    p = slot_file(tmp_path, pinned())
    assert "is a release window run" in hw.own_pin_check(None, LAB, p)
    assert "is a release window run" in hw.own_pin_check(REASON, ["OB_LAB_HOLD=1", "OB_SIDELOAD_OWN_PIN=1"], p)
    assert "is a release window run" in hw.own_pin_check(REASON, ["NVME_NO_WRITE=1", "OB_SIDELOAD_OWN_PIN=1"], p)


def test_the_switch_needs_the_lab_hold(tmp_path):
    p = slot_file(tmp_path, pinned())
    assert "is a lab object" in hw.own_pin_check(REASON, ["OB_PROFILE=release", "OB_SIDELOAD_OWN_PIN=1"], p)
    assert "is a lab object" in hw.own_pin_check(REASON, ["OB_PROFILE=release", "OB_HOLD=0", "OB_SIDELOAD_OWN_PIN=1"], p)


def test_the_switch_needs_a_slot_file_that_pins_n1(tmp_path):
    assert "needs --shadow-slot" in hw.own_pin_check(REASON, LAB, None)
    assert "pins no N1 file" in hw.own_pin_check(REASON, LAB, slot_file(tmp_path, S.slot_bytes()))              # v1
    assert "pins no N1 file" in hw.own_pin_check(REASON, LAB, slot_file(tmp_path, S.slot_bytes(version=2)))     # v2 without a pin
    broken = bytearray(pinned())
    broken[2321] ^= 1                                                                                            # the pin after sealing: the trailer fails
    assert "pins no N1 file (slot-hash)" in hw.own_pin_check(REASON, LAB, slot_file(tmp_path, bytes(broken)))
    assert "pins no N1 file" in hw.own_pin_check(REASON, LAB, slot_file(tmp_path, bytes(0x40000)))
    assert "cannot read" in hw.own_pin_check(REASON, LAB, str(tmp_path / "nope"))


def test_the_switch_is_one_token_with_value_1(tmp_path):
    p = slot_file(tmp_path, pinned())
    assert "given once" in hw.own_pin_check(REASON, LAB + ["OB_SIDELOAD_OWN_PIN=1"], p)
    assert "given once" in hw.own_pin_check(REASON, ["OB_PROFILE=release", "OB_LAB_HOLD=1", "OB_SIDELOAD_OWN_PIN=yes"], p)


# ---- the record and the console lines
def test_the_record_names_the_pin_and_the_file(tmp_path):
    data = pinned()
    r = hw.own_pin_record(slot_file(tmp_path, data))
    assert r["n1_size"] == 31139056 and r["n1_sha256"] == N1_SHA.hex() and r["esp_guid"] == ESP.hex()
    assert r["n1_file"] == "EFI/OpenBoot/fw/n1-dfe4ddd65be8cfbd.bin" and r["install_id8"] == "b1b1b1b1"
    assert r["slot_sha256"] == hashlib.sha256(data).hexdigest() and r["flag"] == "OB_SIDELOAD_OWN_PIN=1" and "2026-12-06" in r["authorisation"]


def test_the_own_pin_lines_are_not_the_installed_object_gate():
    ev = hw.Events(None, None)
    ev.shadow_feed(1.0, "obslot: n1 pin src=own-slot size=31139056 sha=dfe4ddd6 esp=a7fbe822 (OB_SIDELOAD_OWN_PIN)", "console")
    ev.shadow_feed(2.0, "[wlanpt] wlan: fw ok src=esp pin=own-slot sha=dfe4ddd6", "ring")
    assert ev.fw_gate["own_pin"].startswith("obslot: n1 pin src=own-slot") and ev.fw_gate["wlan_own"].startswith("wlan: fw ok src=esp pin=own-slot")
    assert not ev.fw_gate.get("wlan")                                    # --require-fw-gates does not take the own pin
    assert "wlan: fw ok src=esp pin=slot" in hw.fw_gate_problem(dict(ev.fw_gate, mtfw=True, keyset="x"))
    ev2 = hw.Events(None, None)
    ev2.shadow_feed(1.0, "obslot: n1 pin own-slot not used: own-bad slot-hash", "console")
    assert ev2.fw_gate["own_pin"] == "obslot: n1 pin own-slot not used: own-bad slot-hash"


# ---- review fixes: the hold, the end verdict, the run class
def test_the_switch_refuses_a_flag_set_without_the_hold(tmp_path):
    p = slot_file(tmp_path, pinned())
    assert "needs the hold" in hw.own_pin_check(REASON, ["OB_PROFILE=release", "OB_LAB_HOLD=1", "OB_HOLD=0", "OB_SIDELOAD_OWN_PIN=1"], p)
    assert "needs the hold" in hw.own_pin_check(REASON, ["OB_PROFILE=release", "OB_LAB_HOLD=1", "OB_HOLD=2", "OB_SIDELOAD_OWN_PIN=1"], p)
    assert hw.own_pin_check(REASON, ["OB_PROFILE=release", "OB_LAB_HOLD=1", "OB_SIDELOAD_OWN_PIN=1"], p) is None      # OB_HOLD=1 is the Makefile default


def test_a_run_under_the_switch_that_took_no_own_pin_is_named():
    used = "obslot: n1 pin src=own-slot size=31139056 sha=dfe4ddd6 esp=a7fbe822 (OB_SIDELOAD_OWN_PIN)"
    assert hw.own_pin_problem({"own_pin": used}) is None
    assert hw.own_pin_problem({"own_pin": used, "wlan_own": "wlan: fw ok src=esp pin=own-slot sha=dfe4ddd6"}) is None
    assert "no `obslot: n1 pin" in hw.own_pin_problem({})
    assert "did not take its own N1 pin: obslot: n1 pin own-slot not used: own-other-install" in hw.own_pin_problem({"own_pin": "obslot: n1 pin own-slot not used: own-other-install"})
    assert "EL2 refused" in hw.own_pin_problem({"own_pin": used, "wlan_refused": "wlan: fw refused size"})


def _setup(tmp_path, flags, slot):
    r = hw.Run.__new__(hw.Run)
    r.a = T.args("boot", kc_image=True, write_image_owner_ok=REASON, flags=" ".join(flags), shadow_slot=slot, no_parent_slot=False, write_pkg_owner_ok=None)
    r.res, r.run_class, r.dir = {}, None, None
    r.ev = hw.Events(None, None)
    r.t = lambda: 0.0
    r.setup_write_owner(hw.parse_flags(r.a.flags))
    return r


def test_the_run_class_of_an_own_pin_run_is_the_parents_window(tmp_path):
    flags = ["OB_PROFILE=release", "OB_LAB_HOLD=1", "OB_SIDELOAD_OWN_PIN=1"]
    r = _setup(tmp_path, flags, slot_file(tmp_path, pinned(mode=0)))     # a pinned own slot without a window: the window is the parent's, so not refused
    assert r.res["run_class"] == {"class": "release-window", "slot": "parent"}
