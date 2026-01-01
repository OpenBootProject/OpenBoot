# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Host tests of the installed-OpenBoot chain of tools/hw-run (the TADFU sideload chain; docs/hw-runs-standard.md, "The installed OpenBoot"): the
machine-state classification, the chain decision, the reboot refusal rule, the reset method, the device-side bounds and checks of a push, the boot
object's byte-for-byte check, and (below) the run's state machine replayed against a simulated M5 behind the M1 agent.
No hardware, no network, no real git, make or ssh.
"""
import hashlib, json, os, pathlib, re, struct, subprocess, zlib

import pytest

import test_hwrun as T

hw, m1 = T.hw, T.m1


def ms_line(stage="MAINLOOP", fault=0, crashes=0, serror=0, el2=0, kernel=0, cpus_on=0, kbd=0, up=843829, off=0, hb=0):
    return "ms: stage=%s hb=%d fault=%d crashes=%d serror=%d el2=%d kernel=%d cpus_on=%d kbd=%d up=%d off=%d\n" % (
        stage, hb, fault, crashes, serror, el2, kernel, cpus_on, kbd, up, off)


def kis(ms=None, **kw):
    """The agent's `state` reply for a machine with KIS nodes: `ms` is the text its monitor answered (None: the key is absent, an agent that did not ask)."""
    d = {"ok": True, "proxy": None, "link": True}
    if ms is not None:
        d["ms"] = ms
    d.update(kw)
    return d


# ------------------------------------------------------------------------------------------------ the state words
def test_ms_line_has_the_shutdown_and_uptime_words():
    st = hw.parse_monitor("ms", ms_line(off=1, el2=1, up=99))
    assert st["off"] is True and st["el2"] is True and st["up_ms"] == 99 and st["stage"] == "MAINLOOP"
    assert hw.parse_monitor("ms", ms_line())["off"] is False
    old = hw.parse_monitor("ms", "ms: stage=IN_UEFI hb=0 fault=0 crashes=0 serror=0 el2=1 kernel=0 cpus_on=1 kbd=0 up=5\n")
    assert old["stage"] == "IN_UEFI" and old["off"] is False         # an image without `off` has no shutdown word: none seen is not "shut down"


def test_kis_tadfu_ready_word():
    t = ("tadfu: paws=0 bytes=0 crc=0x0 ms=0 rate=0 addr=0x0..0x0 complete=0 bad=0 maxlen=0\n"
         "tadfu: window=0x10007630000+0x4000000 written=0 refused=0 refused_bytes=0 werr=0 err=0x0 ready=1 limit=10000\n")
    st = hw.parse_monitor("kis tadfu", t)
    assert st["tadfu_ready"] is True and st["tadfu_window"] == (0x10007630000, 0x4000000)
    assert hw.parse_monitor("kis tadfu", t.replace("ready=1", "ready=0"))["tadfu_ready"] is False
    ev = hw.Events()
    ev.monitor(1.0, {"tadfu_ready": False})
    assert "image-ready" not in ev.seen
    ev.monitor(2.0, st)
    assert ev.seen["image-ready"][1].startswith("kis tadfu")


# ------------------------------------------------------------------------------------------------ what machine is this
def test_a_state_reply_with_ms_text_but_nodes_gone_is_still_nodes_gone():
    assert hw.classify_machine({"proxy": None, "link": False, "ms": ms_line()})[0] == "absent"


# ------------------------------------------------------------------------------------------------ which chain, which action
def flags(**kw):
    d = dict(wanted="auto", expect=None, held="auto", resume_args=None)
    d.update(kw)
    return d


# ------------------------------------------------------------------------------------------------ may the monitor `reboot` this machine
def ms(**kw):
    return hw.parse_monitor("ms", ms_line(**kw))


