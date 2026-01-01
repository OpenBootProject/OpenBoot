# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Host tests of the held mode of tools/hw-run: images of the standalone-boot branch stop in the debug proxy after the chainload and wait for
`obhold.py resume` (arm before the chainload, resume after it). The launcher drives that with the obhold tool of the ref under test, then goes on
with the normal profile; two data-driven expectations ("menu, nothing starts" and "named target absent: BOOT_FAIL") judge the negative gates.
No hardware, no network, no real git or make.
"""
import hashlib, json, os, pathlib, re, subprocess

import pytest

import test_hwrun as T

hw, m1 = T.hw, T.m1
REF = T.FIX / "held-ref"          # tools/host/obhold.py and chainplan.py of branch fix/standalone-boot-final-review at 9f9a65e
SHA = "9f9a65e" + "0" * 33


def ref_blob(path):
    p = REF / path
    return p.read_bytes() if p.is_file() else None


class HRun(T.TRun):
    """TRun (git, make, flock, ssh replaced) plus the held steps that read the ref and the image."""
    capable = True

    def resolve(self):
        super().resolve()
        self.flag_list = hw.BASE_FLAGS.split() + hw.parse_flags(self.a.flags)
        self.res["flag_list"] = self.flag_list
        self.check_monitor()
        self.parse_held_args()
        if self.resume is not None and "--fd-staged" in self.resume["args"] and self.fd is None:
            self.fd = "fd"
            self.json = str(pathlib.Path(self.dir) / "handoff.json")
            json.dump({"firmware_base": 0x10110000000, "firmware_size": 0x800000, "firmware_entry": 0x10110011800,
                       "fv_base": 0x10110020000, "fv_size": 0x7e0000}, open(self.json, "w"))

    def fetch_hold_files(self):
        return hw.hold_files(ref_blob)

    def image_hold_capable(self):
        return self.capable

    def ref_makefile(self):
        return None

    def m1_prepare(self):
        super().m1_prepare()
        self.blob.pop(None, None)          # TRun maps a probe's missing handoff json to None
        for p in (self.held or {}).get("files", {}).values():
            self.blob[p] = "m1:" + os.path.basename(p)


def hargs(profile, **kw):
    d = dict(held="on", resume_args=None, expect=None)
    d.update(kw)
    return T.args(profile, **d)


def hreplay(tmp_path, profile, lines, monitor, cls=HRun, link_cls=T.ReplayLink, screen=None, cut=None, **kw):
    link = link_cls(lines, monitor, screen, cut)
    tmp_path.mkdir(parents=True, exist_ok=True)
    run = cls(hargs(profile, **kw), link=link, rundir=str(tmp_path))
    code = run.run()
    res = json.load(open(tmp_path / "result.json"))
    assert res["exit_code"] == code
    return res, link, run


def chain_kw(link):
    return next(k for _, op, k in link.requests if op == "chain")


# ------------------------------------------------------------------------------------------------ consoles and monitors of a held boot
HOLD = "[uptime 1.0] hold: plug=? reset=58 token=390 verdict=held"
MENU_CON = [(0.5, "[uptime 0.5] openboot 9f9a65e"), (1.0, HOLD), (3.0, "[uptime 3.0] fd: source=staged rc=ok crc=0x38a0ddd1"),
            (13.0, "[uptime 13.0] boot: policy menu code=0 why=3")]
ABSENT_CON = [(0.5, "[uptime 0.5] openboot 9f9a65e"), (1.0, HOLD), (3.0, "[uptime 3.0] fd: source=staged rc=ok crc=0x38a0ddd1"),
              (20.0, "[uptime 20.0] uefi: ram: window [10110000000, +800000) 128 MiB"),
              (20.5, "[uptime 20.5] uefi: el1 under el2, el2=10bc0000000 pcs=1 policy=2"),
              (21.0, "[uptime 21.0] uefi: jumping to 0x10110011800"),
              (30.0, "[1970-01-01 00:00:30] OpenBoot BDS: no bootable UEFI image was started"),
              (31.0, "[uptime 31.0] boot: FAIL E3 firmware: nothing started")]


def held_mon(nvme_state="off", **kw):
    """healthy() with the internal disk's S1 state of the held menu (never brought up) or whatever is given."""
    base = T.healthy(kernel_at=1e9, **kw)

    def monitor(t, cmd, link):
        text = base(t, cmd, link)
        if cmd == "nvme":
            text = text.replace("s1 state=up", "s1 state=%s" % nvme_state)
            if nvme_state == "off":
                text = re.sub(r"rd=\d+ bytes=\d+", "rd=0 bytes=0", text)
        return text
    return monitor


