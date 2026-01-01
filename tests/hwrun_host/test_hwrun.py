# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Host tests of tools/hw-run: the event matcher, the screen classifier and the run's state machine, replayed in virtual time
against console logs, monitor reads and screenshots recorded on the M5 Pro on 2026-11-11 (make_fixtures.py says which runs).

Run: python3 -m pytest tests/hwrun_host   (or `make -C tests/hwrun_host test`)
"""
import argparse, base64, gzip, importlib.machinery, importlib.util, json, pathlib, re

HERE = pathlib.Path(__file__).resolve().parent
FIX = HERE / "fixtures"
TOOL = HERE.parent.parent / "tools" / "hw-run"


def load(name, path):
    loader = importlib.machinery.SourceFileLoader(name, str(path))
    spec = importlib.util.spec_from_loader(name, loader)
    mod = importlib.util.module_from_spec(spec)
    loader.exec_module(mod)
    return mod


hw = load("hwrun", TOOL / "hw-run")
m1 = load("hwrun_m1", TOOL / "m1" / "hwrun_m1.py")


def console(name):
    """[(uptime seconds, line)] of a recorded console: `[uptime N]` on EL2 lines, `[1970-01-01 HH:MM:SS]` on the firmware's."""
    out, t = [], 0.0
    for line in gzip.open(FIX / ("console-%s.log.gz" % name), "rt", errors="replace").read().split("\n"):
        m = re.match(r"\[uptime +([0-9.]+)\]", line)
        e = re.match(r"\[1970-01-01 (\d\d):(\d\d):(\d\d)\]", line)
        if m:
            t = max(t, float(m.group(1)))
        elif e:
            t = max(t, int(e.group(1)) * 3600 + int(e.group(2)) * 60 + int(e.group(3)))
        out.append((t, line))
    return out


def mon_text(name, cmd):
    text = (FIX / ("mon-%s.txt" % name)).read_text()
    m = re.search(r"=== monitor %s\n(.*?)--- done=" % re.escape(cmd), text, re.S)
    return m.group(1)


def at(lines, pattern):
    return next(t for t, l in lines if pattern in l)


class ReplayLink:
    """The M1 agent, replayed: the recorded console in virtual time, monitor replies and screens from a script of that time."""
    COST = {"mon": 0.6, "fbshot": 2.0, "key": 1.5, "type": 15.0, "kick": 0.3, "reset": 10.0, "state": 0.1, "ping": 0.3, "chain": 0.0, "quit": 0.0}

    def __init__(self, lines, monitor, screen=None, cut=None):
        self.lines = [x for x in lines if cut is None or x[0] <= cut]
        self.all_lines = lines          # what the M5 wrote to its ring, delivered to the host or not
        self.i = 0
        self.clock = self.lines[0][0] - 0.2
        self.monitor, self.screen = monitor, screen
        self.requests = []
        self.jump = at(lines, "uefi: jumping to") if any("uefi: jumping to" in l for _, l in lines) else None
        self.keyed = self.typed = None

    def now(self):
        return self.clock

    def poll(self, timeout):
        if self.i < len(self.lines) and self.lines[self.i][0] <= self.clock + timeout:
            t, line = self.lines[self.i]
            self.i += 1
            self.clock = max(self.clock, t)
            return {"t": "con", "l": line}
        self.clock += timeout
        return None

    def request(self, op, timeout=180, **kw):
        self.requests.append((round(self.clock, 2), op, kw))
        self.clock += self.COST.get(op, 0.5)
        if op == "state":
            return {"ok": True, "link": True, "ms": "ms: stage=MAINLOOP hb=0 fault=0 crashes=0 serror=0 el2=0 kernel=0 cpus_on=0 kbd=0 up=1000\n"}
        if op == "cycle":
            return {"ok": True, "accepted": True, "text": "rebooting\n", "session_before": 1, "session": 2}
        if op == "launch":
            self.clock = max(self.clock, self.jump - 0.05)     # the recorded boot was launched when it was launched
            return {"ok": True, "text": "launching entry=0x10110011800 handoff=0x10006e2a000\n"}
        if op == "mon":
            return {"ok": True, "text": self.monitor(self.clock, kw["cmd"], self)}
        if op == "fbshot":
            return {"ok": True, "w": 216, "h": 140, "rle": base64.b64encode((FIX / ("screen-%s.rle" % self.screen(self.clock, self))).read_bytes()).decode()}
        if op == "kick":
            return {"ok": True, "text": self.monitor(self.clock, "info", self)}
        if op == "key":
            self.keyed = self.clock
        if op == "type":
            self.typed = self.clock
        return {"ok": True}

    def close(self):
        self.request("quit")


