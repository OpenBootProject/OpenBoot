# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Host tests of the safety rules of tools/hw-run that test_hwrun.py replaces by stubs: the build flags and the environment of
the build, the firmware allowlist, the image cache, the lock, what a run may reset, the health counters, the carrier manifest.
No hardware, no network, no real git or make: `sh` is replaced where a command would run.
"""
import fcntl, hashlib, json, os, pathlib, subprocess, types

import pytest

import test_hwrun as T

hw, m1 = T.hw, T.m1


def cp(rc=0, out=""):
    return subprocess.CompletedProcess([], rc, out, "")


class Built(Exception):
    """`sh` was asked to run something: the code under test went for the build."""


def a_run(tmp_path, profile="boot", **kw):
    tmp_path.mkdir(parents=True, exist_ok=True)
    return hw.Run(T.args(profile, **kw), link=None, rundir=str(tmp_path))


# ------------------------------------------------------------------------------------------------ build flags and environment
@pytest.mark.parametrize("flags", ["X=1;touch", "X=$(id)", "X=a/b", "-j1", "foo", "nvme_med=1", "NVME_NO_WRITE:=0", "NVME_NO_WRITE", "X=a b=c d"])
def test_build_flags_that_are_not_plain_name_value_are_refused(flags):
    """Shell metacharacters, paths, lower-case names and non-assignments: the parse is the only judgement left on a flag (open rules, 2026-11-12;
    what a flag builds is judged by the proofs: test_hwrun_open.py)."""
    with pytest.raises(hw.Stop) as e:
        hw.parse_flags(flags)
    assert e.value.kind == "REFUSED"


def test_plain_build_flags_pass():
    assert hw.parse_flags("PMU_RTC=0  NVME_MED_FAULT=1") == ["PMU_RTC=0", "NVME_MED_FAULT=1"]
    assert hw.parse_flags("") == []


def test_the_build_environment_has_no_make_variable(monkeypatch):
    for k in ("NVME_REHEARSAL", "NVME_NO_WRITE", "NVME_WRITE_GATE", "NVME_GPT_POLICY", "MAKEFLAGS", "MAKEOVERRIDES", "USBPT", "CC"):
        monkeypatch.setenv(k, "1")
    env = hw.build_env()
    assert "PATH" in env and set(env) <= set(hw.ENV_KEEP)


def test_a_rehearsal_image_is_recognised_by_its_symbols():
    assert hw.has_rehearsal_symbols("main\nmed_reh_write\nnvme_read\n")
    assert hw.has_rehearsal_symbols("el2_nvme_reh_arm\n")
    assert not hw.has_rehearsal_symbols("main\ncmd_nvme_rehearsal.s\nnvme_read\n")


# ------------------------------------------------------------------------------------------------ firmware
def fake_git(cmd, **kw):
    if "rev-parse" in cmd:
        return cp(0, "a" * 40 + "\n")
    return cp(1)


def test_firmware_is_identified_by_content_not_by_name(tmp_path, monkeypatch):
    monkeypatch.setattr(hw, "sh", fake_git)
    fd = tmp_path / "OPENBOOT.16cpu.teststick.fd"            # the safe firmware's name, other bytes
    fd.write_bytes(b"the stock firmware")
    (tmp_path / "OpenBootHandoff.16cpu.json").write_text("{}")
    with pytest.raises(hw.Stop) as e:
        a_run(tmp_path / "r", fd=str(fd)).resolve()
    assert e.value.kind == "REFUSED" and "SAFE_FDS" in e.value.reason and "--fd-ok" in e.value.reason


def test_the_uploaded_firmware_is_the_copy_that_was_checked(tmp_path, monkeypatch):
    monkeypatch.setattr(hw, "sh", fake_git)
    fd = tmp_path / "any-name.fd"
    fd.write_bytes(b"allowed firmware")
    h = hashlib.sha256(b"allowed firmware").hexdigest()
    (tmp_path / "OpenBootHandoff.16cpu.json").write_text("{}")
    monkeypatch.setitem(hw.SAFE_FDS, h, "test")
    run = a_run(tmp_path / "r", fd=str(fd))
    run.resolve()
    fd.write_bytes(b"swapped after the check")                # the lock wait and the build take time: the source may change
    assert hw.sha256(run.fd) == h and run.fd != str(fd)
    assert run.res["fd_sha256"] == h and run.res["handoff_sha256"] == hashlib.sha256(b"{}").hexdigest()


def test_the_image_is_hashed_again_where_it_is_uploaded(tmp_path, monkeypatch):
    run = a_run(tmp_path / "r", "probe")
    run.fd = run.json = None
    run.img = str(tmp_path / "img")
    (tmp_path / "img").write_bytes(b"changed since the proofs")
    run.proofs = {"bin": hashlib.sha256(b"the proved image").hexdigest()}
    monkeypatch.setattr(hw, "sh", lambda *a, **k: (_ for _ in ()).throw(Built()))
    with pytest.raises(hw.Stop) as e:
        run.m1_prepare()
    assert e.value.kind == "REFUSED"


# ------------------------------------------------------------------------------------------------ the image cache
def make_cache(run, tmp_path, monkeypatch, **proofs):
    """A cache entry for the run's (sha, flags) as build() writes it; returns its directory."""
    monkeypatch.setattr(hw, "HWDIR", str(tmp_path / "hw"))
    key = "%s-%s" % (run.sha[:12], hashlib.sha256(run.flags.encode()).hexdigest()[:8])
    d = tmp_path / "hw" / "cache" / "img" / key
    d.mkdir(parents=True)
    (d / "openboot.bin").write_bytes(b"image")
    (d / "openboot-raw.elf").write_bytes(b"elf")
    p = {"sha": run.sha, "flags": run.flags, "bin": hashlib.sha256(b"image").hexdigest(), "elf": hashlib.sha256(b"elf").hexdigest(),
         "check_nvme_nowrite": "check_nvme_nowrite: PASS", "nowrite_proof": "nowrite-proof: PASS", "check_image_layout": "check_image_layout: PASS",
         "no_rehearsal": True, "layout_by": "tree"}
    p.update(proofs)
    (d / "proofs.json").write_text(json.dumps(p))
    return d


