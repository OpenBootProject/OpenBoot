# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Host tests of the rule set after the maintainer's decision of 2026-11-12 (docs/hw-runs-standard.md, "What is refused, what is recorded"): the launcher
forbids what is proved to be able to damage persistent state and records the rest. Build flags are not judged by name (the proofs judge the image),
monitor commands are not on an allowlist (the commands that write persistent state need --persistent-ok), guest command files are not scanned, a
firmware off the list needs --fd-ok, and result.json and the lock say what ran. No hardware, no network, no real git or make.
"""
import fcntl, hashlib, json, os, subprocess

import pytest

import test_hwrun as T

hw = T.hw


def cp(rc=0, out=""):
    return subprocess.CompletedProcess([], rc, out, "")


def a_run(tmp_path, profile="boot", **kw):
    tmp_path.mkdir(parents=True, exist_ok=True)
    return hw.Run(T.args(profile, **kw), link=None, rundir=str(tmp_path))


SHA = "a" * 40


class FakeBuild:
    """`sh` of a launcher that builds: records every command, makes the image and the elf when `make build/...` runs, and answers the proof scripts
    from `verdicts` (name -> (rc, line)); `nm` is what llvm-nm prints."""
    def __init__(self, monkeypatch, tmp_path, verdicts=None, nm="main\nnvme_read\n"):
        self.cmds, self.verdicts, self.nm = [], verdicts or {}, nm
        self.build = tmp_path / "build"
        (self.build / ".git").mkdir(parents=True)
        (self.build / "openboot" / "build").mkdir(parents=True)
        monkeypatch.setattr(hw, "BUILD", str(self.build))
        monkeypatch.setattr(hw, "HWDIR", str(tmp_path / "hw"))
        monkeypatch.setattr(hw, "sh", self.sh)

    def sh(self, cmd, **kw):
        self.cmds.append(cmd)
        if isinstance(cmd, str):
            return cp(0)
        if cmd[0] == "git":
            return cp(0, SHA + "\n") if "rev-parse" in cmd else cp(1 if "merge-base" in cmd else 0)
        if cmd[0] == "make":
            if "build/openboot.bin" in cmd:
                (self.build / "openboot" / "build" / "openboot-raw.elf").write_bytes(b"elf")
                (self.build / "openboot" / "build" / "openboot.bin").write_bytes(b"image")
            return cp(0)
        if cmd[0] == "llvm-nm":
            return cp(0, self.nm)
        if cmd[0] == "bash":
            for name, line in (("check_nvme_nowrite", "check_nvme_nowrite: PASS"), ("nowrite_proof", "nowrite-proof: PASS"),
                               ("check_image_layout", "check_image_layout: PASS")):
                if name in cmd[1]:
                    rc, line = self.verdicts.get(name, (0, line))
                    return cp(rc, line + "\n")
        return cp(0)

    def make_lines(self):
        return [c for c in self.cmds if not isinstance(c, str) and c[0] == "make"]


def built_run(monkeypatch, tmp_path, flags="", **fb):
    fake = FakeBuild(monkeypatch, tmp_path, **fb)
    run = a_run(tmp_path / "run", "probe", flags=flags)
    run.resolve()
    return run, fake


# ------------------------------------------------------------------------------------------------ 1. build flags
@pytest.mark.parametrize("flags", ["NVME_NO_WRITE=0", "NVME_REHEARSAL=1", "NVME_WRITE_GATE=x", "NVME_GPT_POLICY=validate", "EL2_REHEARSAL=1",
                                    "CPUSPEED_EXT=1", "SHELL=sh", "MAKEFLAGS=x", "CC=cc", "CFLAGS=-O0", "PATH=x", "NVME_NO_WRITE=0 NVME_MED_FAULT=1"])
def test_flags_that_were_refused_by_name_are_now_parsed(flags):
    assert hw.parse_flags(flags) == flags.split()


@pytest.mark.parametrize("flags", ["X=1;touch", "X=$(id)", "X=a/b", "X=`id`", "-j1", "foo", "nvme_med=1", "NVME_NO_WRITE:=0", "X='a b'"])
def test_flags_that_are_not_plain_name_value_are_still_refused(flags):
    with pytest.raises(hw.Stop) as e:
        hw.parse_flags(flags)
    assert e.value.kind == "REFUSED"


def test_the_flags_reach_the_make_command_line_unjudged(monkeypatch, tmp_path):
    run, fake = built_run(monkeypatch, tmp_path, "OB_PROFILE=gate CPUSPEED_EXT=1 CC=cc")
    assert run.flag_list == hw.BASE_FLAGS.split() + ["OB_PROFILE=gate", "CPUSPEED_EXT=1", "CC=cc"]
    run.build()
    assert fake.make_lines() and all("OB_PROFILE=gate" in c and "CPUSPEED_EXT=1" in c for c in fake.make_lines())


def test_a_clean_image_of_unusual_flags_is_proved_and_cached(monkeypatch, tmp_path):
    run, fake = built_run(monkeypatch, tmp_path, "NVME_MED_FAULT=1")
    run.build()
    p = json.load(open(os.path.join(os.path.dirname(run.img), "proofs.json")))
    assert p["flags"] == run.flags and p["no_rehearsal"] is True and all(" PASS" in p[k] for k in hw.PROOFS)


@pytest.mark.parametrize("proof,line", [("check_nvme_nowrite", "check_nvme_nowrite: FAIL a write opcode is linked"),
                                         ("nowrite_proof", "nowrite-proof: FAIL cmp differs"),
                                         ("check_image_layout", "check_image_layout: FAIL overlap")])
def test_a_proof_refuses_an_image_a_flag_made_writable(monkeypatch, tmp_path, proof, line):
    run, fake = built_run(monkeypatch, tmp_path, "OB_PROFILE=gate", verdicts={proof: (1, line)})
    with pytest.raises(hw.Stop) as e:
        run.build()
    assert e.value.kind == "REFUSED" and proof in e.value.reason and "FAIL" in e.value.reason
    assert not any(p.name == "proofs.json" for p in (tmp_path / "hw").rglob("*"))      # nothing is cached for it


def test_a_proof_without_a_pass_line_refuses_too(monkeypatch, tmp_path):
    run, _ = built_run(monkeypatch, tmp_path, "OB_PROFILE=gate", verdicts={"nowrite_proof": (0, "nothing useful")})
    with pytest.raises(hw.Stop) as e:
        run.build()
    assert e.value.kind == "REFUSED" and "nowrite_proof" in e.value.reason


def test_a_rehearsal_image_is_refused_whatever_flag_made_it(monkeypatch, tmp_path):
    run, _ = built_run(monkeypatch, tmp_path, "NVME_REHEARSAL=1", nm="main\nmed_reh_write\n")
    with pytest.raises(hw.Stop) as e:
        run.build()
    assert e.value.kind == "REFUSED" and "REHEARSAL" in e.value.reason


def test_nvme_variables_in_the_callers_environment_are_refused():
    with pytest.raises(hw.Stop) as e:
        hw.check_caller_env({"PATH": "/usr/bin", "NVME_REHEARSAL": "1"})
    assert e.value.kind == "REFUSED" and "NVME_REHEARSAL" in e.value.reason
    hw.check_caller_env({"PATH": "/usr/bin", "MAKEFLAGS": "x", "NVME": "1"})     # only NVME_* names; the build env drops the rest anyway


def test_resolve_refuses_the_environment_before_anything_is_built(monkeypatch, tmp_path):
    FakeBuild(monkeypatch, tmp_path)
    monkeypatch.setenv("NVME_NO_WRITE", "0")
    with pytest.raises(hw.Stop) as e:
        a_run(tmp_path / "run", "probe").resolve()
    assert e.value.kind == "REFUSED"


def test_the_build_still_runs_in_the_whitelisted_environment(monkeypatch):
    for k in ("NVME_REHEARSAL", "MAKEFLAGS", "USBPT", "CC"):
        monkeypatch.setenv(k, "1")
    assert set(hw.build_env()) <= set(hw.ENV_KEEP)


# ------------------------------------------------------------------------------------------------ 2. monitor commands
OPEN_CMDS = ["info", "nvme", "cpuperf", "cpuperf set 3 4000", "rd8 0x1000", "rd64 0x10bd15f0000", "wr 0 1", "wr32 0x1000 2", "wr64 0x1 0x2",
             "call 0x1000", "call 0x1000 1 2 3 -t 500", "payload run 0x100", "alloc 64", "free 0x100", "reboot", "usb reset", "log clear",
             "smp start", "input inject key a tap", "uefi prepare zc=0", "carveout-probe 0 68", "execpool", "el1probe", "test hang-main", "log", "log 4096",
             "nvram", "bootvol", "altboot", "nvram show", "mbox 0x1 0x2", "pstate 5", "crc32 0x1000 16", "pmu errcount", "PMU ERRCOUNT", "hpm"]


@pytest.mark.parametrize("cmd", OPEN_CMDS)
def test_monitor_commands_that_were_refused_now_pass(cmd):
    assert hw.mon_syntax(cmd) is None
    assert hw.persistent_reason(cmd) is None


PERSISTENT = ["log sync", "log sync 1700000000", "altboot 0x12ab", "altboot token", "nvram set boot-args x", "nvram delete x", "nvram write 1 2",
              "bootvol set 1", "bootvol write", "nor write 0x0 1", "nor erase 0x1000", "spi write 0 1", "spi program 0", "qspi erase 0", "flash write 0 1",
              "pmu write 0x1 2", "pmu set scratch 1", "pmu errcount 0", "pmu errcount reset", "pmu reset errcount", "pmurtc write 1", "rtc set 100", "scratch write 0 1",
              "settings set autoboot 1",
              "ob-settings set boot-menu 0", "lifeline sync", "gpt write 0 1", "disk write 0 1", "LOG SYNC", "NVRAM SET x y"]


@pytest.mark.parametrize("cmd", PERSISTENT)
def test_each_persistent_writer_is_named(cmd):
    assert hw.mon_syntax(cmd) is None
    assert hw.persistent_reason(cmd)


@pytest.mark.parametrize("cmd", PERSISTENT)
def test_each_persistent_writer_is_refused_without_the_switch(monkeypatch, tmp_path, cmd):
    FakeBuild(monkeypatch, tmp_path)
    for field in ("mon", "mon_after", "health_extra"):
        with pytest.raises(hw.Stop) as e:
            a_run(tmp_path / field, "probe", **{field: ["info", cmd]}).resolve()
        assert e.value.kind == "REFUSED" and "--persistent-ok" in e.value.reason and cmd.split()[0].lower() in e.value.reason.lower()


@pytest.mark.parametrize("cmd", PERSISTENT)
def test_each_persistent_writer_is_accepted_and_recorded_with_the_switch(monkeypatch, tmp_path, cmd):
    FakeBuild(monkeypatch, tmp_path)
    run = a_run(tmp_path / "r", "probe", mon=["info", cmd], persistent_ok="maintainer approved the one-shot altboot test, 2026-11-12")
    run.resolve()
    rec = run.res["persistent_ok"]
    assert rec["reason"].startswith("maintainer approved") and rec["commands"] == [cmd]


def test_the_switch_needs_a_reason(monkeypatch, tmp_path):
    FakeBuild(monkeypatch, tmp_path)
    for reason in ("", "   "):
        with pytest.raises(hw.Stop) as e:
            a_run(tmp_path / ("r" + str(len(reason))), "probe", mon=["log sync"], persistent_ok=reason).resolve()
        assert e.value.kind == "REFUSED"


def test_the_switch_without_a_persistent_command_is_recorded_as_unused(monkeypatch, tmp_path):
    FakeBuild(monkeypatch, tmp_path)
    run = a_run(tmp_path / "r", "probe", mon=["info"], persistent_ok="just in case")
    run.resolve()
    assert run.res["persistent_ok"] == {"reason": "just in case", "commands": []}


def test_without_the_switch_the_result_says_none_was_used(monkeypatch, tmp_path):
    FakeBuild(monkeypatch, tmp_path)
    run = a_run(tmp_path / "r", "probe", mon=["wr32 0x1 2"])
    run.resolve()
    assert run.res["persistent_ok"] is None


@pytest.mark.parametrize("cmd", ["info\nlog sync", "info\r", "info\tnvme", "info\x00", "log  sync", " info", "info ", "info\x7f", "infö", "info nvme",
                                 "x" * 160, "", " "])
def test_a_monitor_line_is_one_command_of_printable_words(cmd):
    assert hw.mon_syntax(cmd)


def test_a_second_command_cannot_ride_inside_one(monkeypatch, tmp_path, capsys):
    """`;` splits the caller's list into separate commands (each classified); a newline or tab cannot join two."""
    FakeBuild(monkeypatch, tmp_path)
    with pytest.raises(SystemExit) as e:
        hw.main(["probe", "--ref", "x", "--label", "t", "--mon", "info\nlog sync", "--dry-run"])
    assert e.value.code == 2 and "info\\nlog sync" in capsys.readouterr().err
    assert hw.split_cmds("info; log sync ;; nvme") == ["info", "log sync", "nvme"]
    run = a_run(tmp_path / "r", "probe", mon=hw.split_cmds("info; log sync"))
    with pytest.raises(hw.Stop) as e:
        run.resolve()
    assert e.value.kind == "REFUSED"