def healthy(kernel_at, kbd_at=None, parked_at=None, disk_at=None, launched=True, ms=False):
    """A monitor script: the replies of a healthy guest (rtc-1), with the times its milestones show up. ms: the image has the
    `ms` and `wait` commands of a development stream (their text is that of openboot/src/dbg/dbg_mon.c)."""
    def ms_line(t, link):
        up = launched and link.jump and t >= link.jump
        parked = parked_at is not None and t >= parked_at
        return "ms: stage=%s hb=0 fault=%d crashes=0 serror=0 el2=%d kernel=%d cpus_on=%d kbd=%d up=%d\n" % (
            "PARKED" if parked else "IN_UEFI" if up else "MAINLOOP", parked, up, t >= kernel_at, 15 * (t >= kernel_at),
            kbd_at is not None and t >= kbd_at, t * 1000)

    def monitor(t, cmd, link):
        if ms and cmd == "ms":
            return ms_line(t, link)
        if ms and cmd.startswith("wait kbd"):
            # the debug core answers the moment the keyboard is configured, or when the slice is over
            slice_s = int(cmd.split()[-1]) / 1000
            if kbd_at is not None and t < kbd_at <= t + slice_s:
                link.clock = kbd_at
            elif kbd_at is None or t < kbd_at:
                link.clock = t + slice_s
                return "wait: timeout\n" + ms_line(link.clock, link)
            return "wait: reached\n" + ms_line(link.clock, link)
        if cmd == "info":
            text = mon_text("healthy", "info").replace("build: 6adf4c4", "build: 136b260")
            if parked_at is not None and t >= parked_at:
                return mon_text("parked", "info").replace("build: 3069927", "build: 136b260")
            return text if launched and link.jump and t >= link.jump else text.replace("main: IN_UEFI", "main: MAINLOOP")
        if cmd == "el2":
            text = mon_text("healthy", "el2")
            return text if t >= kernel_at else text.replace("vbar_tracked: 0xfffff802f9a36800", "vbar_tracked: 0x10137faa800")
        if cmd == "vxhci":
            return mon_text("healthy" if kbd_at is not None and t >= kbd_at else "parked", "vxhci")
        if cmd == "nvme":
            # rtc-1's read was taken after its rdbench; before a run's own command the firmware has read 92 blocks (565248 bytes)
            text = re.sub(r"rd=\d+ bytes=\d+", "rd=92 bytes=565248", mon_text("healthy", "nvme"))
            return text.replace("rd=92 bytes=565248", "rd=71203 bytes=312475648") if disk_at is not None and t >= disk_at else text
        if cmd == "el2cpus":
            return mon_text("healthy", "el2cpus")
        if cmd == "log":       # the ring's newest text: the firmware's last lines, then the FATAL dump once the main core parked
            tail = [l for tt, l in link.all_lines if tt <= t][-30:]
            return "\n".join(tail) + "\n"
        return "unknown command (monitor help)\n"
    return monitor