def cache_run(tmp_path):
    run = a_run(tmp_path / "r")
    run.sha, run.short, run.flag_list = "b" * 40, "bbbbbbb", hw.BASE_FLAGS.split()
    run.flags = hw.BASE_FLAGS
    return run


def tree_has_layout_check(monkeypatch):
    def sh(cmd, **kw):
        if "cat-file" in cmd:
            return cp(0)
        raise Built()
    monkeypatch.setattr(hw, "sh", sh)


def test_a_cache_entry_with_its_proofs_for_these_bytes_is_used(tmp_path, monkeypatch):
    run = cache_run(tmp_path)
    d = make_cache(run, tmp_path, monkeypatch)
    tree_has_layout_check(monkeypatch)
    run.build()
    assert run.img == str(d / "openboot.bin") and run.proofs["bin"] == hashlib.sha256(b"image").hexdigest()


@pytest.mark.parametrize("what", ["bin bytes", "elf bytes", "flags", "sha", "no rehearsal proof", "proof failed", "proof missing",
                                   "layout script changed", "bin is a link", "proofs.json is not json"])
def test_a_cache_entry_that_does_not_match_is_not_used(tmp_path, monkeypatch, what):
    run = cache_run(tmp_path)
    d = make_cache(run, tmp_path, monkeypatch, layout_by="a" * 64 if what == "layout script changed" else "tree")
    p = json.loads((d / "proofs.json").read_text())
    if what == "bin bytes":
        (d / "openboot.bin").write_bytes(b"other image")
    elif what == "elf bytes":
        (d / "openboot-raw.elf").write_bytes(b"other elf")
    elif what == "flags":
        p["flags"] += " NVME_MED_FAULT=1"
    elif what == "sha":
        p["sha"] = "c" * 40
    elif what == "no rehearsal proof":
        del p["no_rehearsal"]
    elif what == "proof failed":
        p["nowrite_proof"] = "nowrite-proof: FAIL cmp"
    elif what == "proof missing":
        del p["check_image_layout"]
    elif what == "bin is a link":
        (d / "real.bin").write_bytes(b"image")
        (d / "openboot.bin").unlink()
        (d / "openboot.bin").symlink_to(d / "real.bin")
    if what == "proofs.json is not json":
        (d / "proofs.json").write_text("{")
    else:
        (d / "proofs.json").write_text(json.dumps(p))
    tree_has_layout_check(monkeypatch)
    with pytest.raises(Built):                                 # it goes for the build, not for the cached image
        run.build()