def test_monitor_commands_are_recorded_as_named_and_as_sent(monkeypatch, tmp_path):
    FakeBuild(monkeypatch, tmp_path)
    run = a_run(tmp_path / "r", "probe", mon=["cpuperf", "wr32 0x1 2"], mon_after=["rd8 0x1"], health_extra=["el2"], persistent_ok=None)
    run.resolve()
    named = run.res["monitor_commands"]["caller"]
    assert [(c["phase"], c["cmd"]) for c in named] == [("mon", "cpuperf"), ("mon", "wr32 0x1 2"), ("mon_after", "rd8 0x1"), ("health_extra", "el2")]


def test_every_monitor_read_the_run_sends_is_counted(tmp_path):
    link = T.ReplayLink(T.console("good"), T.healthy(kernel_at=1e9, launched=False))
    run = T.TRun(T.args("probe", mon=["info", "nvme"]), link=link, rundir=str(tmp_path))
    run.run()
    res = json.load(open(tmp_path / "result.json"))
    sent = res["monitor_commands"]["launcher"]
    assert sent["info"] >= 2 and sent["nvme"] >= 2 and sum(v for k, v in sent.items() if k != "reboot") == res["monitor_reads"]


# ------------------------------------------------------------------------------------------------ 3. guest commands
def test_guest_command_text_is_not_scanned(tmp_path):
    cmd = tmp_path / "c.cmd"
    lines = ["@echo off", "reg query HKLM\\SOFTWARE\\Microsoft\\Windows /s", "format x: /q", "echo clean | diskpart", "del y.txt", "bcdedit /enum",
             "copy a b", "wpeutil reboot", "exit /b 0"]
    cmd.write_text("\n".join(lines) + "\n")
    run = a_run(tmp_path / "r", "guest-cmd", cmd=str(cmd))
    run.package()
    sent = open(os.path.join(run.px, "hwrun", "cmd.cmd"), newline="").read().replace("\r\n", "\n").split("\n")
    assert sent[:len(lines)] == lines