class TRun(hw.Run):
    """The run with its host-only steps (git, make, flock, ssh to the M1 and the phone) replaced; everything else is the tool's."""
    out_txt = None

    def resolve(self):
        self.sha, self.short, self.flags, self.tzgate = "136b260530b779f8aa5b3269d6d44f03d35da8fc", "136b260", hw.BASE_FLAGS, self.a.tz
        self.fd = self.json = None
        if self.a.profile != "probe":
            self.fd = "fd"
            self.json = str(pathlib.Path(self.dir) / "handoff.json")
            json.dump({"firmware_base": 0x10110000000, "firmware_size": 0x800000, "firmware_entry": 0x10110011800,
                       "fv_base": 0x10110020000, "fv_size": 0x7e0000}, open(self.json, "w"))
        self.res["tz_gate"] = "pending" if self.tzgate else "n/a"

    def build(self):
        self.img = "img"
        self.proofs = {"bin": "0" * 64, "launch_defaults": {"fd": 0x10110000000, "fd_size": 0x800000, "fv_size": 0x7e0000, "fv_off": 0x20000, "zero_selects": True}}

    def take_lock(self):
        pass

    def start_image(self):
        """The recorded run starts with the image already up (the push and handover of the installed-OpenBoot chain are tested in test_hwrun_tadfu_run.py): its idle main loop, build and monitor."""
        self.started = self.handed_over = self.image_verified = True
        self.launch_args = "0x10110000000 0x800000 0x10110011800 0x10110020000 0x7e0000"
        self.res["chain"] = {"mode": "tadfu"}
        with self.phase("image up", "event: monitor `info` says main: MAINLOOP"):
            self.wait("image-up", hw.CEIL["image_up"], "main: MAINLOOP", polls=lambda: "info", every=0.3)
            st, text = self.mon("ms")
            self.has_ms = text.startswith("ms:")
            self.res["monitor_ms"] = self.has_ms
        self.mon("info", save="info-up.txt")

    def m1_prepare(self):
        self.kit, self.blob = "kit", {"img": "img", "fd": "fd", self.json: "json"}

    def package(self):
        self.px, self.manifest, self.nonce = "px", "m" * 64, "7f3a"

    def pixel_send(self):
        self.skip("pixel send", "replay")

    def pixel_pull(self):
        if self.out_txt is not None:
            (pathlib.Path(self.dir) / "out.txt").write_text(self.out_txt)


def args(profile, **kw):
    d = dict(profile=profile, ref="main", label="t", flags="", fd=None, mon=[], until=None, until_timeout=60, mon_after=[], milestone="kbd", hold=0,
             cmd=None, pkg=None, bench="", disk_size="931 GB", cmd_timeout=120, boot_timeout=180, lock_wait=1, launch="auto", health_extra=[],
             shot=False, dry_run=False, detach=False, tz=False, persistent_ok=None, fd_ok=None,
             held="off", resume_args=None, expect=None, hold_tool_ok=None)
    d.update(kw)
    return argparse.Namespace(**d)


def replay(tmp_path, profile, lines, monitor, screen=None, cut=None, cls=TRun, **kw):
    link = ReplayLink(lines, monitor, screen, cut)
    tmp_path.mkdir(parents=True, exist_ok=True)
    run = cls(args(profile, **kw), link=link, rundir=str(tmp_path))
    code = run.run()
    res = json.load(open(tmp_path / "result.json"))
    assert res["exit_code"] == code
    return res, link, run


def ops(link):
    return [op for _, op, _ in link.requests]


# ------------------------------------------------------------------------------------------------ the matcher
def test_events_of_a_good_boot():
    ev = hw.Events()
    for t, line in console("good"):
        ev.console(t, line)
    assert list(ev.seen)[:5] == ["banner", "usb2-ready", "jump", "bootdev", "ebs"]
    assert ev.seen["banner"][1].startswith("openboot 136b260")
    assert ev.seen["bootdev"][1].startswith("stick ") and "USB(0x0,0x0)/HD(2,GPT" in ev.seen["bootdev"][1]
    assert "internal-esp" not in ev.seen and "fatal" not in ev.seen
    assert ev.lost_bytes == 196338
    assert 36.0 < ev.seen["jump"][0] < 36.5 and ev.seen["ebs"][0] == 74