@pytest.mark.parametrize("state,ours,allowed", [
    (ms(), False, True),                                                         # held idle, nothing runs
    (ms(), True, True),
    (ms(stage="IN_UEFI", el2=1, kernel=1, cpus_on=15), True, True),              # this run's own no-write image with its guest
    (ms(stage="IN_UEFI", el2=1, kernel=1, cpus_on=15), False, False),            # a guest of an image this run did not verify: could be the write object's Windows
    (ms(stage="LAUNCHING", el2=1), False, False),
    (ms(stage="IN_UEFI", el2=1), False, False),
    (ms(stage="MAINLOOP", cpus_on=2), False, False),
    (ms(stage="IN_UEFI", el2=1, kernel=1, cpus_on=15, off=1), False, True),      # the guest shut itself down: nothing is running to cut
    (ms(stage="PARKED", fault=1, el2=1, cpus_on=15), False, False),              # the main core parked, the vCPUs may still run
    (ms(stage="PARKED", fault=1), False, True),                                  # parked in the held loop, no guest was ever launched
    (None, False, False),                                                        # the monitor does not say: a running guest cannot be excluded
    (None, True, True),
    ({}, False, False),
])
def test_reboot_verdict(state, ours, allowed):
    ok, why = hw.reboot_verdict(state, ours)
    assert ok is allowed and why


def test_the_refusal_names_the_danger():
    ok, why = hw.reboot_verdict(ms(stage="IN_UEFI", el2=1, kernel=1, cpus_on=15), False)
    assert not ok and "write" in why and "off=1" in why


# ------------------------------------------------------------------------------------------------ how a machine is reset
# ------------------------------------------------------------------------------------------------ the push and its checks
def test_window_bounds_are_the_devices():
    base, cap = 0x10007630000, 0x4000000
    assert hw.window_fits(base, base, hw.OBJECT_SIZE, cap)
    assert not hw.window_fits(base, base, cap, cap)                                # the last 16 KiB are the relocation stub's
    assert hw.window_fits(base, base, cap - 0x4000, cap)
    assert not hw.window_fits(base, base - 64, 1, cap) and not hw.window_fits(base, base + 1, 64, cap)
    assert not hw.window_fits(base, base, hw.OBJECT_SIZE, hw.OBJECT_SIZE)          # a window the size of the object has no room for the stub page


def test_the_device_crc_must_equal_the_local_one():
    assert hw.crc_matches("crc32 0x21f027e4 len 0x2804000\n", 0x21F027E4, 0x2804000)
    assert not hw.crc_matches("crc32 0x21f027e5 len 0x2804000\n", 0x21F027E4, 0x2804000)
    assert not hw.crc_matches("crc32 0x21f027e4 len 0x2803fc0\n", 0x21F027E4, 0x2804000)
    assert not hw.crc_matches("range is not DRAM\n", 0x21F027E4, 0x2804000)
    assert not hw.crc_matches("", 0, 0x2804000)
    assert hw.crc_matches("\ncrc32 0x21f027e4 len 0x2804000\n", 0x21F027E4, 0x2804000)                          # the line is found wherever it sits


# ------------------------------------------------------------------------------------------------ the firmware has to fit the package
GOOD_JSON = {"firmware_base": 0x10110000000, "firmware_size": 0x800000, "firmware_entry": 0x10110011800, "fv_base": 0x10110020000, "fv_size": 0x7e0000}


def test_a_firmware_that_does_not_fit_the_packages_layout_is_refused():
    assert hw.fd_fits_package(GOOD_JSON) is None
    for k, v in (("firmware_base", 0x10020000000), ("firmware_size", 0x400000), ("fv_base", 0x10110010000), ("fv_size", 0x7d0000)):
        assert hw.fd_fits_package(dict(GOOD_JSON, **{k: v})), k
    assert hw.fd_fits_package({})


# ------------------------------------------------------------------------------------------------ the object is the proved image and the cleared FD
def make_object(tmp_path, img=b"I" * 64, fd=b"F" * 32, span=64, fdsize=32, hdr=16):
    """A miniature package: the checks take their sizes from the module, so a test shrinks them."""
    obj = img + b"OBFDPKG1" + bytes(hdr - 8) + fd
    (tmp_path / "img").write_bytes(img)
    (tmp_path / "fd").write_bytes(fd)
    (tmp_path / "obj").write_bytes(obj)
    return str(tmp_path / "obj"), str(tmp_path / "img"), str(tmp_path / "fd")