def test_guest_deny_is_gone():
    assert not hasattr(hw, "GUEST_DENY") and not hasattr(hw, "guest_line_refused")


def test_bench_arguments_are_still_plain_words_only():
    assert "exit /b 0" in hw.bench_cmd("--phase seq --seq-size 256; --out write", "931 GB")      # a word the old list refused: it is an rdbench argument
    for b in ("--phase seq & format c:", "x | diskpart", "--phase seq > x", "a%b", "a\nb"):
        with pytest.raises(hw.Stop) as e:
            hw.bench_cmd(b, "931 GB")
        assert e.value.kind == "REFUSED"


@pytest.mark.parametrize("sub,name", [(lambda s: s.replace(" wr=0", " wr=1"), "wr=0"), (lambda s: s.replace(" refused=0 adm", " refused=3 adm"), "refused=0"),
                                      (lambda s: s.replace(" bad_op=0", ""), "bad_op=0")])
def test_the_guest_verdict_still_fails_on_a_refused_or_written_block(tmp_path, sub, name):
    lines = T.console("good")
    ebs = T.at(lines, "ExitBootServices -> Success")
    base = T.healthy(kernel_at=ebs + 0.5, kbd_at=ebs + 3.5)

    def mon(t, cmd, link):
        out = base(t, cmd, link)
        return sub(out) if cmd == "nvme" else out
    res, _, _ = T.replay(tmp_path, "guest-cmd", lines, mon, screen=T.guest_screens(ebs + 65), cls=T.GuestOk)
    assert res["verdict"] == "FAILED" and name in res["reason"]


