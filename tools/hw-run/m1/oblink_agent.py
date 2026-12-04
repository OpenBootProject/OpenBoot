#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""hw-run's M1 agent for --link oblink: the same JSON-lines requests as hwrun_m1.py (state, attach, mon, tadfu_window, tadfu_push, cycle, ping, shell, launch,
quit), answered through oblinkd's control socket (tools/oblink, plain-USB CDC link: no KIS nodes, no VDM, no m1n1 proxy, no macvdmtool).
Usage: oblink_agent.py <rundir>   (oblinkd runs on this M1; OBLINK_CTL=host:port, default 127.0.0.1:7766)

The ops that can put a VDM on the wire or touch a KIS node (reset, native_kis, vdm_*, ...) are refused here, not inherited: nothing in this
agent can send a macvdmtool command. A machine that is not reachable over OBLink is `absent` to hw-run (no node), which stops the run."""
import base64, json, os, re, socket, sys, threading, time, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import hwrun_m1 as m1                                  # noqa: E402

CTL = os.environ.get("OBLINK_CTL", "127.0.0.1:7766")
WINDOW_RE = re.compile(r"^(?:tadfu|sideload): window=0x([0-9a-f]+)\+0x([0-9a-f]+)", re.M)
ALLOWED = {"state", "attach", "mon", "ping", "tadfu_window", "tadfu_push", "cycle", "shell", "launch", "link_stats", "kick", "fbshot", "key", "type", "port_hold"}
TRANSFER = 8192                                         # the link's chunk (HELLO_REPLY max_chunk), reported as the window's transfer size


class CtlError(Exception):
    pass


def ctl(op, sock_timeout=30, daemon=None, **kw):
    """One request to oblinkd; the last (non-event) line of the reply as a dict. Progress events are skipped."""
    host, port = (daemon or CTL).rsplit(":", 1)
    req = dict(kw, op=op)
    try:
        s = socket.create_connection((host, int(port)), timeout=10)
    except OSError as e:
        raise CtlError("oblinkd is not reachable at %s: %s" % (daemon or CTL, e))
    try:
        s.settimeout(sock_timeout)
        s.sendall((json.dumps(req) + "\n").encode())
        f = s.makefile("r")
        for line in f:
            o = json.loads(line)
            if "event" not in o:
                return o
        raise CtlError("oblinkd closed the connection without a reply to %s" % op)
    except OSError as e:
        raise CtlError("oblinkd %s: %s" % (op, e))
    finally:
        s.close()


class OblinkAgent(m1.Agent):
    def __init__(self, rundir, addr=None):
        super().__init__(rundir)
        self.addr = addr
        self.con_off = None
        self.con_epoch = None
        for name in [n for n in dir(m1.Agent) if n.startswith("op_") and n[3:] not in ALLOWED]:
            setattr(self, name, self.refuse)

    def refuse(self, r):
        return {"ok": False, "why": "not available over OBLink (no VDM, no KIS node, no m1n1 proxy)"}

    def c(self, op, sock=30, **kw):
        """sock: the socket's patience in s; the daemon op's own `timeout` key goes in kw."""
        return ctl(op, sock_timeout=sock, daemon=self.addr, **kw)

    # ------------------------------------------------------------ monitor
    def mon(self, cmd, idle=20, total=120, stop_on=None):
        """(text, final): final is the monitor's status when the command ended, None when there was no final reply (a timeout, a link that went away)."""
        try:
            r = self.c("send-monitor", sock=total + 15, cmd=cmd, idle=idle, total=total)
        except CtlError:
            return "", None
        return r.get("text", ""), (r.get("status") if r.get("ok") else None)

    def op_mon(self, r):
        t0 = time.time()
        text, final = self.mon(r["cmd"], r.get("idle", 20), r.get("total", 120))
        return {"ok": final is not None, "text": text, "s": round(time.time() - t0, 2)}

    def read_mem(self, addr, n):
        """n bytes at addr through the monitor's guarded `rd64` (one command per 8 bytes, ~1 ms each over OBLink: 6 KB = about 1 s). The value is printed as 0x<hex> of a little-endian u64."""
        out = bytearray()
        for off in range(0, n, 8):
            text, final = self.mon("rd64 0x%x" % (addr + off), 5, 10)
            m = re.search(r"0x([0-9a-fA-F]{1,16})\s*$", text.strip())
            if final is None or not m:
                raise RuntimeError("rd64 at +%d failed: %s" % (off, text.strip()[:80]))
            out += int(m.group(1), 16).to_bytes(8, "little")
        return bytes(out[:n])

    def op_fbshot(self, r):
        """`fbshot <mode> <scale>` on the debug core, then the RGB565 RLE picture it left in the DBG region, read with rd64 and checked against the printed crc32 (the same reply as the KIS agent's)."""
        why = ""
        for attempt in range(3):
            t0 = time.time()
            text, _ = self.mon(("fbshot %s %s" % (r.get("mode", "gop"), r.get("scale", 16))).replace("fb ", ""), 30, 90)
            m = re.search(r"fbshot: .*", text)
            f = (lambda k: re.search(r" %s=(\S+)" % k, m.group(0))) if m else None
            try:
                w, h, n, a, crc = (f(k).group(1) for k in ("w", "h", "bytes", "addr", "crc32"))
                data = self.read_mem(int(a, 0), int(n, 0))
                if zlib.crc32(data) != int(crc, 0):
                    raise RuntimeError("crc mismatch")
                return {"ok": True, "w": int(w), "h": int(h), "rle": base64.b64encode(data).decode(), "s": round(time.time() - t0, 2)}
            except Exception as e:
                why = "%s: %s" % (e, text.strip()[:160])
                time.sleep(0.5)
        return {"ok": False, "why": why}

    def op_kick(self, r):
        """There is no tty to close and reopen on this link (the console is oblinkd's ring, events not a stalled push): the kick is an `info` that proves the monitor answers."""
        text, final = self.mon("info", 3, 5)
        return {"ok": final is not None, "text": text}

    def op_ping(self, r):
        try:
            d = self.c("ping", sock=15, timeout=r.get("timeout", 2))
        except CtlError as e:
            return {"ok": False, "why": str(e)}
        return d

    # ------------------------------------------------------------ state
    def op_state(self, r):
        """link: the OBLink device answers a PING (the link is the node); ms/info: what the monitor says."""
        res = {"link": False}
        try:
            p = self.c("ping", sock=15)
        except CtlError as e:
            return dict(res, why=str(e))
        if not p.get("ok"):
            return dict(res, why=p.get("why", "no PONG"))
        res["link"] = True
        res["ms"] = self.read_ms()
        res["info"] = self.read_info() if res["ms"] else ""
        return res

    # ------------------------------------------------------------ console
    def start_console(self):
        if self.con_thread and self.con_thread.is_alive():
            return
        self.con_stop.clear()
        self.con_thread = threading.Thread(target=self.console_loop, daemon=True)
        self.con_thread.start()

    def stop_console(self):
        self.con_stop.set()
        if self.con_thread:
            self.con_thread.join(timeout=2)
            self.con_thread = None

    def close_rsp(self):
        pass

    def console_loop(self):
        """The device's console ring from the daemon (console-read): one `console-open` per attach epoch (a new image or a re-held one), whole lines as `con` messages."""
        f = open(os.path.join(self.dir, "con.log"), "ab")
        buf = ""
        while not self.con_stop.is_set():
            try:
                r = self.c("console-read", sock=10, since=self.con_off if self.con_off is not None else 0, timeout=0.5)
            except CtlError:
                time.sleep(0.2)
                continue
            if not r.get("ok"):
                if self.con_epoch is not None:
                    self.con_epoch = None
                    self.con_off = None
                    if buf:
                        m1.emit({"t": "con", "l": buf})
                        buf = ""
                    m1.emit({"t": "ev", "n": "console-closed"})
                time.sleep(0.2)
                continue
            if r.get("epoch") != self.con_epoch:
                self.con_epoch, self.con_off = r.get("epoch"), 0
                self.con_session += 1
                self.con_opened.set()
                m1.emit({"t": "ev", "n": "console-open", "session": self.con_session})
                continue
            text = r.get("text", "")
            self.con_off = r.get("offset", self.con_off)
            if text:
                f.write(text.encode()); f.flush()
                buf += text
                *lines, buf = buf.split("\n")
                for ln in lines:
                    m1.emit({"t": "con", "l": ln.rstrip("\r")})
            else:
                time.sleep(0.1)

    # ------------------------------------------------------------ the sideload path
    def op_tadfu_window(self, r):
        """The device's sideload window from the monitor's `kis tadfu` line (`tadfu: window=0x<base>+0x<size> ...`), waited for up to `wait` s (it is empty until the main loop has scanned its candidate block)."""
        end = time.time() + int(r.get("wait", 0))
        while True:
            text, final = self.mon("sideload window", 5, 10)
            mt = WINDOW_RE.search(text or "")
            if not mt:      # TODO(remove with the installed e007e24b2): an image built before 2026-12-03 has only `kis tadfu` (`tadfu: window=...`)
                text, final = self.mon("kis tadfu", 5, 10)
                mt = WINDOW_RE.search(text or "")
            if mt and int(mt.group(2), 16):
                base, size = int(mt.group(1), 16), int(mt.group(2), 16)
                return {"ok": True, "iface": 0, "base": "0x%x" % base, "end": "0x%x" % (base + size), "capacity": size, "transfer": TRANSFER}
            if time.time() >= end:
                return {"ok": False, "why": "the device reports no sideload window (`kis tadfu`: %s)" % ((text or "no reply").strip()[:120])}
            time.sleep(0.5)

    def op_tadfu_push(self, r):
        if not m1.blob_ok(r["file"]):
            return {"ok": False, "why": "the file to push %s does not have the sha256 it is named by: nothing is pushed" % r["file"]}
        if not m1.PLAIN_HEX.fullmatch(str(r["addr"])):
            return {"ok": False, "why": "the address %r is not plain hex (0x...)" % (r["addr"],)}
        t = int(r.get("timeout", 120))
        t0 = time.time()
        try:
            d = self.c("push-image", sock=t + 60, path=r["file"], addr=r["addr"], timeout=t)
        except CtlError as e:
            return {"ok": False, "why": str(e), "text": str(e)}
        ok = bool(d.get("ok"))
        text = ("crc %08x bytes %s retransmits %s attempts %s" % (d.get("crc", 0), d.get("bytes"), d.get("retransmits"), d.get("attempts", 1))) if ok else d.get("why", "")
        return {"ok": ok, "text": text, "s": round(time.time() - t0, 2), "rc": 0 if ok else 1, **({} if ok else {"why": "push-image failed: %s" % text})}

    def op_cycle(self, r):
        """A monitor command after which the target machine restarts (`sideload image ...`, `reboot`): accepted when the monitor says `expect` or, when the link went away
        before the text reached us, when the device detached after the command (accepted_by=removal); then the return is by events: the daemon's removal and its next arrival."""
        cmd, expect, kind = r["cmd"], r["expect"], r.get("kind", "handover")
        st0 = self.c("status", sock=10)
        d0, a0 = st0.get("detached", 0), st0.get("attached", 0)
        session0 = self.con_session
        text, _ = self.mon(cmd, r.get("idle", 40), r.get("total", 60))
        out = {"text": text, "session_before": session0, "accepted": expect in text}
        gone_s = None
        t0 = time.time()
        rm = self.c("wait-removal", sock=r.get("gone", 60) + 15, since=d0, timeout=r.get("gone", 60))
        if rm.get("ok"):
            gone_s = round(time.time() - t0, 2)
            if not out["accepted"]:
                out["accepted"], out["accepted_by"] = True, "removal"
        if not out["accepted"]:
            return dict(out, ok=False, why="the monitor did not say %r: %s" % (expect, text.strip()[:200] or "no reply"))
        if kind in ("handover", "handover-to-native"):
            self.started_tadfu = True
        if gone_s is None:
            return dict(out, ok=False, why="the OBLink device did not go away within %s s of the reply" % r.get("gone", 60))
        t1 = time.time()
        ar = self.c("wait-arrival", sock=r.get("back", 180) + 15, since=a0, timeout=r.get("back", 180))
        if not ar.get("ok"):
            return dict(out, ok=False, why="the OBLink device did not come back within %s s" % r.get("back", 180), gone_s=gone_s)
        if kind == "reboot":
            self.started_tadfu = False
        end = time.time() + 5                         # the console thread's next epoch: the new session the host counts on
        while self.con_thread and self.con_thread.is_alive() and self.con_session <= session0 and time.time() < end:
            time.sleep(0.05)
        return dict(out, ok=True, gone_s=gone_s, back_s=round(time.time() - t1, 2), session=self.con_session)

    def op_port_hold(self, r):
        """hw-run wait-hold over OBLink, read-only (oblinkd PINGs only; no VDM, no reboot, no port ioreg): the M5 is back in the hold when the device answers a PING and
        keeps answering for `quiet` s. need_bounce (the reboot was sent just now): the link must first be seen gone (a PING that fails) or on a new attach epoch, and the quiet
        counts from the re-attach. `count` is the number of attaches this request saw (baseline 0). Ends at `ceiling` s with the last state in `why`."""
        ceiling, quiet = float(r.get("ceiling", 90)), float(r.get("quiet", 15))
        need_bounce = bool(r.get("need_bounce"))
        t0 = time.time()
        events, count, up_since, bounced, bounce_s, last = [], 0, None, not need_bounce, None, "no PONG yet"
        was_up = None
        gate = threading.Event()

        def ev(name, detail):
            events.append([round(time.time() - t0, 1), name, detail])

        while time.time() - t0 < ceiling:
            try:
                p = self.c("ping", sock=15, timeout=1)
            except CtlError as e:
                p = {"ok": False, "why": str(e)}
            now = time.time()
            if p.get("ok"):
                last = "OBLink answers"
                if was_up is not True:
                    count += 1
                    ev("link-up", "OBLink answers a PING (attach %d)" % count)
                    if need_bounce and was_up is False and not bounced:
                        bounced, bounce_s = True, round(now - t0, 1)
                        ev("link-bounce", "the link went away and came back")
                    if bounced:
                        up_since = now
                    was_up = True
                if bounced and up_since is None:
                    up_since = now
                if bounced and now - up_since >= quiet:
                    ev("link-quiet", "answering for %.1f s" % (now - up_since))
                    return {"ok": True, "waited_s": round(now - t0, 1), "bounced": need_bounce, "bounce_s": bounce_s, "count": count, "baseline": 0, "events": events}
            else:
                last = p.get("why", "no PONG")
                if was_up is not False:
                    ev("link-down", last)
                    was_up, up_since = False, None
            gate.wait(0.5)
        return {"ok": False, "why": "the OBLink device did not answer a PING for %d s within %d s (last: %s)" % (quiet, ceiling, last), "events": events}

    def op_link_stats(self, r):
        try:
            return {"ok": True, "stats": self.c("status", sock=10).get("stats")}
        except CtlError as e:
            return {"ok": False, "why": str(e)}


if __name__ == "__main__":
    args = [x for x in sys.argv[1:] if x != "--no-quiet-shortcut"]
    if len(args) != 1:
        print(__doc__)
        sys.exit(2)
    os.makedirs(args[0], exist_ok=True)
    OblinkAgent(args[0]).serve(watch=False)