# ------------------------------------------------------------------------------------------------ the resume arguments
def test_none_of_the_obhold_options_of_the_ref_writes_persistent_state():
    """Audit of tools/host/obhold.py at 9f9a65e: arm sends proxy NOPs, resume sends P_OB_RESUME(flags). The flags only steer the boot policy."""
    src = (REF / "tools/host/obhold.py").read_text()
    assert sorted(set(re.findall(r'add_argument\("(--[a-z-]+)"', src))) == ["--fd-staged", "--no-autoboot", "--target", "--timeout"]
    assert "P_OB_RESUME" in src and src.count("p.request(") == 1


# ------------------------------------------------------------------------------------------------ the obhold tool comes from the ref
def test_the_blob_is_read_with_git_show_of_the_run_sha(monkeypatch):
    seen = []

    def fake(cmd, **kw):
        seen.append(cmd)
        return subprocess.CompletedProcess(cmd, 0, b"data", b"")
    monkeypatch.setattr(hw.subprocess, "run", fake)
    assert hw.git_blob("a" * 40, "tools/host/obhold.py") == b"data"
    assert seen == [["git", "-C", hw.SRC, "show", "a" * 40 + ":tools/host/obhold.py"]]
    monkeypatch.setattr(hw.subprocess, "run", lambda cmd, **kw: subprocess.CompletedProcess(cmd, 128, b"", b"fatal"))
    assert hw.git_blob("a" * 40, "x") is None


# ------------------------------------------------------------------------------------------------ is the image held? auto-detect
# ------------------------------------------------------------------------------------------------ persistent state
def test_the_monitor_writers_of_the_branch_are_persistent_too():
    for c in ("obset ob-autoboot 0 0x1234", "altboot 0xabcd", "obset ob-default -d"):
        assert hw.persistent_reason(c)
    for c in ("obset", "nvram", "altboot", "fd", "ms", "log"):
        assert hw.persistent_reason(c) is None


# ------------------------------------------------------------------------------------------------ the arguments consistency (resolve)
# ------------------------------------------------------------------------------------------------ expectations as data
@pytest.mark.parametrize("name,line", [("menu", "boot: policy menu code=0 why=3"), ("menu", "[uptime 13.0] boot: policy menu code=0 why=1"),
                                        ("target-absent", "[uptime 31.0] boot: FAIL E3 firmware: nothing started")])
def test_the_required_lines_match_the_images_text(name, line):
    assert any(re.search(rx, line) for _, rx in hw.EXPECT[name]["required"])


@pytest.mark.parametrize("name,line", [
    ("menu", "[uptime 13.0] boot: policy menu code=6 why=0"),                                   # NO_FD: the policy has no firmware: not the menu the gate wants
    ("menu", "uefi: ram: window [10110000000, +800000) 128 MiB"), ("menu", "monitor: launching entry=0x10110011800"),
    ("menu", "uefi: jumping to 0x10110011800"), ("menu", "boot: policy autoboot target=2"), ("menu", "boot: autoboot target=2 fd=10110000000"),
    ("menu", "uefi: el1 under el2, el2=1 pcs=1 policy=2"), ("menu", "3rd party image[0] can be loaded after EndOfDxe: PciRoot(0x0)"),
    ("menu", "ExitBootServices -> Success"), ("menu", "boot: FAIL E6 embedded FD bad"),
    ("target-absent", "ExitBootServices -> Success"), ("target-absent", "Process PlatformRecovery0000 (Default PlatformRecovery)"),
    ("target-absent", "3rd party image[0] can be loaded after EndOfDxe: PciRoot(0x0)/USB(0x0,0x0)/HD(2,GPT,1)")])