# ------------------------------------------------------------------------------------------------ 4. firmware
def fd_world(tmp_path, monkeypatch, content=b"a firmware nobody listed"):
    FakeBuild(monkeypatch, tmp_path)
    fd = tmp_path / "fw" / "new.fd"
    fd.parent.mkdir()
    fd.write_bytes(content)
    (fd.parent / "OpenBootHandoff.16cpu.json").write_text("{}")
    return fd


def test_an_unlisted_firmware_is_refused_without_fd_ok(tmp_path, monkeypatch):
    fd = fd_world(tmp_path, monkeypatch)
    with pytest.raises(hw.Stop) as e:
        a_run(tmp_path / "r", fd=str(fd)).resolve()
    assert e.value.kind == "REFUSED" and "--fd-ok" in e.value.reason and "SAFE_FDS" in e.value.reason


def test_an_unlisted_firmware_runs_with_fd_ok_and_is_recorded(tmp_path, monkeypatch):
    fd = fd_world(tmp_path, monkeypatch)
    run = a_run(tmp_path / "r", fd=str(fd), fd_ok="built from main 41dfb02 with the CPUSPEED v2 validator; no generic boot option")
    run.resolve()
    h = hashlib.sha256(b"a firmware nobody listed").hexdigest()
    assert run.res["fd_ok"] == {"path": str(fd), "sha256": h, "reason": "built from main 41dfb02 with the CPUSPEED v2 validator; no generic boot option",
                                "listed": False}
    assert hw.sha256(run.fd) == h and run.fd != str(fd)         # the copy is what is hashed and sent