# ------------------------------------------------------------------------------------------------ the lock, the label, the reset
def test_the_lock_is_taken_before_anything_else_and_released_at_the_end(tmp_path, monkeypatch):
    lock = tmp_path / "dut-hw.lock"
    monkeypatch.setattr(hw, "LOCK", str(lock))
    other = open(lock, "w")
    fcntl.flock(other, fcntl.LOCK_EX)
    run = a_run(tmp_path / "r", lock_wait=1)
    with pytest.raises(hw.Stop) as e:
        run.take_lock()
    assert e.value.kind == "BUSY"
    fcntl.flock(other, fcntl.LOCK_UN)
    run.take_lock()
    with pytest.raises(BlockingIOError):                      # held now
        fcntl.flock(other, fcntl.LOCK_EX | fcntl.LOCK_NB)
    kind, _ = run.teardown("OK", "")
    fcntl.flock(other, fcntl.LOCK_EX | fcntl.LOCK_NB)         # released by the teardown
    assert run.res["left"]["lock"] == "released"


def test_a_busy_lock_touches_no_hardware(tmp_path):
    class LockBusy(T.TRun):
        def take_lock(self):
            raise hw.Stop("BUSY", "busy")
    link = T.ReplayLink(T.console("good"), T.healthy(kernel_at=1e9))
    run = LockBusy(T.args("boot"), link=link, rundir=str(tmp_path))
    assert run.run() == 9 and [o for o in T.ops(link) if o != "quit"] == []


def test_a_label_that_is_running_is_not_taken_over(tmp_path):
    (tmp_path / "run.lock").write_text("")
    f = open(tmp_path / "run.lock", "a")
    fcntl.flock(f, fcntl.LOCK_EX)
    assert hw.rundir_busy(str(tmp_path)) is True
    fcntl.flock(f, fcntl.LOCK_UN)
    assert hw.rundir_busy(str(tmp_path)) is False
    assert hw.rundir_busy(str(tmp_path / "none")) is False


# ------------------------------------------------------------------------------------------------ internal ESP, tail of the line
def test_the_internal_esp_is_seen_in_the_tail_of_a_line_whose_head_was_lost():
    ev = hw.Events()
    ev.console(0.5, "[uptime 3.0] boot: internal esp=184DEB02-559C-4FF4-9451-DC8E645CAD76 part=3")   # the image names its window's ESP before the launch
    ev.console(1.0, r"/HD(3,GPT,184DEB02-559C-4FF4-9451-DC8E645CAD76,0xA1052F9,0x20000)/\EFI\BOOT\BOOTAA64.EFI.")
    assert "internal-esp" in ev.seen
    ev = hw.Events()   # no ESP known: a line's tail proves nothing (a boot-device line is judged fail closed instead, see test_hwrun_site_config)
    ev.console(1.0, r"/HD(3,GPT,184DEB02-559C-4FF4-9451-DC8E645CAD76,0xA1052F9,0x20000)/\EFI\BOOT\BOOTAA64.EFI.")
    assert "internal-esp" not in ev.seen
    ev = hw.Events()
    ev.console(1.0, "[uptime 37.066] gpt: part 2 first=0xa1052f9 type=c12a7328 uniq=184deb02-559c-4ff4-9451-dc8e645cad76 name=")
    ev.console(1.1, "[uptime 37.154] gpt: uniq slot=2 184deb02-559c-4ff4-9451-dc8e645cad76")
    assert "internal-esp" not in ev.seen                       # OpenBoot's own GPT report names it in every boot