def test_the_forbidden_or_unmet_lines(name, line):
    e = hw.EXPECT[name]
    assert any(re.search(rx, line) for _, rx in e["forbidden"]) or not any(re.search(rx, line) for _, rx in e["required"])


def seen_of(*names):
    return {n: (1.0, "line of " + n) for n in names}


def test_judge_menu():
    ok, rep = hw.judge_expectation("menu", seen_of("req:policy-menu"), {"nvme_state": "off", "stage": "MAINLOOP", "rd_bytes": 0})
    assert ok and rep["problems"] == [] and rep["required"]["policy-menu"]["seen"] is True
    ok, rep = hw.judge_expectation("menu", {}, {"nvme_state": "off", "stage": "MAINLOOP"})
    assert not ok and "policy-menu" in " ".join(rep["problems"])
    ok, rep = hw.judge_expectation("menu", seen_of("req:policy-menu", "forb:launch"), {"nvme_state": "off", "stage": "MAINLOOP"})
    assert not ok and rep["forbidden"]["launch"]["seen"] is True
    ok, rep = hw.judge_expectation("menu", seen_of("req:policy-menu"), {"nvme_state": "up", "stage": "MAINLOOP"})
    assert not ok and "nvme_state" in " ".join(rep["problems"])
    ok, rep = hw.judge_expectation("menu", seen_of("req:policy-menu"), {"nvme_state": "off", "stage": "IN_UEFI"})
    assert not ok and "stage" in " ".join(rep["problems"])
    ok, rep = hw.judge_expectation("menu", seen_of("req:policy-menu"), {"stage": "MAINLOOP"})
    assert not ok and "nvme_state" in " ".join(rep["problems"])                         # a missing reading is not a pass


def test_judge_target_absent():
    st = {"stage": "PARKED", "rd_bytes": 565248}
    ok, rep = hw.judge_expectation("target-absent", seen_of("req:boot-fail"), st)
    assert ok, rep
    ok, rep = hw.judge_expectation("target-absent", seen_of("req:boot-fail", "forb:kernel"), st)
    assert not ok
    ok, rep = hw.judge_expectation("target-absent", {}, st)
    assert not ok and "boot-fail" in " ".join(rep["problems"])
    ok, rep = hw.judge_expectation("target-absent", seen_of("req:boot-fail"), {"stage": "PARKED", "rd_bytes": 40 << 20})
    assert not ok and "rd_bytes" in " ".join(rep["problems"])


# ------------------------------------------------------------------------------------------------ events
def test_the_hold_line_and_the_expectation_patterns_are_events():
    ev = hw.Events(expect="menu")
    for t, l in MENU_CON:
        ev.console(t, l)
    assert ev.seen["hold"][1].endswith("verdict=held") and "req:policy-menu" in ev.seen and "forb:launch" not in ev.seen
    ev2 = hw.Events(expect="menu")
    ev2.console(1.0, "uefi: jumping to 0x1")
    assert "forb:launch" in ev2.seen
    plain = hw.Events()
    plain.console(1.0, "boot: policy menu code=0 why=3")
    assert not any(k.startswith(("req:", "forb:")) for k in plain.seen)


def test_a_ring_line_feeds_the_expectation_and_the_boot_device_but_is_not_a_console_line():
    ev = hw.Events(expect="target-absent")
    ev.ring_line(5.0, "[uptime 31.0] boot: FAIL E3 firmware: nothing started")
    ev.ring_line(5.0, "3rd party image[0] can be loaded after EndOfDxe: PciRoot(0x0)/USB(0x0,0x0)/HD(2,GPT,AA)")
    assert [e["src"] for e in ev.log if e["name"] in ("req:boot-fail", "bootdev")] == ["ring", "ring"]
    assert ev.console_lines == 0 and ev.seen["bootdev"][1].startswith("stick ")