def test_fd_ok_needs_a_reason_and_a_firmware(tmp_path, monkeypatch, capsys):
    fd = fd_world(tmp_path, monkeypatch)
    with pytest.raises(hw.Stop) as e:
        a_run(tmp_path / "r", fd=str(fd), fd_ok="  ").resolve()
    assert e.value.kind == "REFUSED"
    with pytest.raises(SystemExit) as e:
        hw.main(["boot", "--ref", "x", "--label", "t", "--fd-ok", "why", "--dry-run"])
    assert e.value.code == 2 and "--fd-ok needs --fd" in capsys.readouterr().err


def test_a_listed_firmware_with_fd_ok_is_recorded_as_listed(tmp_path, monkeypatch):
    fd = fd_world(tmp_path, monkeypatch, b"allowed firmware")
    monkeypatch.setitem(hw.SAFE_FDS, hashlib.sha256(b"allowed firmware").hexdigest(), "test")
    run = a_run(tmp_path / "r", fd=str(fd), fd_ok="belt and braces")
    run.resolve()
    assert run.res["fd_ok"]["listed"] is True
    run = a_run(tmp_path / "r2", fd=str(fd))
    run.resolve()
    assert run.res["fd_ok"] is None


def test_the_fd_ok_firmware_is_uploaded_and_the_upload_check_agrees(tmp_path, monkeypatch):
    fd = fd_world(tmp_path, monkeypatch)
    run = a_run(tmp_path / "r", fd=str(fd), fd_ok="reason")
    run.resolve()
    run.img = str(tmp_path / "img")
    (tmp_path / "img").write_bytes(b"i")
    run.proofs = {"bin": hashlib.sha256(b"i").hexdigest()}

    class Went(Exception):
        pass
    monkeypatch.setattr(hw, "sh", lambda *a, **k: (_ for _ in ()).throw(Went()))
    with pytest.raises(Went):                                    # it got as far as the ssh to the M1: no REFUSED at the upload check
        run.m1_prepare()