# ------------------------------------------------------------------------------------------------ health counters
def boot_with_nvme(tmp_path, sub, **kw):
    lines = T.console("good")
    ebs = T.at(lines, "ExitBootServices -> Success")
    base = T.healthy(kernel_at=ebs + 0.5, kbd_at=ebs + 3.5)

    def mon(t, cmd, link):
        out = base(t, cmd, link)
        return sub(out) if cmd == "nvme" else out
    return T.replay(tmp_path, "boot", lines, mon, **kw)


@pytest.mark.parametrize("sub,name", [
    (lambda s: s.replace(" wr=0", ""), "wr=0"),
    (lambda s: s.replace(" wr=0", " wr=1"), "wr=0"),
    (lambda s: s.replace(" refused=0 adm", " refused=3 adm"), "refused=0"),
    (lambda s: s.replace(" late=0", " late=2"), "late=0"),
    (lambda s: s.replace(" ignored=0", " ignored=1"), "ignored=0"),
    (lambda s: s.replace(" bad_op=0", " bad_op=1"), "bad_op=0"),
    (lambda s: s.replace("nvme-dxe: write refused=0", "nvme-dxe: write refused=2"), "refused=0"),
    (lambda s: "\n".join(l for l in s.splitlines() if not l.startswith("nvme-med: rd=")) + "\n", "wr=0")])
def test_a_write_or_an_anomaly_in_the_nvme_counters_fails_the_run(tmp_path, sub, name):
    res, _, _ = boot_with_nvme(tmp_path, sub)
    assert (res["verdict"], res["exit_code"]) == ("FAILED", 5)
    assert "health check failed" in res["reason"] and name in res["reason"]


def test_clean_counters_pass(tmp_path):
    res, _, _ = boot_with_nvme(tmp_path, lambda s: s)
    assert res["verdict"] == "OK"
    names = [c["name"] for c in res["health"]["checks"]]
    assert "nvme-med wr=0" in names and "nvme-med late=0" in names and "nvme-med ignored=0" in names


def test_an_image_without_the_mediator_is_not_judged_by_its_counters(tmp_path):
    # NVME_MED=0 (an ANS_NATIVE image): no `nvme-med:` line exists; the run is not failed for the counters it cannot have
    strip = lambda s: "\n".join(l for l in s.splitlines() if not l.startswith("nvme-med: rd=")) + "\n"
    res, _, _ = boot_with_nvme(tmp_path, strip, flags="NVME_MED=0 ANS_NATIVE=1")
    assert res["verdict"] == "OK"
    names = [c["name"] for c in res["health"]["checks"]]
    assert any(n.startswith("no mediator in this image") for n in names) and "nvme-med wr=0" not in names
    # a counter line that is there and not zero still fails
    res, _, _ = boot_with_nvme(tmp_path / "b", lambda s: s.replace(" late=0", " late=2"), flags="NVME_MED=0 ANS_NATIVE=1")
    assert (res["verdict"], res["exit_code"]) == ("FAILED", 5) and "late=0" in res["reason"]


def test_the_last_nvme_med_flag_decides():
    assert hw.mediator_built("USE_CLANG=1 NVME_MED=1".split())
    assert not hw.mediator_built("NVME_MED=1 NVME_MED=0".split())
    assert hw.mediator_built("NVME_MED=0 NVME_MED=1".split())
    assert not hw.mediator_built(["USE_CLANG=1"])


# ------------------------------------------------------------------------------------------------ the carrier
def test_the_package_hash_is_in_the_result(tmp_path):
    cmd = tmp_path / "c.cmd"
    cmd.write_text("date /t\nexit /b 0\n")
    run = a_run(tmp_path / "r", "guest-cmd", cmd=str(cmd))
    run.package()
    pk = run.res["package"]
    assert pk["manifest"] == run.manifest and set(pk["files"]) == {"hw.cmd", "hwrun/cmd.cmd"}
    assert pk["files"]["hwrun/cmd.cmd"] == hw.sha256(os.path.join(run.px, "hwrun", "cmd.cmd"))