def test_internal_esp_line_is_an_event_of_its_own():
    ev = hw.Events()
    for t, line in console("internal-esp"):
        ev.console(t, line)
    assert ev.seen["bootdev"][1].startswith("internal ")
    assert "184DEB02" in ev.seen["internal-esp"][1]
    assert ev.seen["internal-esp"][0] <= ev.seen["ebs"][0]      # the line comes before ExitBootServices: there is time to abort


def test_fatal_block_is_kept():
    ev = hw.Events()
    for t, line in console("fatal"):
        ev.console(t, line)
    assert "EL2 GUEST FATAL" in ev.seen["fatal"][1]
    assert any("SError: asynchronous" in l for l in ev.fatal_block) and any("L2C_ERR_STS" in l for l in ev.fatal_block)


def test_monitor_state_words():
    h = hw.parse_monitor("info", mon_text("healthy", "info"))
    assert (h["stage"], h["crashes"], h["serror"], h["build"], h["ctx"]) == ("IN_UEFI", 0, "clear", "6adf4c4", "checkpoint")
    p = hw.parse_monitor("info", mon_text("parked", "info"))
    assert (p["stage"], p["ctx"]) == ("PARKED", "fault")
    assert hw.parse_monitor("el2", mon_text("healthy", "el2"))["kernel"] is True
    assert hw.parse_monitor("el2cpus", mon_text("healthy", "el2cpus"))["cpus_on"] == 15
    assert hw.parse_monitor("vxhci", mon_text("healthy", "vxhci"))["kbd"] is True
    assert hw.parse_monitor("vxhci", mon_text("parked", "vxhci"))["kbd"] is False
    n = hw.parse_monitor("nvme", mon_text("healthy", "nvme"))
    assert (n["nvme_build"], n["nvme_state"], n["wr"], n["nvme_dead"]) == ("nvme: build NO_WRITE=1", "up", 0, False)
    ev = hw.Events()
    ev.monitor(1.0, {"rd_bytes": hw.DISK_TRIPWIRE + 1})
    assert "disk-tripwire" in ev.seen
    ev = hw.Events()
    ev.add(0.5, "own-cmd", "run")
    ev.monitor(1.0, {"rd_bytes": hw.DISK_TRIPWIRE + 1})         # after the run's own command the reads are the command's
    assert "disk-tripwire" not in ev.seen


def test_screen_classes():
    for name in ("setup", "prompt", "boot", "running", "ok", "fail"):
        c, f = hw.screen_class(216, 140, (FIX / ("screen-%s.rle" % name)).read_bytes())
        assert c == name, (name, c, f)
    assert hw.screen_class(216, 141, (FIX / "screen-ok.rle").read_bytes())[0] == "other"       # not the size the reply named


def test_typing_pieces():
    line = r"for %d in (C D E F) do %d:\hw 7f3a"
    p = m1.pieces(line)
    assert "".join(p) == line
    assert all(len(x) <= 4 and (x == " " or (x[0] != " " and x[-1] != " ")) for x in p)
    assert len(p) <= 13
    assert m1.pieces("a  b") == ["a", " ", " ", "b"]


def test_bench_command_file():
    """The guest command file of a caller is not scanned any more (the no-write image refuses every disk write at EL2 and the verdict fails on a
    refused or written block: test_hwrun_open.py); the generated bench file still takes plain rdbench arguments only."""
    assert "exit /b 0" in hw.bench_cmd("--phase seq --seq-size 256", "931 GB")
    for b in ("--phase seq & format c:", "x | diskpart"):
        try:
            hw.bench_cmd(b, "931 GB")
            assert False, b
        except hw.Stop as e:
            assert e.kind == "REFUSED"