def test_a_fd_ok_firmware_that_boots_the_internal_esp_still_aborts(tmp_path):
    lines = T.console("internal-esp")
    res, link, _ = T.replay(tmp_path, "boot", lines, T.healthy(kernel_at=1e9, launched=True), fd_ok="reason")
    assert (res["verdict"], res["exit_code"]) == ("ABORTED", 11)


def test_the_safe_list_is_unchanged():
    assert set(hw.SAFE_FDS.values()) == {"OPENBOOT.16cpu.teststick.fd", "OPENBOOT.16cpu.cpuspeed-teststick.fd", "OPENBOOT.native-prod-a48568f8.fd"}


# ------------------------------------------------------------------------------------------------ 5. what is recorded
def test_the_result_names_the_launcher_the_flags_and_the_commands(monkeypatch, tmp_path):
    FakeBuild(monkeypatch, tmp_path)
    run = a_run(tmp_path / "r", "probe", flags="OB_PROFILE=gate CPUSPEED_EXT=1", mon=["cpuperf", "log sync"], persistent_ok="r", dry_run=True)
    assert run.run() == 0                                      # the fake proofs pass; the run is a dry run
    res = json.load(open(tmp_path / "r" / "result.json"))
    assert res["launcher"] == {"realpath": os.path.realpath(hw.__file__), "sha256": hw.sha256(hw.__file__)}
    assert res["flag_list"] == hw.BASE_FLAGS.split() + ["OB_PROFILE=gate", "CPUSPEED_EXT=1"]
    assert res["caller_flags"] == ["OB_PROFILE=gate", "CPUSPEED_EXT=1"]
    assert [c["cmd"] for c in res["monitor_commands"]["caller"]] == ["cpuperf", "log sync"]
    assert res["persistent_ok"] == {"reason": "r", "commands": ["log sync"]}
    assert res["fd_ok"] is None


def test_a_refused_run_still_has_its_record(monkeypatch, tmp_path):
    FakeBuild(monkeypatch, tmp_path)
    run = a_run(tmp_path / "r", "probe", mon=["nvram set x y"])
    assert run.run() == 3
    res = json.load(open(tmp_path / "r" / "result.json"))
    assert res["verdict"] == "REFUSED" and res["launcher"]["sha256"] == hw.sha256(hw.__file__)
    assert "--persistent-ok" in res["reason"]