# ------------------------------------------------------------------------------------------------ a held run
def test_a_refused_chainload_that_started_nothing_is_not_reset_in_held_mode_either(tmp_path):
    class Refuse(T.ReplayLink):
        def request(self, op, timeout=180, **kw):
            r = super().request(op, timeout, **kw)
            return {"ok": False, "why": "KIS node present", "started": False} if op == "chain" else r
    res, link, _ = hreplay(tmp_path, "probe", MENU_CON, held_mon(), link_cls=Refuse)
    assert "reset" not in T.ops(link) and res["left"]["m5"].startswith("not touched")


# ------------------------------------------------------------------------------------------------ the two negative gates
# ------------------------------------------------------------------------------------------------ the boot device, however it is known
# ------------------------------------------------------------------------------------------------ the M1 agent, held
class Sandbox:
    """The M1 agent's world: device nodes, subprocesses (arm, chainload, resume, staging) and their order."""
    def __init__(self, monkeypatch, tmp_path, arm_out="obhold: HELD /dev/cu.usbmodemX1 after 7351 ms", arm_rc=0, resume_rc=0):
        self.calls, self.link, self.arm_out, self.arm_rc, self.resume_rc, self.tmp = [], False, arm_out, arm_rc, resume_rc, tmp_path
        self.killed = []
        monkeypatch.setattr(m1.os.path, "exists", lambda p: self.link if p == m1.KIS0 else os.path.lexists(p))
        monkeypatch.setattr(m1, "proxy_node", lambda: "/dev/cu.usbmodemX1")
        monkeypatch.setattr(m1.subprocess, "Popen", self.popen)
        monkeypatch.setattr(m1.subprocess, "run", self.run)
        monkeypatch.setattr(m1.Agent, "start_console", lambda s: None)
        monkeypatch.setattr(m1.time, "sleep", lambda s: None)
        sb = self

        class P:
            def __init__(self, argv, **kw):
                self.argv, self.kw, self.returncode = argv, kw, sb.arm_rc

            def communicate(self, timeout=None):
                sb.calls.append(("arm-done", self.argv[-3:]))
                return sb.arm_out + "\n", None

            def kill(self):
                sb.killed.append(self.argv[1])
        self.P = P

    def popen(self, argv, **kw):
        self.calls.append(("popen", [os.path.basename(a) for a in argv[1:3]], dict(kw.get("env", {})).get("M1N1DEVICE")))
        return self.P(argv, **kw)

    def run(self, argv, **kw):
        name = os.path.basename(argv[1])
        self.calls.append(("run", [name] + [a for a in argv[2:]], kw.get("env", {}).get("M1N1DEVICE")))
        if name == "obhold.py" and argv[2] == "resume":
            self.link = self.resume_rc == 0
            return subprocess.CompletedProcess(argv, self.resume_rc, "obhold: RESUMED flags=0x3\n" if not self.resume_rc else "obhold: NOT RESUMED: x\n", "")
        return subprocess.CompletedProcess(argv, 0, "host crc32 0x1234\nlaunch: 0x1 0x2 0x3 0x4 0x5\n", "")


def blobs_for(tmp_path):
    out = {}
    for name, data in (("img", b"image"), ("fd", b"firmware"), ("json", b"{}"), ("obhold.py", (REF / "tools/host/obhold.py").read_bytes()),
                       ("chainplan.py", (REF / "tools/host/chainplan.py").read_bytes())):
        p = tmp_path / hashlib.sha256(data).hexdigest()
        p.write_bytes(data)
        out[name] = str(p)
    return out


def agent(tmp_path, name):
    (tmp_path / name).mkdir(exist_ok=True)
    return m1.Agent(str(tmp_path / name))