def pixel_world(monkeypatch, tmp_path, differs):
    monkeypatch.setattr(hw, "CARRIER", "pixel")
    monkeypatch.setattr(hw, "HWDIR", str(tmp_path / "hw"))
    (tmp_path / "hw" / "cache").mkdir(parents=True)
    monkeypatch.setattr(hw, "pixel_host", lambda: ("phone", "22"))
    monkeypatch.setattr(hw, "pixel_stat", lambda: "profile img 1 2 closed")

    def sh(cmd, **kw):
        if cmd[0] == "rsync" and "-rcn" in cmd:
            return cp(0, "obans/obans.sys\n" if differs else "")
        if cmd[0] == "ssh" and "close" in cmd[-1]:
            return cp(0, "closed\n")
        return cp(0)
    monkeypatch.setattr(hw, "sh", sh)


def test_a_pixel_that_differs_after_the_run_fails_it(tmp_path, monkeypatch):
    pixel_world(monkeypatch, tmp_path, differs=True)

    class Guest(T.GuestOk):
        pixel_pull = hw.Run.pixel_pull

        def package(self):
            super().package()
            self.res["package"] = {"manifest": self.manifest, "files": {}}
    lines = T.console("good")
    ebs = T.at(lines, "ExitBootServices -> Success")
    res, _, run = T.replay(tmp_path / "r", "guest-cmd", lines, T.healthy(kernel_at=ebs + 0.5, kbd_at=ebs + 3.5), screen=T.guest_screens(ebs + 65), cls=Guest)
    assert res["verdict"] == "FAILED" and "carrier" in res["reason"] and res["package"]["verified_after_run"] is False


def test_rpi_carrier_is_pulled_before_the_teardown_reboot_and_not_after(tmp_path, monkeypatch):
    monkeypatch.setattr(hw, "CARRIER", "rpi")
    run = a_run(tmp_path / "r", "guest-cmd")
    order = []
    run.pixel_pull = lambda: order.append("pull")
    run.early_pull()
    assert run.early_pulled and order == ["pull"]
    run.early_pulled = False
    run.pixel_pull = lambda: (_ for _ in ()).throw(RuntimeError("pi gone"))
    run.early_pull()                       # a failure is only logged
    assert run.early_pulled is False
    monkeypatch.setattr(hw, "CARRIER", "pixel")
    run.pixel_pull = lambda: order.append("x")
    run.early_pull()                       # the carrier path is unchanged: no early pull
    assert order == ["pull"]


def test_a_pixel_that_matches_after_the_run_is_recorded(tmp_path, monkeypatch):
    pixel_world(monkeypatch, tmp_path, differs=False)
    run = a_run(tmp_path / "r", "guest-cmd")
    run.px, run.manifest = str(tmp_path), "m" * 64
    run.pixel_pull()
    assert run.pixel_same is True
    assert json.load(open(tmp_path / "hw" / "cache" / "pixel-state.json"))["manifest"] == "m" * 64


# ------------------------------------------------------------------------------------------------ the M1 side




# ------------------------------------------------------------------------------------------------ the monitor line
@pytest.mark.parametrize("cmd", ["carveout-probe", "execpool", "carveout-probe 0", "carveout-probe 0 68", "carveout-probe 69", "info", "nvme", "dbglog",
                                 "wr 0x1000 1", "call 0x1000", "alloc 64", "payload run 0x1000", "carveout-probe 0 68 7"])
def test_monitor_commands_pass_whatever_they_are(cmd):
    assert hw.mon_syntax(cmd) is None and hw.persistent_reason(cmd) is None