def test_the_lock_holds_the_record_of_the_run_that_has_it(monkeypatch, tmp_path):
    lock = tmp_path / "dut-hw.lock"
    monkeypatch.setattr(hw, "LOCK", str(lock))
    FakeBuild(monkeypatch, tmp_path)
    run = a_run(tmp_path / "r", "probe", flags="CPUSPEED_EXT=1", mon=["log sync"], persistent_ok="because")
    run.resolve()
    run.take_lock()
    rec = json.loads(lock.read_text())
    assert rec["label"] == "t" and rec["pid"] == os.getpid() and rec["launcher"]["realpath"] == os.path.realpath(hw.__file__)
    assert rec["launcher"]["sha256"] == hw.sha256(hw.__file__) and "CPUSPEED_EXT=1" in rec["flag_list"]
    assert [c["cmd"] for c in rec["monitor_commands"]["caller"]] == ["log sync"] and rec["persistent_ok"]["reason"] == "because"
    run.teardown("OK", "")


def test_a_waiting_run_does_not_blank_the_record_of_the_holder(monkeypatch, tmp_path):
    lock = tmp_path / "dut-hw.lock"
    monkeypatch.setattr(hw, "LOCK", str(lock))
    holder = open(lock, "a")
    fcntl.flock(holder, fcntl.LOCK_EX)
    holder.write('{"label": "holder"}')
    holder.flush()
    run = a_run(tmp_path / "r", "probe", lock_wait=1)
    with pytest.raises(hw.Stop):
        run.take_lock()
    assert lock.read_text() == '{"label": "holder"}'


# ------------------------------------------------------------------------------------------------ 6. review of the open rules (2026-11-12)
@pytest.mark.parametrize("cmd", ["info\n", "log sync\n", "info\n\n"])
def test_a_trailing_newline_is_not_one_command_of_printable_words(cmd):
    assert hw.mon_syntax(cmd)           # `$` of a regex matches before a final newline: the line must not end in one


@pytest.mark.parametrize("cmd", ["anvram write 1", "eeprom write 0 1", "efuse burn 1", "fuse set 1", "otp write 1", "nvmem write 0 1"])
def test_more_stores_that_keep_their_bytes_are_persistent_namespaces(cmd):
    assert hw.mon_syntax(cmd) is None and hw.persistent_reason(cmd)
    assert hw.persistent_reason(cmd.split()[0] + " show") is None


class EnvFake(FakeBuild):
    """FakeBuild that also keeps the environment every command ran in and whether the build outputs existed when `make` ran."""
    def __init__(self, *a, make_makes=True, **k):
        super().__init__(*a, **k)
        self.envs, self.make_makes, self.outputs_at_make = [], make_makes, []

    def sh(self, cmd, **kw):
        if not isinstance(cmd, str):
            self.envs.append((cmd[0], kw.get("env")))
        if not isinstance(cmd, str) and cmd[0] == "make":
            out = self.build / "openboot" / "build"
            self.outputs_at_make.append(sorted(p.name for p in out.iterdir()))
            if not self.make_makes:
                return cp(0)
        return super().sh(cmd, **kw)


def test_no_build_flag_reaches_a_proof_or_the_rehearsal_check(monkeypatch, tmp_path):
    """The proofs judge the image in the whitelisted environment and nothing of --flags: a flag cannot repoint a tool (LLVM_NM=true, CC=...) of them."""
    fake = EnvFake(monkeypatch, tmp_path)
    run = a_run(tmp_path / "run", "probe", flags="LLVM_NM=true LLVM_OBJDUMP=true LLVM_OBJCOPY=true CC=true SHELL=true NVME_GATE=0 IMAGE_LAYOUT_GATE=0")
    run.resolve()
    run.build()
    judged = [(c, e) for c, e in fake.envs if c in ("bash", "llvm-nm")]
    assert len(judged) >= 4 and all(e is not None for _, e in judged)
    allowed = set(hw.ENV_KEEP) | {"NVME_GATE", "NVME_NOWRITE_ELF", "IMAGE_LAYOUT_GATE", "IMAGE_LAYOUT_ELF"}
    for c, e in judged:
        assert set(e) <= allowed
        assert e.get("LLVM_NM") != "true" and e.get("LLVM_OBJDUMP") != "true" and e.get("LLVM_OBJCOPY") != "true"
        assert e.get("NVME_GATE", "1") == "1" and e.get("IMAGE_LAYOUT_GATE", "1") == "1"      # the launcher's value, not the flag's