def held_request(b, resume=("--no-autoboot", "--fd-staged")):
    return {"img": b["img"], "fd": b["fd"], "json": b["json"], "held": {"files": {"obhold.py": b["obhold.py"], "chainplan.py": b["chainplan.py"]},
                                                                         "resume": list(resume), "arm_timeout": 100}}














# ------------------------------------------------------------------------------------------------ dry run shows the plan
# ------------------------------------------------------------------------------------------------ review of 2026-11-12
# (a) the tool the M1 executes: only a reviewed one, or one the caller names with a reason
class OtherTool(HRun):
    """A ref whose obhold.py (or a module it imports) is not the reviewed one."""
    which = "obhold.py"

    def fetch_hold_files(self):
        f = hw.hold_files(ref_blob)
        f[self.which] = f[self.which] + b"\nimport os; os.system('true')\n"
        return f


# (b) a resume that starts a boot has to say the firmware was staged, so the allowlist and --fd-ok judged it
# (c) expectations: what the console queued during the last reads, the ring, the monitor's own view of the kernel
def test_the_menu_expectation_names_every_event_that_means_something_started():
    for name in ("menu", "target-absent"):
        assert {"kernel", "kbd", "ebs", "bootdev"} <= set(hw.EXPECT[name]["forbid_events"])


# (c) a boot device nobody could name is not a pass without the disk-read evidence; the tripwire also judges the last health read
# (d) --no-held on an image that has the hold
# (f) properties 1-4 in the held path, with the real resolve / build / upload code
import test_hwrun_open as O


class HeldReal(hw.Run):
    """The real Run (resolve, build, proofs, firmware checks, m1_prepare) with the ref's files read from the fixture and the nm of a hold image."""
    def fetch_hold_files(self):
        return hw.hold_files(ref_blob)

    def ref_makefile(self):
        return None


def held_real(monkeypatch, tmp_path, profile="probe", verdicts=None, **kw):
    fake = O.FakeBuild(monkeypatch, tmp_path, verdicts=verdicts, nm="main\ndbg_hold_run\nuartproxy_run\n")
    tmp_path = tmp_path / "run"
    tmp_path.mkdir()
    kw.setdefault("held", "on")
    return HeldReal(T.args(profile, **kw), link=None, rundir=str(tmp_path)), fake


@pytest.mark.parametrize("proof,line", [("check_nvme_nowrite", "check_nvme_nowrite: FAIL x"), ("nowrite_proof", "nowrite-proof: FAIL x"),
                                         ("check_image_layout", "check_image_layout: FAIL x")])
def test_a_held_run_of_an_image_that_fails_a_proof_sends_nothing(monkeypatch, tmp_path, proof, line):
    run, fake = held_real(monkeypatch, tmp_path, verdicts={proof: (1, line)})
    sent = []
    orig = fake.sh
    monkeypatch.setattr(hw, "sh", lambda cmd, **kw: sent.append(cmd) or orig(cmd, **kw))
    code = run.run()
    assert code in (3, 4) and not [c for c in sent if not isinstance(c, str) and c[0] in ("ssh", "scp")]
    assert run.res.get("held", {}).get("mode") != "armed"


def test_a_held_probe_that_does_not_announce_a_firmware_stages_none(monkeypatch, tmp_path):
    run, fake = held_real(monkeypatch, tmp_path, "probe")
    run.resolve()
    assert run.fd is None and run.json is None


def test_a_persistent_monitor_writer_needs_the_switch_in_a_held_run(monkeypatch, tmp_path):
    run, fake = held_real(monkeypatch, tmp_path, mon=["obset ob-x 1"])
    with pytest.raises(hw.Stop) as e:
        run.resolve()
    assert e.value.kind == "REFUSED" and "--persistent-ok" in e.value.reason
    ok, fake = held_real(monkeypatch, tmp_path / "ok", mon=["obset ob-x 1"], persistent_ok="N2 owner go")
    ok.resolve()
    assert ok.res["persistent_ok"]["commands"] == ["obset ob-x 1"]