@pytest.mark.parametrize("cmd", [
    "carveout-probe;wr 0 1", "carveout-probe  0", "carveout-probe 0 68 ", "carveout-probe 0\nwr 0 1", "carveout-probe 0\n68", "carveout-probe\t0",
    "carveout-probe 0\r", "carveout-probe 0\x00", ""])
def test_a_monitor_line_that_is_not_one_command_of_single_spaced_words_is_refused(cmd):
    """Was the strict argument grammar of carveout-probe; it is now the whole tokenisation rule: no separator, newline, tab, CR or NUL smuggles a
    second command (the `;` separates commands before this check)."""
    assert hw.mon_syntax(cmd)


def test_the_argument_check_applies_the_tokenisation_to_every_command_list(capsys):
    for flag in ("--mon", "--mon-after", "--health-extra"):
        with pytest.raises(SystemExit) as e:
            hw.main(["probe", "--ref", "x", "--label", "t", flag, "info\nwr 0 1", "--dry-run"])
        assert e.value.code == 2
        assert "'info\\nwr 0 1'" in capsys.readouterr().err


# The firmware build (standalone-boot fix round 2, Build/.../FV) writes OpenBootHandoff.json next to OPENBOOT.fd; only the teststick set has the 16cpu name.
def test_the_handoff_json_of_a_firmware_build_directory_is_found_by_its_plain_name(tmp_path, monkeypatch):
    monkeypatch.setattr(hw, "sh", fake_git)
    fd = tmp_path / "OPENBOOT.fd"
    fd.write_bytes(b"a fix-round firmware")
    (tmp_path / "OpenBootHandoff.json").write_text('{"firmware_size": 20}')
    run = a_run(tmp_path / "r", fd=str(fd), fd_ok="standalone-boot fix round 2 firmware")
    run.resolve()
    assert run.res["handoff_sha256"] == hashlib.sha256(b'{"firmware_size": 20}').hexdigest() and run.json.endswith("handoff.json")
    assert run.res["fd_ok"]["reason"] == "standalone-boot fix round 2 firmware"     # the firmware still goes through --fd-ok


def test_the_16cpu_handoff_json_wins_and_no_json_at_all_is_a_usage_error_naming_both(tmp_path, monkeypatch):
    monkeypatch.setattr(hw, "sh", fake_git)
    fd = tmp_path / "OPENBOOT.fd"
    fd.write_bytes(b"fw")
    with pytest.raises(hw.Stop) as e:
        a_run(tmp_path / "r0", fd=str(fd), fd_ok="x").resolve()
    assert e.value.kind == "USAGE" and "OpenBootHandoff.16cpu.json" in e.value.reason and "OpenBootHandoff.json" in e.value.reason
    (tmp_path / "OpenBootHandoff.json").write_text("{\"a\": 1}")
    (tmp_path / "OpenBootHandoff.16cpu.json").write_text("{}")
    run = a_run(tmp_path / "r1", fd=str(fd), fd_ok="x")
    run.resolve()
    assert run.res["handoff_sha256"] == hashlib.sha256(b"{}").hexdigest()


# ------------------------------------------------------------------------------------------------ carrier binding, wait, typo, native-only recovery
def test_send_failure_message_is_a_stop_not_a_typeerror(tmp_path, monkeypatch):
    monkeypatch.setattr(hw, "CARRIER", "rpi")
    monkeypatch.setattr(hw, "carrier_wait", lambda *a, **k: True)
    monkeypatch.setattr(hw, "pixel_stat", lambda: "")
    monkeypatch.setattr(hw, "sh", lambda *a, **k: types.SimpleNamespace(returncode=1, stdout="", stderr="boom"))
    run = a_run(tmp_path / "r", "guest-cmd")
    run.px, run.manifest = str(tmp_path), "m" * 64
    with pytest.raises(hw.Stop) as e:
        run.pixel_send()
    assert "rpi send failed: boom" in str(e.value)


