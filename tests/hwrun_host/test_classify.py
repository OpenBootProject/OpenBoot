# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The run classes of hw-run (installer plan 3.6, M2): gate (compile-time proofs), release + empty/read-only slot (read-only gates) and release + window slot (needs
--write-image-owner-ok). The gate ids are retired: an image of the old form, and a flag of it, is refused with the migration pointer. Pure functions; no hardware."""
import pytest

import test_hwrun as T
import test_shadow_check as S

hw = T.hw
REASON = "window run in the maintainer's Windows"
REL = ["OB_PROFILE=release", "MON_DOCKCHANNEL=1"]
NOTE = "docs-src/developers/nvme-write-gate-migration.md"


def cls(flags, region=None, owner=None, nops=False):
    info, bad = hw.classify_run(flags, region, owner, nops)
    return (info["class"] if info else None), bad


# ---- the slot of an object, as obpack.py slot-digest and obslot.parse see it
def test_slot_class_of_an_empty_a_readonly_a_window_and_a_broken_region():
    assert hw.slot_class(None) == ("empty", None) and hw.slot_class(bytes(0x40000)) == ("empty", None)
    assert hw.slot_class(S.slot_bytes(mode=0, log_guid=bytes(16), log_first=0, log_last=0))[0] == "readonly"
    assert hw.slot_class(S.slot_bytes(mode=2))[0] == "window" and hw.slot_class(S.slot_bytes(mode=1, log_guid=bytes(16), log_first=0, log_last=0))[0] == "window"
    broken = bytearray(S.slot_bytes(mode=2))
    broken[100] ^= 1
    kind, why = hw.slot_class(bytes(broken))
    assert kind == "unparsable" and why
    assert hw.slot_class(b"\x01" * 0x40000)[0] == "unparsable"


# ---- class 1: gate (the compile-time proofs)
def test_a_gate_image_is_the_gate_class_with_no_slot_and_no_owner_flag():
    assert cls(["NVME_NO_WRITE=1"]) == ("gate", None) and cls([]) == ("gate", None) and cls(["OB_PROFILE=gate"]) == ("gate", None)
    kind, bad = cls(["OB_PROFILE=gate"], owner=REASON)
    assert kind is None and bad[0] == "USAGE" and "OB_PROFILE=release" in bad[1]
    assert cls(["OB_PROFILE=gate"], nops=True)[1][0] == "USAGE"


# ---- class 2: release + empty / read-only slot (read-only gates)
@pytest.mark.parametrize("region", [None, bytes(0x40000), S.slot_bytes(mode=0, log_guid=bytes(16), log_first=0, log_last=0)])
def test_a_release_image_with_no_window_slot_is_a_read_only_gate_without_a_parent_slot(region):
    assert cls(REL, region, None, True) == ("release-readonly", None)
    kind, bad = cls(REL, region, None, False)               # the installed OpenBoot's slot would reach it
    assert kind is None and bad[0] == "REFUSED" and "--no-parent-slot" in bad[1]
    kind, bad = cls(REL, region, REASON, True)              # an owner flag does not turn a read-only gate into a window run
    assert kind is None and bad[0] == "USAGE"


# ---- class 3: release + window slot (needs the owner flag)
def test_a_filled_slot_object_without_the_owner_flag_is_refused():
    window = S.slot_bytes(mode=2)
    kind, bad = cls(REL, window, None, True)
    assert kind is None and bad[0] == "REFUSED" and "--write-image-owner-ok" in bad[1]
    kind, bad = cls(REL, window, None, False)
    assert kind is None and bad[0] == "REFUSED" and "--write-image-owner-ok" in bad[1]
    assert cls(REL, window, REASON, False) == ("release-window", None)
    assert cls(REL, None, REASON, False) == ("release-window", None)      # no slot file: the slot is the installed OpenBoot's (the parent's), the opt-in names it
    kind, bad = cls(REL, window, REASON, True)              # withholding the slot contradicts a window run
    assert kind is None and bad[0] == "USAGE" and "--no-parent-slot" in bad[1]
    assert cls(REL, window, "  ", False)[1][0] == "REFUSED"


def test_an_unparsable_slot_is_refused_in_every_class():
    broken = bytearray(S.slot_bytes(mode=2))
    broken[300] ^= 0xff
    for owner, nops in ((None, True), (None, False), (REASON, False)):
        kind, bad = cls(REL, bytes(broken), owner, nops)
        assert kind is None and bad[0] == "REFUSED" and "not a valid install slot" in bad[1]


# ---- the retired gate ids
@pytest.mark.parametrize("flags", [["NVME_WRITE_GATE=m5pro-main-20261112"], ["NVME_NO_WRITE=0", "NVME_WRITE_GATE=x"], ["OB_PROFILE=release", "NVME_WRITE_GATE=x"]])
def test_the_write_gate_flag_is_refused_with_the_migration_pointer(flags):
    kind, bad = cls(flags, None, REASON)
    assert kind is None and bad[0] == "REFUSED" and "retired" in bad[1] and NOTE in bad[1]


def test_a_write_build_outside_the_release_profile_is_refused_with_the_pointer():
    kind, bad = cls(["NVME_NO_WRITE=0"])
    assert kind is None and bad[0] == "REFUSED" and NOTE in bad[1]
    assert cls(["OB_PROFILE=gate", "NVME_NO_WRITE=0"])[1][0] == "REFUSED"
    assert cls(["OB_PROFILE=release", "NVME_NO_WRITE=0"])[1][0] == "USAGE" and cls(["OB_PROFILE=release", "NVME_NO_WRITE=1"])[1][0] == "USAGE"
    assert cls(["OB_PROFILE=release", "OB_PROFILE=gate"])[1][0] == "USAGE" and cls(["OB_PROFILE=beta"])[1][0] == "USAGE"


def test_an_image_that_reports_the_old_gate_id_banner_is_not_the_release_image():
    """The line `nvme: build NO_WRITE=0 gate=<id>` is the retired form: a run that expects the release image refuses an image that reports it, and the banner of the release image is
    the one hw-run knows (the release line, then the slot decision)."""
    assert hw.write_nvme_line() == "nvme: build WRITE-CAPABLE profile=release" and "gate" not in hw.write_nvme_line()
    assert hw.RELEASE_BANNER.match("nvme: build WRITE-CAPABLE profile=release lab-hold=0 slot=empty window=refused slot-empty")
    assert hw.RELEASE_BANNER.match("nvme: build WRITE-CAPABLE profile=release lab-hold=0 slot=5a5a5a5a window=1000-2000")
    assert hw.RELEASE_BANNER.match("nvme: build WRITE-CAPABLE profile=release lab-hold=1 slot=5a5a5a5a window=1-2").group(1) == "1"
    assert not hw.RELEASE_BANNER.match("nvme: build WRITE-CAPABLE profile=release slot=empty window=refused slot-empty")   # an old object: no lab-hold=
    assert not hw.RELEASE_BANNER.match("nvme: build WRITE-CAPABLE profile=release lab-hold=2 slot=empty window=refused x")
    assert not hw.RELEASE_BANNER.match("nvme: build NO_WRITE=0 gate=m5pro-main-20261112")
    assert not hw.RELEASE_BANNER.match("nvme: build WRITE-CAPABLE profile=release lab-hold=0 slot=ABCDEF window=1-2")


def test_the_release_banner_judges_the_class():
    p = hw.release_banner_problem
    assert p("gate", None) is None and p(None, None) is None
    assert p("release-readonly", ("empty", "refused slot-empty")) is None
    assert p("release-readonly", ("empty", "refused slot-readonly")) is None
    assert "read-only gate" in p("release-readonly", ("5a5a5a5a", "100-200"))                 # a window opened in a read-only gate: the run fails
    assert "read-only gate" in p("release-readonly", ("empty", "1-2"))                          # an empty slot with a window: no gate may pass it
    assert "not seen" in p("release-readonly", None) and "not seen" in p("release-window", None)
    assert p("release-window", ("5a5a5a5a", "1000-2000")) is None
    assert "no window stands" in p("release-window", ("empty", "refused slot-empty"))
    assert "no window stands" in p("release-window", ("5a5a5a5a", "refused straddle"))


def test_the_sideload_commands_carry_noslot_only_when_asked():
    plain = hw.sideload_cmds(0x1000, 0x12345678, False, True)
    held = hw.sideload_cmds(0x1000, 0x12345678, False, True, True)
    assert "noslot" not in plain["go"] and "noslot" not in plain["check"]
    assert held["go"] == "sideload image win 0x1000 kc noslot crc=0x12345678 -t 30000" and "noslot" in held["check"]
    assert plain["crc"] == held["crc"]


def test_lab_hold_judge_and_label():
    assert hw.lab_hold_problem(None, 1) is None and hw.lab_hold_problem("0", 0) is None and hw.lab_hold_problem("1", 1) is None
    assert "lab-hold=1" in hw.lab_hold_problem("0", 1) and "lab-hold=0" in hw.lab_hold_problem("1", 0)
    assert hw.lab_hold_problem("0", None) is None        # no banner: release_banner_problem reports it
    assert hw.run_class_label("release-window", 1) == "release+lab-hold" and hw.run_class_label("release-readonly", 1) == "release+lab-hold"
    assert hw.run_class_label("release-window", 0) == "release-window" and hw.run_class_label("gate", None) == "gate"


def test_an_old_object_banner_without_lab_hold_is_no_banner_and_keyset_parse_is_unchanged():
    old = "nvme: build WRITE-CAPABLE profile=release slot=empty window=refused slot-empty"
    assert not hw.RELEASE_BANNER.match(old)
    assert "no `nvme: build WRITE-CAPABLE profile=release lab-hold=" in hw.release_banner_problem("release-readonly", None)
    assert hw.FW_KEYSET_LINE.match("sb: keyset pk=aa kek=bb db=cc").group(1) == "pk=aa kek=bb db=cc"
    assert hw.fw_gate_problem({"mtfw": True, "wlan": True, "keyset": "pk=aa"}, "pk=zz")
