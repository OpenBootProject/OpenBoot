# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Host tests of the run's state machine for the installed OpenBoot (the TADFU chain), replayed against a simulated M5 behind the M1 agent, in virtual time:
the held OpenBoot, the image pushed over it and handed the machine, its guest, the reboot at the end. The refusal rules are the pure ones of test_hwrun_tadfu.py;
here they are seen in the order the run applies them, with what was and was not sent. No hardware, no network, no real git, make or ssh.
"""
import json, os, pathlib, re, time, zlib

import pytest

import test_hwrun as T

hw, m1 = T.hw, T.m1

OLD_TAG, NEW_TAG = "a2830c6", "136b260"
HANDING = "sideload image: handing over: tag=%s crc=0x%08x 0x%x bytes to 0x100055cc000, entry 0x100055cc800; the debug core stops, the new image starts\n"
INTERNAL = "3rd party image[0] can be loaded after EndOfDxe: PciRoot(0x0)/Pci(0x0,0x0)/NVMe/HD(3,GPT,184DEB02-559C-4FF4-9451-DC8E645CAD76,0x61252F9,0x1000)/\\EFI\\BOOT\\BOOTAA64.EFI"
STICK = "3rd party image[0] can be loaded after EndOfDxe: PciRoot(0x0)/USB(0x0,0x0)/USB(0x0,0x0)/HD(2,GPT,00000000-0000-4000-8000-000000000003,0x800,0x32000)/\\EFI\\BOOT\\BOOTAA64.EFI"


def ms_line(stage, el2=0, kernel=0, cpus_on=0, kbd=0, off=0, fault=0, up=1000):
    return "ms: stage=%s hb=0 fault=%d crashes=0 serror=0 el2=%d kernel=%d cpus_on=%d kbd=%d up=%d off=%d\n" % (stage, fault, el2, kernel, cpus_on, kbd, up, off)


class FakeM5:
    """The M1 agent with an M5 behind it. `machine`: held-idle (the installed OpenBoot holding, default), guest-running, guest-off, silent, proxy.
    Options: ready_after (s after a boot until the main loop is idle), crc_bad, refuse_check, new_build, new_nvme (the line the new image's `nvme` gives),
    new_banner, push_ok, kis_at_teardown (False: the nodes are gone when the run asks again), tick_ok."""
    COST = {"mon": 0.4, "state": 0.3, "attach": 0.5, "tadfu_window": 1.0, "tadfu_push": 3.0, "launch": 2.0, "kick": 0.3, "vdm_emergency": 60.0, "quit": 0.0, "ping": 0.3}

    def __init__(self, machine="held-idle", **opt):
        self.clock, self.pending, self.requests = 0.0, [], []
        self.opt = dict(ready_after=14.0, crc_bad=False, refuse_check=False, new_build=NEW_TAG, new_nvme="nvme: build NO_WRITE=1", new_banner="openboot " + NEW_TAG,
                        push_ok=True, kis_at_teardown=True, ring="", fd_reply=None, written=None, werr=0, bad_pages=0, drop_link=False, recover_fails=False, new_silent=False, silent_after_launch=False, reboot_fails=False)
        self.opt.update(opt)
        self.machine = machine
        self.image = "old"
        self.session = 0
        self.guest = machine in ("guest-running", "guest-off")
        self.off = machine == "guest-off"
        self.ready_at = 0.0
        self.pushed = None
        self.launched_at = self.kernel_at = self.kbd_at = None
        self.old_lines = [(0.1, "openboot " + OLD_TAG), (0.2, "[uptime 820.6] Running in EL2"), (0.3, "[uptime 830.0] " + INTERNAL),
                          (0.4, "[uptime 839.9] FATAL: an old crash, long ago"), (0.5, "[uptime 839.9] sideload: TADFU ready (usb-drd2 boot media ready, mtp up)")]
        self.reboots = 0
        self.emergency = False
        self.torn_down = False
        self.fd_state = (0, "")          # (crc32, tag) of the firmware in the object, set by the run's plan_object
        self.written, self.push_state, self.paws = 0, "none", 0
        self.dead = machine == "silent"          # the KIS nodes are there and the monitor says nothing (a link lost under load, the debug core wedged)
        self.recoveries = 0

    # ---- the link as the run uses it
    def now(self):
        return self.clock

    def emit(self, t, msg):
        self.pending.append((t, len(self.pending), msg))
        self.pending.sort(key=lambda x: (x[0], x[1]))

    def poll(self, timeout):
        if self.pending and self.pending[0][0] <= self.clock + timeout:
            t, _, msg = self.pending.pop(0)
            self.clock = max(self.clock, t)
            return msg
        self.clock += timeout
        return None

    def request(self, op, timeout=180, **kw):
        self.requests.append((round(self.clock, 2), op, kw))
        self.clock += self.COST.get(op, 0.5)
        r = getattr(self, "op_" + op)(kw)
        r.setdefault("ok", True)
        return r

    def close(self):
        self.request("quit")

    # ---- what the M5 says
    def stage(self):
        return "IN_UEFI" if self.guest else "MAINLOOP"

    def ms_text(self):
        t = self.clock
        if self.dead:
            return ""
        up = self.guest
        kernel = bool(self.kernel_at is not None and t >= self.kernel_at) or (self.machine in ("guest-running", "guest-off") and self.image == "old")
        kbd = bool(self.kbd_at is not None and t >= self.kbd_at) or kernel and self.machine == "guest-running"
        return ms_line(self.stage(), el2=up, kernel=kernel, cpus_on=15 if kernel else 0, kbd=kbd, off=self.off)

    def ready(self):
        return self.clock >= self.ready_at

    def build_tag(self):
        return OLD_TAG if self.image == "old" else self.opt["new_build"]

    # ---- ops
    def op_state(self, kw):
        if self.machine == "proxy":
            return {"proxy": "/dev/cu.usbmodemTEST1", "link": False}
        if self.machine == "absent":
            return {"proxy": None, "link": False}
        if self.torn_down and not self.opt["kis_at_teardown"]:
            return {"proxy": None, "link": False}
        d = {"proxy": None, "link": True}
        if self.machine != "legacy-agent":
            d["ms"] = self.ms_text()
        return d

    def op_attach(self, kw):
        self.session = max(self.session, 1)
        if self.session == 1 and not any(m.get("n") == "console-open" for _, _, m in self.pending):
            self.emit(self.clock + 0.05, {"t": "ev", "n": "console-open", "session": 1})
            for dt, line in self.old_lines:
                self.emit(self.clock + 0.05 + dt, {"t": "con", "l": line})
        return {"session": self.session, "console": True}

    def op_tadfu_window(self, kw):
        assert kw["wait"] > 0
        self.clock = max(self.clock, self.ready_at)            # the interface appears when the main loop is idle
        return {"iface": 7, "base": "0x10007630000", "end": "0x1000b630000", "capacity": 0x4000000, "transfer": 16384}

    def op_tadfu_push(self, kw):
        data = pathlib.Path(kw["file"]).read_bytes() if not kw["file"].startswith("m1:") else self.opt["object"]
        self.pushed = (len(data), zlib.crc32(data) ^ (0x1 if self.opt["crc_bad"] else 0))
        self.paws = (len(data) + 16383) // 16384
        self.written = len(data) if self.opt["written"] is None else min(len(data), self.opt["written"])
        self.push_state = "done" if self.written == len(data) else "idle"
        if not self.opt["push_ok"]:                  # the host's download failed before the device saw a PAW
            self.written, self.paws, self.push_state = 0, 0, "none"
        if self.opt["drop_link"] and (not self.recoveries or self.opt["drop_link"] == "always"):     # the USB link is lost under load; the nodes come back, the monitor never answers
            self.dead = True
        for dt, line in ((0.5, "[dbg] tadfu progress push=1 paws=%d bytes=%d written=%d refused=0 werr=%d ms=833 limit=10000 open=0" % (self.paws, len(data), self.written, self.opt["werr"])),
                         (1.0, "[dbg] tadfu idle push=1 paws=%d bytes=%d written=%d refused=0 werr=%d ms=2930 limit=10000 open=0" % (self.paws, len(data), self.written, self.opt["werr"]))):
            self.emit(self.clock + dt, {"t": "con", "l": line})
        return {"ok": self.opt["push_ok"], "text": "bytes=%d reply=%s" % (len(data), "YES" if self.opt["push_ok"] else "NO"), "s": 2.3,
                **({} if self.opt["push_ok"] else {"why": "tadfu_push push failed (3): reply=NO"})}

    def kis_text(self):
        bad = self.opt["bad_pages"]
        n = self.pushed[0] if self.pushed else 0
        return ("tadfu: paws=%d bytes=%d crc=0x1234abcd ms=2300 rate=10000000 addr=0x0..0x0 complete=0 bad=0 maxlen=16384\n"
                "tadfu: pcr=1 par=2 pcw=0 pcw_reg=0x0 pcw_val=0x0 good=1 open=0\n"
                "tadfu: window=0x10007630000+0x4000000 written=%d refused=0 refused_bytes=0 werr=%d err=0x%x ready=%d limit=10000\n"
                "tadfu: probe=done cand=0x10007630000+0x4000000 pages=4096 bad_pages=%d first=0x%x esr=0x%x store_esr=0x%x\n"
                "tadfu: echoq=0 max=2 dropped=0 deferred=0 drop_busy=0 send_err=0 bad_len=0 skipped=0\n"
                "tadfu: push=%d state=%s paws=%d bytes=%d written=%d refused=0 crc=0x1234abcd ms=2300 rate=10000000 span=0x0..0x0\n"
                % (self.paws, n, self.written, self.opt["werr"], 0x10007630000 if self.opt["werr"] else 0, self.ready(), bad, 0x10007630000 if bad else 0,
                   0x96000047 if bad else 0, 0x96000045 if self.opt["werr"] else 0, 1 if self.pushed else 0, self.push_state, self.paws, n, self.written))

    def op_mon(self, kw):
        if self.dead:
            return {"ok": False, "text": ""}
        cmd = kw["cmd"]
        text = self.monitor(cmd)
        return {"ok": bool(text), "text": text}

    def monitor(self, cmd):
        w = cmd.split()
        if cmd == "ms":
            return self.ms_text()
        if cmd == "info":
            t = T.mon_text("healthy", "info").replace("build: 6adf4c4", "build: " + self.build_tag())
            return t.replace("main: IN_UEFI", "main: " + self.stage()) if self.session and self.image else t
        if cmd == "nvme":
            if self.image == "new" and not self.ready():
                return "nvme: no state yet\n"                   # the new image is still bringing itself up: a health read now would refuse
            text = re.sub(r"rd=\d+ bytes=\d+", "rd=92 bytes=565248", T.mon_text("healthy", "nvme"))
            return text.replace("nvme: build NO_WRITE=1", self.opt["new_nvme"]) if self.image == "new" else text.replace("nvme: build NO_WRITE=1", "nvme: build NO_WRITE=0")
        if cmd == "el2cpus":
            return T.mon_text("healthy", "el2cpus")
        if cmd == "fd":
            if self.opt["fd_reply"] is not None:
                return self.opt["fd_reply"]
            return "fd: source=embedded rc=ok crc=0x%08x tag=%s\nfd: base=0x10110000000\n" % self.fd_state
        if cmd == "el2":
            kernel = self.kernel_at is not None and self.clock >= self.kernel_at
            t = T.mon_text("healthy", "el2")
            return t if kernel else t.replace("vbar_tracked: 0xfffff802f9a36800", "vbar_tracked: 0x10137faa800")
        if cmd == "kis tadfu reset":
            self.pushed, self.written, self.paws, self.push_state = None, 0, 0, "none"
            return self.kis_text()
        if cmd == "kis tadfu":
            return self.kis_text()
        if w[:2] == ["wait", "tadfu"]:
            n = int(w[w.index("-n") + 1])
            if self.pushed and self.written >= n:
                return "wait: reached\n" + self.ms_text()
            self.clock += int(w[w.index("-t") + 1]) / 1000
            return "wait: timeout\n" + self.ms_text()
        if w[:1] == ["crc32"]:
            return "crc32 0x%08x len 0x%x\n" % (self.pushed[1], self.pushed[0]) if self.pushed else "range is not DRAM\n"
        if w[:2] == ["wait", "kbd"]:
            slice_s = int(w[-1]) / 1000
            if self.kbd_at is not None and self.clock < self.kbd_at <= self.clock + slice_s:
                self.clock = self.kbd_at
                return "wait: reached\n" + self.ms_text()
            self.clock += slice_s
            return "wait: timeout\n" + self.ms_text()
        if w[:2] == ["sideload", "image"] and "check" in w:
            if self.opt["refuse_check"]:
                return "sideload image: refused: the image is longer than the running object\n"
            return "sideload image: check ok: tag=%s len=0x%x\n" % (NEW_TAG, self.pushed[0])
        if cmd.startswith("log"):
            return self.opt["ring"] or "\n".join(l for _, l in self.old_lines) + "\n"
        return "unknown command (monitor help)\n"

    def op_cycle(self, kw):
        cmd = kw["cmd"]
        before = self.session
        t0 = self.clock
        if kw["kind"] == "handover":
            crc = int(re.search(r"crc=0x([0-9a-f]+)", cmd).group(1), 16)
            if not self.pushed or self.pushed[1] != crc:
                return {"ok": False, "accepted": False, "text": "sideload image: refused: crc\n", "why": "the monitor did not say 'handing over': refused", "session_before": before}
            self.emit(t0 + 0.2, {"t": "con", "l": "[uptime 850.288] " + (HANDING % (NEW_TAG, crc, self.pushed[0])).strip()})
            self.emit(t0 + 0.4, {"t": "con", "l": "[uptime 850.301] sideload: stage 1 quiesce debug core"})
            self.image, self.guest, self.off = "new", False, False
            self.dead = bool(self.opt["new_silent"])
            boot_lines = [(0.2, self.opt["new_banner"]), (0.6, "[uptime 862.4] mtp: adopted the running session from the previous image")]   # its first lines were before its KIS session
            text = HANDING % (NEW_TAG, crc, self.pushed[0])
        else:
            if self.opt["reboot_fails"]:
                return {"ok": False, "accepted": False, "text": "", "why": "the monitor did not say 'rebooting': no reply", "session_before": before}
            self.reboots += 1
            self.image, self.guest, self.off, self.machine = "old", False, False, "held-idle"
            boot_lines = [(0.2, "openboot " + OLD_TAG)]
            text = "rebooting\n"
            self.torn_down = True
        self.session += 1
        self.emit(t0 + 3.0, {"t": "ev", "n": "console-closed"})
        self.emit(t0 + 11.0, {"t": "ev", "n": "console-open", "session": self.session})
        for dt, line in boot_lines:
            self.emit(t0 + 11.0 + dt, {"t": "con", "l": line})
        self.ready_at = t0 + 11.0 + self.opt["ready_after"]
        self.emit(self.ready_at, {"t": "con", "l": "[uptime 872.5] sideload: TADFU ready (usb-drd2 boot media ready, mtp up)"})
        self.clock = t0 + 12.0
        self.pushed = None
        return {"ok": True, "accepted": True, "text": text, "session_before": before, "session": self.session, "gone_s": 3.0, "back_s": 11.0}

    def op_launch(self, kw):
        self.guest = True
        self.dead = bool(self.opt["silent_after_launch"])
        self.launched_at = self.clock
        self.kernel_at, self.kbd_at = self.clock + 6.0, self.clock + 9.0
        self.emit(self.clock + 0.5, {"t": "con", "l": "[uptime 880.0] uefi: jumping to 0x10110011800"})
        self.emit(self.clock + 1.0, {"t": "con", "l": "[1970-01-01 00:00:05] " + STICK})
        self.emit(self.clock + 5.0, {"t": "con", "l": "[uptime 885.0] ExitBootServices -> Success"})
        return {"ok": True, "text": "launching entry=0x10110011800 handoff=0x10006e2a000\n"}

    def op_kick(self, kw):
        if self.dead:
            return {"ok": False, "text": ""}
        return {"ok": True, "text": self.monitor("info")}

    def op_vdm_recover(self, kw):
        assert kw.get("evidence", "").strip(), "the agent refuses a recovery without the host's evidence"
        self.recoveries += 1
        t0 = self.clock
        self.image, self.guest, self.off, self.machine = "old", False, False, "held-idle"
        self.dead = bool(self.opt["recover_fails"])
        self.session += 1
        self.emit(t0 + 3.0, {"t": "ev", "n": "console-closed"})
        self.emit(t0 + 11.0, {"t": "ev", "n": "console-open", "session": self.session})
        self.ready_at = t0 + 11.0 + self.opt["ready_after"]
        self.emit(self.ready_at, {"t": "con", "l": "[uptime 30.0] sideload: TADFU ready (usb-drd2 boot media ready, mtp up)"})
        self.clock = t0 + 12.0
        self.pushed, self.written, self.paws, self.push_state = None, 0, 0, "none"
        return {"ok": True, "gone_s": 3.0, "back_s": 11.0, "vdm": "rebooting", "session": self.session}

    def op_vdm_emergency(self, kw):
        self.emergency = True
        self.image, self.guest, self.machine = "old", False, "held-idle"
        return {"ok": True, "s": 60.0, "vdm": "rebooting"}

    def op_log_tail(self, kw):
        return {"ok": True, "text": self.opt.get("m1_log", "")}

    def op_ping(self, kw):
        return {"ok": True}

    def op_chain(self, kw):
        raise AssertionError("the m1n1 chainload is not part of this chain")

    def op_reset(self, kw):
        raise AssertionError("the VDM reset of the m1n1 chain must not run with a KIS node: the monitor's reboot is the way")

    def op_quit(self, kw):
        return {}


class TadfuRun(T.TRun):
    """TRun (git, make, flock, ssh replaced) plus the object and the push tool replaced by small fakes: the host-only steps of the installed-OpenBoot chain."""
    obj_bytes = b"O" * 4096
    # the built image: the strings of the sideload receiver (the record reader, the inherited debug hold, the TADFU target) are in its rodata
    img_bytes = (b"openboot\0handover: this image was sideloaded. The previous image left\0hold: verdict=debug (inherited): KIS up\0"
                 b"sideload: TADFU ready (usb-drd2 boot media ready)\0")

    start_image = hw.Run.start_image          # the real push and handover (TRun's replays a started image)

    def build(self):
        super().build()
        self.img = str(pathlib.Path(self.dir) / "openboot.bin")
        pathlib.Path(self.img).write_bytes(self.img_bytes)

    def resolve(self):
        super().resolve()
        if self.json is None:                  # every profile carries the firmware in the boot object
            self.fd = "fd"
            self.json = str(pathlib.Path(self.dir) / "handoff.json")
            json.dump({"firmware_base": 0x10110000000, "firmware_size": 0x800000, "firmware_entry": 0x10110011800, "fv_base": 0x10110020000, "fv_size": 0x7e0000},
                      open(self.json, "w"))

    def plan_object(self):
        self.obj = str(pathlib.Path(self.dir) / "openboot-full.bin")
        pathlib.Path(self.obj).write_bytes(self.obj_bytes)
        self.obj_size, self.obj_crc, self.obj_full = len(self.obj_bytes), zlib.crc32(self.obj_bytes), True
        self.fd_crc, self.fd_tag = 0x38A0DDD1, "0123456789abcdef"
        self.link.fd_state = (self.fd_crc, self.fd_tag)
        self.res["object"] = {"size": self.obj_size, "crc32": "0x%08x" % self.obj_crc}

    def tadfu_tool(self):
        self.tadfu_src = str(pathlib.Path(self.dir) / "tadfu_push.m")
        pathlib.Path(self.tadfu_src).write_text("// tool")
        self.res.setdefault("tadfu", {})["tool"] = {"sha256": "x", "listed": True}

    def m1_blobs(self, blobs):
        self.blob.update({p: "m1:" + h for h, p in blobs.items()})

    def pull_m1_console(self):
        pass                                  # the scp of the agent's con.log (tested with the real one below)


def replay(tmp_path, profile="probe", machine="held-idle", cls=TadfuRun, link_cls=None, **kw):
    opt = {k: kw.pop(k) for k in list(kw) if k in ("ready_after", "crc_bad", "refuse_check", "new_build", "new_nvme", "new_banner", "push_ok", "kis_at_teardown", "ring", "fd_reply", "written", "werr", "bad_pages", "drop_link", "m1_log", "recover_fails", "new_silent", "silent_after_launch", "reboot_fails")}
    link = (link_cls or FakeM5)(machine, object=cls.obj_bytes, **opt)
    tmp_path.mkdir(parents=True, exist_ok=True)
    run = cls(T.args(profile, **kw), link=link, rundir=str(tmp_path))
    code = run.run()
    res = json.load(open(tmp_path / "result.json"))
    assert res["exit_code"] == code
    return res, link, run


def ops(link):
    return [op for _, op, _ in link.requests]


def mons(link):
    return [k["cmd"] for _, op, k in link.requests if op == "mon"]


def at(link, op, cmd=None):
    return next(t for t, o, k in link.requests if o == op and (cmd is None or k.get("cmd") == cmd))


# ------------------------------------------------------------------------------------------------ a probe: push, check, hand over, wait for the new image, reboot
def test_probe_pushes_checks_hands_over_and_reboots(tmp_path):
    res, link, run = replay(tmp_path, "probe", mon=["info", "nvme"])
    assert (res["verdict"], res["exit_code"]) == ("OK", 0), res["reason"]
    crc = zlib.crc32(TadfuRun.obj_bytes)
    go = "sideload image win 0x%x full crc=0x%08x -t 30000" % (len(TadfuRun.obj_bytes), crc)
    o = ops(link)
    assert o[:2] == ["state", "attach"] and o.index("tadfu_window") < o.index("tadfu_push") < o.index("cycle") and o[-2:] == ["cycle", "quit"]
    m = mons(link)
    # the device's own checks come between the push and the handover, in this order
    seq = [m.index(c) for c in ("crc32 win 0x1000", "sideload image win 0x1000 full check crc=0x%08x -t 30000" % crc)]
    assert seq == sorted(seq)
    cycles = [k for _, op, k in link.requests if op == "cycle"]
    assert [c["cmd"] for c in cycles] == [go, "reboot"] and cycles[0]["expect"] == "handing over" and cycles[1]["expect"] == "rebooting"
    assert at(link, "tadfu_push") < at(link, "cycle", go) < at(link, "cycle", "reboot")
    assert res["chain"]["mode"] == "tadfu" and res["machine"]["kind"] == "held-idle"
    assert res["left"]["m5"].startswith("held at the installed OpenBoot") and res["tz_gate"] != "PASS"
    assert res["reboot"]["ours"] is True and res["reboot"]["allowed"] is True       # the verified no-write image: the rule that lets a guest be rebooted
    assert "reset" not in o and "chain" not in o and "vdm_emergency" not in o


def test_the_push_waits_for_the_interface_not_for_a_delay(tmp_path):
    """The window request is the event: the agent's tool waits for the interface; the run adds no pause of its own (no request before it takes time)."""
    res, link, run = replay(tmp_path, "probe", ready_after=0.0)
    req = [(t, op) for t, op, _ in link.requests]
    win = next(t for t, op in req if op == "tadfu_window")
    assert win - at(link, "attach") < 1.0 + 0.5                       # attach and the window call, back to back
    assert next(k for _, op, k in link.requests if op == "tadfu_window")["wait"] >= 120     # a failure bound, not a delay


def test_the_new_image_is_proved_before_the_profile_asks_anything_of_it(tmp_path):
    res, link, run = replay(tmp_path, "probe", mon=["info"])
    assert res["verdict"] == "OK"
    img = res["tadfu"]["image"]
    assert {k: img[k] for k in ("build", "nvme_build", "banner")} == {"build": NEW_TAG, "nvme_build": "nvme: build NO_WRITE=1", "banner": "openboot " + NEW_TAG}
    assert img["fd"] == {"fd_source": "embedded", "fd_rc": "ok", "fd_tag": "0123456789abcdef", "fd_crc": "0x38a0ddd1"}
    go = next(k["cmd"] for _, op, k in link.requests if op == "cycle")
    after = [k["cmd"] for t, op, k in link.requests if op == "mon" and t > at(link, "cycle", go)]
    assert after.index("nvme") < len(after) - 3                         # the verifying reads come before the profile's probe and the health reads
    assert res["health"]["checks"] and all(c["ok"] for c in res["health"]["checks"])


def test_the_health_read_does_not_race_the_new_image(tmp_path):
    """Run sl-c11: the final health read came while the new image was still booting and found no `nvme: build NO_WRITE=1`. The new image's `nvme` here gives
    nothing before its main loop is idle; the run reads it only after its own idle event."""
    res, link, run = replay(tmp_path, "probe", ready_after=25.0)
    assert (res["verdict"], res["exit_code"]) == ("OK", 0), res["reason"]
    ready_t = next(t for t, op, k in link.requests if op == "cycle" and k["cmd"].startswith("sideload image")) + 11.0 + 25.0
    nvme_reads = [t for t, op, k in link.requests if op == "mon" and k["cmd"] == "nvme"]
    assert nvme_reads and min(nvme_reads) >= ready_t - 1.0
    assert res["milestones"]["image-ready"] >= 0


def test_the_old_images_console_is_never_judged(tmp_path):
    """The held OpenBoot's ring replays its old banner, a boot-device line of the internal ESP and a FATAL: none of them is this run's image's."""
    res, link, run = replay(tmp_path, "probe")
    assert (res["verdict"], res["exit_code"]) == ("OK", 0), res["reason"]
    assert "internal-esp" not in res["milestones"] and "fatal" not in res["milestones"]
    old = (tmp_path / "console-old.log").read_text()
    assert "FATAL: an old crash" in old and OLD_TAG in old
    new = (tmp_path / "console.log").read_text()
    assert "FATAL" not in new and "openboot " + NEW_TAG in new and "openboot " + OLD_TAG not in new
    assert res["console"]["old_lines"] >= len(run.link.old_lines) and res["logs"]["console_old"] == "console-old.log"


def test_the_banner_is_the_new_images_not_the_old_ones(tmp_path):
    res, link, run = replay(tmp_path, "probe")
    banners = [e for e in res["events"] if e["name"] == "banner"]
    assert len(banners) == 1 and banners[0]["detail"] == "openboot " + NEW_TAG       # the old one was never an event
    assert any(e["name"] == "rearm" for e in res["events"])


def test_a_new_image_that_is_not_this_runs_build_is_refused(tmp_path):
    res, link, run = replay(tmp_path, "probe", new_build="deadbee")
    assert (res["verdict"], res["exit_code"]) == ("REFUSED", 3) and "deadbee" in res["reason"]
    assert res["left"]["m5"].startswith("held at the installed OpenBoot")            # no guest runs, so the reboot is allowed
    assert [k["cmd"] for _, op, k in link.requests if op == "cycle"][-1] == "reboot"


def test_a_banner_of_another_tag_is_refused(tmp_path):
    res, link, run = replay(tmp_path, "probe", new_banner="openboot deadbee")
    assert res["exit_code"] == 3 and "banner" in res["reason"]


def test_a_new_image_that_is_not_no_write_never_launches(tmp_path):
    res, link, run = replay(tmp_path, "boot", new_nvme="nvme: build NO_WRITE=0")
    assert (res["verdict"], res["exit_code"]) == ("REFUSED", 3) and "NO_WRITE" in res["reason"]
    assert "launch" not in ops(link)                                                 # before the launch, not after the guest has run
    assert res["reboot"]["ours"] is False                                            # never verified: the reboot rule did not count it as this run's own


def test_a_new_image_that_would_launch_another_firmware_never_launches(tmp_path):
    res, link, run = replay(tmp_path, "boot", fd_reply="fd: source=embedded rc=ok crc=0x00000001 tag=0123456789abcdef\n")
    assert (res["verdict"], res["exit_code"]) == ("REFUSED", 3) and "crc" in res["reason"] and "firmware" in res["reason"]
    assert "launch" not in ops(link) and res["reboot"]["ours"] is False


def test_a_launching_profile_needs_the_fd_line_a_probe_only_notes_its_absence(tmp_path):
    res, link, run = replay(tmp_path, "boot", fd_reply="unknown command (monitor help)\n")
    assert res["exit_code"] == 3 and "fd" in res["reason"] and "launch" not in ops(link)
    res, link, run = replay(tmp_path / "p", "probe", fd_reply="unknown command (monitor help)\n")
    assert res["exit_code"] == 0 and any("firmware" in w for w in res["warnings"])


# ------------------------------------------------------------------------------------------------ the device's checks before the handover
def test_a_crc_that_does_not_match_hands_nothing_over(tmp_path):
    res, link, run = replay(tmp_path, "probe", crc_bad=True)
    assert (res["verdict"], res["exit_code"]) == ("FAILED", 5) and "crc32" in res["reason"]
    assert [k["cmd"] for _, op, k in link.requests if op == "cycle"] == []            # no handover and no reboot: nothing was started
    assert res["left"]["m5"].startswith("not touched")


def test_a_device_that_refuses_the_image_gets_no_handover(tmp_path):
    res, link, run = replay(tmp_path, "probe", refuse_check=True)
    assert (res["verdict"], res["exit_code"]) == ("FAILED", 5) and "refuses" in res["reason"]
    assert "cycle" not in ops(link) and res["left"]["m5"].startswith("not touched")


def test_a_push_that_failed_is_not_waited_for(tmp_path):
    res, link, run = replay(tmp_path, "probe", push_ok=False)
    assert res["exit_code"] == 5 and "push" in res["reason"]
    assert not [m for m in mons(link) if m.startswith(("wait tadfu", "crc32", "sideload"))]
    assert "cycle" not in ops(link)


def test_the_console_of_a_run_that_never_handed_over_is_in_console_log(tmp_path):
    """Run tadfu-p1: runs/<label>/console.log had 0 lines while the M1 had the device's console (the tadfu progress and idle lines): the stream was never read before a
    failure. console.log is now the console of the image that ran last: here the held OpenBoot's, with a line that says so; console-old.log has it too."""
    res, link, run = replay(tmp_path, "probe", push_ok=False)
    con = (tmp_path / "console.log").read_text()
    assert con.startswith("--- no handover") and "openboot " + OLD_TAG in con
    assert "openboot " + OLD_TAG in (tmp_path / "console-old.log").read_text()
    assert res["console"]["old_lines"] >= 5 and res["console"]["lines"] == 0               # nothing of it was judged
    assert "internal-esp" not in res["milestones"] and "fatal" not in res["milestones"]


def test_the_console_is_read_during_the_push_not_only_at_the_end(tmp_path):
    res, link, run = replay(tmp_path, "probe")
    old = (tmp_path / "console-old.log").read_text()
    assert "[dbg] tadfu progress push=1" in old and "sideload: stage 1 quiesce debug core" in old       # the old image's last lines before the handover are kept
    new = (tmp_path / "console.log").read_text()
    assert not new.startswith("--- no handover") and "openboot " + NEW_TAG in new and "tadfu progress" not in new


def test_the_agents_own_console_log_is_pulled_back_as_a_safety_net(tmp_path, monkeypatch):
    """If the stream is lost the M1's con.log (every byte of the console, all sessions) is still there: it is fetched at the end, whatever the verdict."""
    class Pulls(TadfuRun):
        pull_m1_console = hw.Run.pull_m1_console
    calls = []

    def sh(cmd, **kw):
        calls.append(cmd)
        if cmd[0] == "scp":
            pathlib.Path(cmd[-1]).write_text("raw console of the M1 agent\n")
        return __import__("subprocess").CompletedProcess(cmd, 0, "", "")
    monkeypatch.setattr(hw, "sh", sh)
    res, link, run = replay(tmp_path, "probe", cls=Pulls)
    scp = [c for c in calls if c[0] == "scp"]
    assert len(scp) == 1 and scp[0][-2] == "%s:%s/run-t/con.log" % (hw.M1, hw.M1DIR) and scp[0][-1] == str(tmp_path / "console-m1.log")
    assert (tmp_path / "console-m1.log").read_text() == "raw console of the M1 agent\n" and res["logs"]["console_m1"] == "console-m1.log"
    calls.clear()
    monkeypatch.setattr(hw, "sh", lambda cmd, **kw: __import__("subprocess").CompletedProcess(cmd, 1, "", "no such file"))
    res, link, run = replay(tmp_path / "x", "probe", cls=Pulls)
    assert res["verdict"] == "OK" and res["logs"]["console_m1"] is None                      # a missing file is a note, never a verdict


class NoReceiver(TadfuRun):
    """A ref from before the sideload branch: its image has no code to receive a handover (the old image would hand over to something that never comes back)."""
    img_bytes = b"openboot\0usb-drd2: auto bring-up: done\0"


def test_a_ref_whose_image_cannot_receive_a_handover_is_refused_before_anything_is_pushed(tmp_path):
    res, link, run = replay(tmp_path, "probe", cls=NoReceiver)
    assert (res["verdict"], res["exit_code"]) == ("REFUSED", 3)
    assert res["reason"].startswith("main has no sideload receiver (merge a development stream)")           # the ref of the run
    assert "handover: this image was sideloaded" in res["reason"] and "sideload: TADFU ready" in res["reason"]
    assert ops(link) == ["state", "quit"]                                                                   # no attach, no window, no push, no handover
    assert res["left"]["m5"].startswith("not touched")


def test_the_receiver_check_is_on_the_image_that_was_built_not_on_the_object_or_the_ref_name(tmp_path):
    res, link, run = replay(tmp_path, "boot", cls=NoReceiver)
    assert res["exit_code"] == 3 and "launch" not in ops(link) and "tadfu_push" not in ops(link)
    ok, _, _ = replay(tmp_path / "ok", "probe")
    assert ok["verdict"] == "OK"


# ------------------------------------------------------------------------------------------------ the one VDM recovery of a silent monitor, and the record it reads
def put_state(state, image=None, age=60.0, label="prev"):
    hw.write_machine_state(state, image, label, "test", now=time.time() - age)


def the_state():
    return json.load(open(os.environ["HWRUN_STATE_FILE"]))


def test_a_teardown_reboot_that_failed_leaves_the_guest_of_the_runs_own_image_on_record(tmp_path):
    """The record is what the next run reads: a failed reboot does not make the machine `unknown` when this run knows what runs on it."""
    run, link = teardown_run(tmp_path, "guest-running", verified=True, reboot_fails=True)
    run.launched_at = 5.0
    run.teardown("HW", "x")
    assert run.res["left"]["m5"].startswith("REBOOT FAILED")
    assert (the_state()["state"], the_state()["image"]) == ("guest-running", "nowrite")
    (tmp_path / "b").mkdir()
    (tmp_path / "c").mkdir()
    run, link = teardown_run(tmp_path / "b", "held-idle", verified=True, reboot_fails=True)          # verified, nothing launched
    run.teardown("HW", "x")
    assert the_state()["state"] == "loading"
    run, link = teardown_run(tmp_path / "c", "guest-running", verified=False)                        # a guest of an image nobody verified: unknown
    run.teardown("HW", "x")
    assert the_state()["state"] == "unknown"


def test_no_node_at_all_is_left_alone_when_the_proxy_chain_is_asked_for(tmp_path):
    put_state("held-idle", age=30.0)
    res, link, run = replay(tmp_path, "probe", machine="absent", chain="proxy")
    assert res["exit_code"] == 5 and ops(link) == ["state", "quit"]


def test_never_after_the_handover(tmp_path):
    """The new image's monitor is silent: a guest of the new image may come (it did not), the machine is not this run's to cut with VDM."""
    res, link, run = replay(tmp_path, "probe", new_silent=True)
    assert res["exit_code"] != 0 and "vdm_recover" not in ops(link) and "vdm_emergency" not in ops(link)
    assert res["left"]["m5"].startswith("NOT rebooted")


def test_the_record_follows_the_run(tmp_path):
    seen = {}

    class Snap(FakeM5):
        def op_tadfu_push(self, kw):
            seen["push"] = the_state()
            return super().op_tadfu_push(kw)

        def op_launch(self, kw):
            seen["launch"] = the_state()
            return super().op_launch(kw)
    res, link, run = replay(tmp_path, "boot", link_cls=Snap)
    assert res["exit_code"] == 0
    assert seen["push"]["state"] == "loading" and seen["push"]["label"] == "t"          # a push is going, nothing launched
    assert (seen["launch"]["state"], seen["launch"]["image"]) == ("guest-running", "nowrite")      # written BEFORE the launch: a killed run leaves it
    assert the_state()["state"] == "held-idle" and "rebooted" in the_state()["why"]


def test_a_machine_with_a_running_guest_is_recorded_as_such(tmp_path):
    res, link, run = replay(tmp_path, "boot", machine="guest-running")
    assert res["exit_code"] == 9 and (the_state()["state"], the_state()["image"]) == ("guest-running", "unknown")


def test_a_dry_run_and_a_teardown_that_could_not_reboot_say_the_right_thing(tmp_path):
    run, link = teardown_run(tmp_path, "guest-running", verified=False)
    run.teardown("HW", "x")
    assert the_state()["state"] == "unknown" and "not rebooted" in the_state()["why"].lower()
    p = os.environ["HWRUN_STATE_FILE"]
    os.unlink(p)
    d = replay(tmp_path / "dry", "probe", dry_run=True)
    assert not os.path.exists(p)


def test_the_window_has_to_hold_the_object(tmp_path):
    class Small(FakeM5):
        def op_tadfu_window(self, kw):
            return dict(super().op_tadfu_window(kw), capacity=hw.STUB_PAGE + 100)
    link = Small("held-idle", object=TadfuRun.obj_bytes)
    run = TadfuRun(T.args("probe"), link=link, rundir=str(tmp_path))
    assert run.run() != 0 and "tadfu_push" not in ops(link)
    assert "window" in json.load(open(tmp_path / "result.json"))["reason"]


# ------------------------------------------------------------------------------------------------ what the machine is at the start
def test_a_running_guest_is_not_touched(tmp_path):
    res, link, run = replay(tmp_path, "boot", machine="guest-running")
    assert (res["verdict"], res["exit_code"]) == ("BUSY", 9)
    assert ops(link) == ["state", "quit"] and res["left"]["m5"].startswith("not touched")


def test_an_agent_that_read_no_monitor_state_is_busy_as_before(tmp_path):
    res, link, run = replay(tmp_path, "boot", machine="legacy-agent")
    assert (res["verdict"], res["exit_code"]) == ("BUSY", 9) and ops(link) == ["state", "quit"]


def test_a_silent_monitor_is_reopened_and_then_refused(tmp_path):
    res, link, run = replay(tmp_path, "boot", machine="silent")
    assert res["exit_code"] == 5 and "monitor" in res["reason"]
    assert "cycle" not in ops(link) and "tadfu_push" not in ops(link) and "vdm_emergency" not in ops(link)    # a KIS node exists: no VDM, nothing touched


def test_a_guest_that_shut_itself_down_is_rebooted_to_the_held_state_first(tmp_path):
    res, link, run = replay(tmp_path, "probe", machine="guest-off")
    assert (res["verdict"], res["exit_code"]) == ("OK", 0), res["reason"]
    cycles = [k["cmd"] for _, op, k in link.requests if op == "cycle"]
    assert cycles[0] == "reboot" and cycles[1].startswith("sideload image") and cycles[-1] == "reboot"
    assert res["machine"]["kind"] == "guest-off"


# ------------------------------------------------------------------------------------------------ a boot, and how the machine is left
def test_a_boot_launches_only_after_the_new_images_idle_event_and_reboots_its_guest(tmp_path):
    res, link, run = replay(tmp_path, "boot", milestone="kbd")
    assert (res["verdict"], res["exit_code"]) == ("OK", 0), res["reason"]
    ready = run.t0 + res["milestones"]["image-ready"]
    assert at(link, "launch") >= ready - 0.01                                        # the old image's console replay already had a `TADFU ready`: not that one
    assert [k["cmds"] for _, op, k in link.requests if op == "launch"] == [["uefi launch"]]
    assert res["boot_device"].startswith("stick ")
    assert res["left"]["m5"].startswith("held at the installed OpenBoot")
    assert [k["cmd"] for _, op, k in link.requests if op == "cycle"][-1] == "reboot"      # a no-write guest may be rebooted
    assert "usb ready" in [p["name"] for p in res["phases"] if p.get("skipped")]


def test_a_guest_that_boots_the_internal_esp_still_aborts_and_the_machine_is_rebooted(tmp_path):
    class Internal(FakeM5):
        def op_launch(self, kw):
            r = super().op_launch(kw)
            self.pending = [x for x in self.pending if "HD(2,GPT" not in str(x[2])]
            self.emit(self.clock + 1.0, {"t": "con", "l": "[1970-01-01 00:00:05] " + INTERNAL})
            return r
    link = Internal("held-idle", object=TadfuRun.obj_bytes)
    run = TadfuRun(T.args("boot"), link=link, rundir=str(tmp_path))
    assert run.run() == 11
    assert [k["cmd"] for _, op, k in link.requests if op == "cycle"][-1] == "reboot"     # ours: a no-write image, its guest may be cut


# ------------------------------------------------------------------------------------------------ the teardown rules
def teardown_run(tmp_path, machine, verified, chain="tadfu", **opt):
    link = FakeM5("held-idle", object=TadfuRun.obj_bytes, **opt)
    run = TadfuRun(T.args("boot"), link=link, rundir=str(tmp_path))
    run.chain, run.started, run.image_verified = chain, True, verified
    run.fd = None
    link.machine = machine
    link.guest = machine in ("guest-running", "guest-off")
    link.off = machine == "guest-off"
    link.image = "new" if verified else "old"
    return run, link


def test_the_reboot_is_refused_over_a_guest_of_an_image_that_is_not_verified(tmp_path):
    run, link = teardown_run(tmp_path, "guest-running", verified=False)
    kind, reason = run.teardown("HW", "x")
    assert "cycle" not in ops(link) and "vdm_emergency" not in ops(link)
    assert run.res["left"]["m5"].startswith("NOT rebooted") and "off=1" in run.res["left"]["m5"] and kind == "HW"


def test_the_reboot_is_allowed_once_the_guest_shut_itself_down(tmp_path):
    run, link = teardown_run(tmp_path, "guest-off", verified=False)
    run.teardown("HW", "x")
    assert [k["cmd"] for _, op, k in link.requests if op == "cycle"] == ["reboot"]
    assert run.res["left"]["m5"].startswith("held at the installed OpenBoot")


def test_the_reboot_is_allowed_over_the_runs_own_verified_guest(tmp_path):
    run, link = teardown_run(tmp_path, "guest-running", verified=True)
    run.teardown("OK", "")
    assert [k["cmd"] for _, op, k in link.requests if op == "cycle"] == ["reboot"]


def test_a_refused_teardown_reboot_makes_an_ok_run_fail(tmp_path):
    run, link = teardown_run(tmp_path, "guest-running", verified=False)
    kind, reason = run.teardown("OK", "")
    assert kind == "HW" and "reboot" in reason


def test_a_run_that_started_nothing_leaves_the_machine_alone(tmp_path):
    run, link = teardown_run(tmp_path, "held-idle", verified=False)
    run.started = False
    run.teardown("HW", "x")
    assert ops(link) == ["quit"] and run.res["left"]["m5"].startswith("not touched")


# ------------------------------------------------------------------------------------------------ the TZ gate sees the new image's boot
TZ = ("[uptime 860.4] MMU: Unmapping TZ region-id-2 at 0x10bd9a60000..0x10bff260000\n"
      "[uptime 860.5] MMU: Unmapping TZ region-id-4 at 0x10bc8aa8000..0x10bcaaf0000\n")


def test_the_tz_gate_reads_the_new_images_console_and_its_ring(tmp_path):
    """The new image's first lines may never reach the console (run sl-c34 delivered none of the lines before its KIS session): the ring in RAM has them."""
    res, link, run = replay(tmp_path, "probe", tz=True, ring=TZ)
    assert res["tz_gate"] == "PASS", res["tz_gate"]
    assert (tmp_path / "ring-boot.txt").exists()
    res2, _, _ = replay(tmp_path / "b", "probe", tz=True, ring="nothing useful\n")
    assert res2["tz_gate"].startswith("FAILED") and res2["exit_code"] == 8


FROZEN_LOG = ("2026-11-14 09:37:44.1 kernel: Debug USB: bulk OUT endpoint 0x01 transfer timeout, 13312 of 16384 bytes\n"
              "2026-11-14 09:37:45.2 deviceinterfaced: command already exists in pending commands queue headerFirstWord 0x10a01001\n")


def kicks(link):
    return ops(link).count("kick")