def test_the_image_of_an_earlier_build_is_not_there_when_make_runs(monkeypatch, tmp_path):
    fake = EnvFake(monkeypatch, tmp_path)
    out = fake.build / "openboot" / "build"
    (out / "openboot-raw.elf").write_bytes(b"stale elf of another build")
    (out / "openboot.bin").write_bytes(b"stale image of another build")
    run = a_run(tmp_path / "run", "probe")
    run.resolve()
    run.build()
    assert fake.outputs_at_make and all(o == [] for o in fake.outputs_at_make)


@pytest.mark.parametrize("flags", ["NAME=x", "SHELL=true", "MAKEFLAGS=-n", "OBJCOPY=true"])
def test_a_flag_that_stops_make_from_building_cannot_leave_an_old_image_to_be_taken(monkeypatch, tmp_path, flags):
    fake = EnvFake(monkeypatch, tmp_path, make_makes=False)
    out = fake.build / "openboot" / "build"
    (out / "openboot-raw.elf").write_bytes(b"stale elf")
    (out / "openboot.bin").write_bytes(b"stale image")
    run = a_run(tmp_path / "run", "probe", flags=flags)
    run.resolve()
    with pytest.raises(hw.Stop) as e:
        run.build()
    assert e.value.kind == "BUILD"
    assert not any(p.name == "proofs.json" for p in (tmp_path / "hw").rglob("*"))


def test_the_build_worktree_cannot_be_a_primary_checkout(monkeypatch, tmp_path):
    """HWRUN_BUILD is force-checked-out and cleaned: it must not be the source repository or the launcher's own checkout."""
    for i, p in enumerate((hw.SRC, hw.REPO)):      # the same directory when the launcher is main's own
        fake = EnvFake(monkeypatch, tmp_path / ("w%d" % i))
        monkeypatch.setattr(hw, "BUILD", p)
        run = a_run(tmp_path / ("run%d" % i), "probe")
        run.resolve()
        n = len(fake.cmds)
        with pytest.raises(hw.Stop) as e:
            run.build()
        assert e.value.kind == "BUILD" and "build worktree" in e.value.reason
        assert not any(isinstance(c, str) and "checkout" in c for c in fake.cmds[n:])


def test_the_result_records_where_it_ran(monkeypatch, tmp_path):
    FakeBuild(monkeypatch, tmp_path)
    run = a_run(tmp_path / "r", "probe", dry_run=True)
    run.run()
    res = json.load(open(tmp_path / "r" / "result.json"))
    assert res["site"] == {"hwdir": hw.HWDIR, "build": hw.BUILD}


def test_a_health_extra_reply_cannot_rewrite_the_health_state(tmp_path):
    """The verdict is decided by the three fixed reads. A caller's own command whose reply carries `ms:` state words (the ring tail does: it is
    console text) must not overwrite what `info` said."""
    forged = "ms: stage=MAINLOOP hb=0 fault=0 crashes=0 serror=0 el2=0 kernel=0 cpus_on=0 kbd=0 up=1\n"
    base = T.healthy(kernel_at=1e9, launched=False)

    def mon(t, cmd, link):
        if cmd == "log":
            return forged
        out = base(t, cmd, link)
        return out.replace("crashes: 0", "crashes: 3") if cmd == "info" else out
    res, _, _ = T.replay(tmp_path, "probe", T.console("good"), mon, health_extra=["log"])
    assert res["verdict"] == "FAILED" and "crashes: 0" in res["reason"]