# ------------------------------------------------------------------------------------------------ the state machine, replayed
def test_ms_line_state_words():
    st = hw.parse_monitor("wait kbd -t 2000", "wait: failed\nms: stage=PARKED hb=250 fault=1 crashes=2 serror=1 el2=1 kernel=1 cpus_on=15 kbd=0 up=99000\n")
    assert (st["stage"], st["ctx"], st["crashes"], st["serror"], st["kernel"], st["cpus_on"], st["kbd"]) == ("PARKED", "fault", 2, "pending", True, 15, False)
    ev = hw.Events()
    ev.monitor(1.0, st)
    assert "parked" in ev.seen and "kernel" in ev.seen and "kbd" not in ev.seen
    assert hw.parse_monitor("ms", "unknown command (monitor help)\n") == {}


def guest_screens(setup_at):
    def screen(t, link):
        if link.typed is not None:
            return "running" if t < link.typed + 16 + 4 else "ok"
        if link.keyed is not None and t >= link.keyed + 2:
            return "prompt"
        return "setup" if t >= setup_at else "boot"
    return screen


class GuestOk(TRun):
    out_txt = "HWRUN-START 7f3a\r\nWed 11/11/2026\r\n08:39 PM\r\nHWRUN-DONE 7f3a rc=0\r\n"


class GuestRc3(TRun):
    out_txt = "HWRUN-START 7f3a\r\nHWRUN-DONE 7f3a rc=3\r\n"


class GuestStale(TRun):
    out_txt = "HWRUN-START 0000\r\nHWRUN-DONE 0000 rc=0\r\n"


# ------------------------------------------------------------------------------------------------ the M1 side's RSP client
class FakeTty:
    """A serial port whose device answers each request packet with scripted bytes, some of them late."""
    def __init__(self):
        self.rx, self.sent, self.script = b"", [], {}

    @property
    def in_waiting(self):
        return len(self.rx)

    def reset_input_buffer(self):
        self.rx = b""

    def write(self, data):
        if data.startswith(b"$"):
            cmd = bytes.fromhex(data[1:data.index(b"#")].decode().split(",")[1]).decode()
            self.sent.append(cmd)
            self.rx += self.script[cmd]

    def read(self, n):
        d, self.rx = self.rx[:n], self.rx[n:]
        return d


def o(text):
    body = b"O" + text.encode().hex().encode()
    return b"$" + body + b"#%02x" % (sum(body) & 255)




def test_a_reply_of_another_command_is_not_used(tmp_path):
    lines = console("good")
    link = ReplayLink(lines, lambda t, cmd, l: mon_text("healthy", "nvme"))     # the line lost its step: every reply is nvme's
    run = TRun(args("boot"), link=link, rundir=str(tmp_path))
    st, text = run.mon("info", poll=True)
    assert st == {} and run.mon_fail == 1
    st, text = run.mon("nvme", poll=True)
    assert st["nvme_build"] == "nvme: build NO_WRITE=1" and run.mon_fail == 0


# ------------------------------------------------------------------------------------------------ the launch line (image support for target=removable)
ADDRS = "0x10110000000 0x800000 0x10110011800 0x10110020000 0x7e0000"


def test_launch_cmds_removable_target_only_with_an_image_that_carries_it():
    yes, no = {"launch_target": True}, {"launch_target": False}
    for profile in ("boot", "guest-cmd", "bench"):
        assert hw.launch_cmds(ADDRS, True, profile, yes) == ["uefi launch target=removable"]
        assert hw.launch_cmds(ADDRS, False, profile, yes) == ["uefi prepare %s target=removable" % ADDRS, "uefi launch %s target=removable" % ADDRS]
        # an image without the argument (or a cached proof from before it existed) keeps today's lines
        for proofs in (no, {}):
            assert hw.launch_cmds(ADDRS, True, profile, proofs) == ["uefi launch"]
            assert hw.launch_cmds(ADDRS, False, profile, proofs) == ["uefi prepare " + ADDRS, "uefi launch " + ADDRS]
    # a probe launches nothing, whatever the image can do
    assert hw.launch_cmds(ADDRS, True, "probe", yes) == ["uefi launch"]


def test_launch_target_marker_is_the_images_console_line():
    assert hw.TARGET_MARKER == b"uefi: boot policy from the monitor: target="