@pytest.fixture
def mini(monkeypatch):
    monkeypatch.setattr(hw, "IMAGE_SPAN", 64)
    monkeypatch.setattr(hw, "FD_HDR", 16)
    monkeypatch.setattr(hw, "FD_SIZE", 32)
    monkeypatch.setattr(hw, "OBJECT_SIZE", 64 + 16 + 32)


def test_the_object_is_the_proved_image_and_the_cleared_fd(tmp_path, mini):
    assert hw.object_problems(*make_object(tmp_path)) == []


def test_an_object_with_another_image_fd_or_size_is_refused(tmp_path, mini):
    obj, img, fd = make_object(tmp_path)
    data = bytearray(pathlib.Path(obj).read_bytes())
    for name, off in (("image", 3), ("header", 64), ("firmware", 64 + 16 + 5)):
        d = bytearray(data)
        d[off] ^= 0xFF
        pathlib.Path(obj).write_bytes(d)
        probs = hw.object_problems(obj, img, fd)
        assert probs and name in " ".join(probs), (name, probs)
    pathlib.Path(obj).write_bytes(data + b"\0")
    assert any("size" in p for p in hw.object_problems(obj, img, fd))
    pathlib.Path(obj).write_bytes(data)
    pathlib.Path(img).write_bytes(b"I" * 65)                          # the proved image is not the span the package has room for
    assert any("image" in p for p in hw.object_problems(obj, img, fd))


# ------------------------------------------------------------------------------------------------ the new image is not the old one
def test_per_image_events_are_armed_again_for_the_new_image():
    ev = hw.Events()
    ev.console(1.0, "openboot a2830c6")
    ev.console(2.0, "[uptime 3.0] sideload: TADFU ready (usb-drd2 boot media ready, mtp up)")
    assert {"banner", "image-ready"} <= set(ev.seen)
    ev.rearm(5.0, "handover")
    assert "banner" not in ev.seen and "image-ready" not in ev.seen
    ev.console(9.0, "openboot f00dbee")
    assert ev.seen["banner"] == (9.0, "openboot f00dbee")
    assert any(e["name"] == "rearm" for e in ev.log)                      # the handover is in the record


def test_safety_events_survive_a_handover():
    ev = hw.Events()
    ev.add(1.0, "internal-esp", "console", "x")
    ev.add(1.0, "fatal", "console", "FATAL")
    ev.rearm(2.0, "handover")
    assert "internal-esp" in ev.seen and "fatal" in ev.seen


# ------------------------------------------------------------------------------------------------ the one emergency recovery of a machine whose monitor is silent
NOW = 1_000_000.0


def rec(state="held-idle", image=None, age=60.0, label="svctick-A3"):
    return {"state": state, "image": image, "label": label, "epoch": NOW - age, "utc": "x", "why": "test"}


def decide(kind="silent", recovered=False, handed_over=False, launched=False, held_proven=False, last=None, now=NOW, own_nowrite=False):
    return hw.recovery_decision(kind, recovered=recovered, handed_over=handed_over, launched=launched, held_proven=held_proven, last=last, now=now, own_nowrite=own_nowrite)


# ------------------------------------------------------------------------------------------------ an image that can receive a handover
RECEIVER = b"...handover: this image was sideloaded. The previous image left...\0verdict=debug (inherited): KIS up\0sideload: TADFU ready (usb-drd2 x)\0"


def test_an_image_with_the_sideload_receiver_is_accepted():
    assert hw.receiver_problems(RECEIVER) == []
    assert hw.receiver_problems(b"\0" * 100 + RECEIVER + b"\xff" * 100) == []


@pytest.mark.parametrize("marker", [b"handover: this image was sideloaded", b"verdict=debug (inherited", b"sideload: TADFU ready"])
def test_an_image_without_any_one_part_of_the_receiver_is_refused(marker):
    """The record reader, the inherited debug hold (the new image's KIS comes back) and the TADFU target (the next push) are all needed: e51f817 had the first only."""
    probs = hw.receiver_problems(RECEIVER.replace(marker, b"x" * len(marker)))
    assert len(probs) == 1 and marker.decode() in probs[0]


def test_an_image_from_before_the_sideload_branch_has_none_of_it():
    assert len(hw.receiver_problems(b"openboot 136b260\0usb-drd2: auto bring-up: done\0")) == 3
    assert len(hw.receiver_problems(b"")) == 3