def test_explicit_carrier_never_falls_back(monkeypatch):
    monkeypatch.setattr(hw, "CARRIER", None)
    monkeypatch.setenv("OB_CARRIER", "rpi")
    monkeypatch.setattr(hw, "carrier_status_ok", lambda t: (_ for _ in ()).throw(AssertionError("no probing for an explicit binding")))
    assert hw.carrier_name() == "rpi"
    monkeypatch.setattr(hw, "CARRIER", None)
    monkeypatch.setenv("OB_CARRIER", "pixel")
    assert hw.carrier_name() == "pixel"


def test_carrier_wait_gates_on_status_with_a_ceiling(monkeypatch):
    answers = iter([False, False, True])
    monkeypatch.setattr(hw, "carrier_status_ok", lambda t: next(answers))
    t = [0.0]
    naps = []
    assert hw.carrier_wait("x", ceiling=100, clock=lambda: t[0], nap=lambda d: (naps.append(d), t.__setitem__(0, t[0] + d))) is True
    assert len(naps) == 2
    monkeypatch.setattr(hw, "carrier_status_ok", lambda t: False)
    t[0] = 0.0
    assert hw.carrier_wait("x", ceiling=10, interval=3, clock=lambda: t[0], nap=lambda d: t.__setitem__(0, t[0] + d)) is False


def test_default_carrier_is_rpi_with_no_probing_and_no_pixel_fallback(monkeypatch):
    monkeypatch.delenv("OB_CARRIER", raising=False)
    monkeypatch.setattr(hw, "CARRIER", None)
    monkeypatch.setattr(hw, "carrier_status_ok", lambda t: False)
    monkeypatch.setattr(hw, "pixel_stat_phone", lambda: "px open")
    assert hw.carrier_name() == "rpi"


def test_pixel_send_waits_for_the_rpi_before_the_carrier_step(tmp_path, monkeypatch):
    monkeypatch.setattr(hw, "CARRIER", "rpi")
    monkeypatch.setattr(hw, "carrier_wait", lambda *a, **k: False)
    run = a_run(tmp_path / "r", "guest-cmd")
    with pytest.raises(hw.Stop) as e:
        run.pixel_send()
    assert "rpi carrier" in str(e.value)


def test_an_ans_native_image_refuses_the_firmware_that_predates_its_handoff_record(tmp_path, monkeypatch):
    """oblink-hw2: the teststick stops at `invalid handoff` for an ANS_NATIVE=1 image; the firmware is refused before anything is sent."""
    monkeypatch.setattr(hw, "sh", fake_git)
    fd = tmp_path / "old.fd"
    fd.write_bytes(b"pre ans-native firmware")
    (tmp_path / "OpenBootHandoff.16cpu.json").write_text("{}")
    monkeypatch.setattr(hw, "FDS_BEFORE_ANS", (hashlib.sha256(b"pre ans-native firmware").hexdigest(),))
    monkeypatch.setitem(hw.SAFE_FDS, hashlib.sha256(b"pre ans-native firmware").hexdigest(), "old")
    with pytest.raises(hw.Stop) as e:
        a_run(tmp_path / "r", fd=str(fd), flags="ANS_NATIVE=1 NVME_MED=0").resolve()
    assert e.value.kind == "REFUSED" and "ANS_NATIVE" in e.value.reason and "native-prod" in e.value.reason
    a_run(tmp_path / "r2", fd=str(fd), flags="NVME_MED=1").resolve()          # without the record the old firmware is fine


def test_the_default_firmware_for_ans_native_flags_is_the_native_production_one(tmp_path, monkeypatch):
    monkeypatch.setattr(hw, "sh", fake_git)
    new = tmp_path / "new.fd"
    new.write_bytes(b"ans-native firmware")
    (tmp_path / "OpenBootHandoff.json").write_text("{}")
    monkeypatch.setattr(hw, "FD_ANS", str(new))
    monkeypatch.setitem(hw.SAFE_FDS, hashlib.sha256(b"ans-native firmware").hexdigest(), "new")
    run = a_run(tmp_path / "r", flags="ANS_NATIVE=1")
    run.resolve()
    assert run.res["fd"] == str(new)