# ------------------------------------------------------------------------------------------------ what the device says about a push
def kis_tadfu(written=23085056, state="done", paws=1409, refused=0, werr=0, err=0, probe="done", bad_pages=0, first=0, esr=0, store_esr=0, ready=1, push_written=None):
    t = ("tadfu: paws=%d bytes=%d crc=0x1234abcd ms=2300 rate=10000000 addr=0x10007630000..0x1000a000000 complete=0 bad=0 maxlen=16384\n"
         "tadfu: pcr=1 par=2 pcw=0 pcw_reg=0x0 pcw_val=0x0 good=1 open=0\n"
         "tadfu: window=0x10007630000+0x4000000 written=%d refused=%d refused_bytes=0 werr=%d err=0x%x ready=%d limit=10000\n" % (paws, paws * 16384, written, refused, werr, err, ready))
    if probe:
        t += "tadfu: probe=%s cand=0x10007630000+0x4000000 pages=4096 bad_pages=%d first=0x%x esr=0x%x store_esr=0x%x\n" % (probe, bad_pages, first, esr, store_esr)
    return t + ("tadfu: echoq=0 max=2 dropped=0 deferred=0 drop_busy=0 send_err=0 bad_len=0 skipped=0\n"
                "tadfu: push=1 state=%s paws=%d bytes=%d written=%d refused=%d crc=0x1234abcd ms=2300 rate=10000000 span=0x10007630000..0x1000a000000\n"
                % (state, paws, paws * 16384, written if push_written is None else push_written, refused))


def test_the_counters_of_a_push_are_parsed():
    st = hw.parse_monitor("kis tadfu", kis_tadfu(written=1359872, state="idle", werr=1326, err=0x10007630000, probe="done", bad_pages=2000, first=0x10007630000,
                                                    esr=0x96000047, store_esr=0x96000045))
    assert (st["tadfu_written"], st["tadfu_werr"], st["tadfu_err"], st["tadfu_refused"], st["tadfu_paws"]) == (1359872, 1326, 0x10007630000, 0, 1409)
    assert st["tadfu_probe"] == {"state": "done", "pages": 4096, "bad_pages": 2000, "first": 0x10007630000, "esr": 0x96000047, "store_esr": 0x96000045}
    assert (st["push_state"], st["push_written"]) == ("idle", 1359872) and st["tadfu_ready"] is True
    assert "tadfu_probe" not in hw.parse_monitor("kis tadfu", kis_tadfu(probe=None))        # the line is printed only when there is something to say


# ------------------------------------------------------------------------------------------------ the firmware the new image will launch
FD_LINE ="fd: source=embedded rc=ok crc=0x38a0ddd1 tag=0123456789abcdef\nfd: base=0x10110000000\n"


def test_the_fd_line_is_parsed():
    st = hw.parse_monitor("fd", FD_LINE)
    assert (st["fd_source"], st["fd_rc"], st["fd_crc"], st["fd_tag"]) == ("embedded", "ok", 0x38A0DDD1, "0123456789abcdef")
    assert hw.parse_monitor("fd", "fd: no state yet\n") == {}


def test_the_image_must_launch_the_firmware_that_was_cleared():
    st = hw.parse_monitor("fd", FD_LINE)
    assert hw.fd_problem(st, 0x38A0DDD1, "0123456789abcdef") is None
    for bad, word in ((dict(st, fd_source="staged"), "source"), (dict(st, fd_source="none"), "source"), (dict(st, fd_rc="bad-crc"), "rc"),
                      (dict(st, fd_crc=0x38A0DDD2), "crc"), (dict(st, fd_tag="fedcba9876543210"), "tag"), ({}, "gave no")):
        why = hw.fd_problem(bad, 0x38A0DDD1, "0123456789abcdef")
        assert why and word in why, (bad, why)


def test_the_layout2_object_fits_the_64mib_sideload_window():
    assert hw.window_fits(0x800000000, 0x800000000, hw.OBJECT_SIZE, 0x4000000)
    assert not hw.window_fits(0x800000000, 0x800000000, 0x4000000, 0x4000000)
