# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""oblinkd core: supervises the port (arrival, handshake, removal, reconnect) and implements the operations."""
import re
import threading
import time

from . import discovery, push as pushmod, vbus as vbusmod
from .link import Link, LinkDown
from .monsched import MonStuck, MonTimeout

LONG_CRC_BYTES = 64 << 10      # crc32 over more than this is a long command


class Daemon:
    def __init__(self, watcher, opener=None, vbus_location=None, vbus_port=None, hello_interval=0.5, log=None):
        self.w = watcher
        self.opener = opener
        self.vbus_location, self.vbus_port = vbus_location, vbus_port
        self.hello_interval = hello_interval
        self.log = log or (lambda m: None)
        self.cv = threading.Condition()
        self.link = None              # Link with a ready handshake, or None
        self.port = None
        self.attached = 0             # count of completed handshakes (the arrival event hw-run waits on)
        self.detached = 0
        self.last_error = None
        self.leases = {}              # lease name -> connection token (a TCP connection of the front end); only "kd" exists
        self.lease_gap_ms = 0         # the longest gap a forced long command caused while a lease was held (told to the lease holder)
        self.lease_lock = threading.Lock()
        self.console_epoch = 0        # bumps when a new Link starts: console offsets restart (see console-tail)
        self._stop = threading.Event()
        self.t = threading.Thread(target=self._supervise, daemon=True, name="oblink-sup")

    def start(self):
        self.w.start()
        self.t.start()
        return self

    def stop(self):
        self._stop.set()
        self.w.stop()
        with self.cv:
            self.cv.notify_all()
        if self.link:
            self.link.close()

    # ------------------------------------------------------------------ supervisor
    def _supervise(self):
        while not self._stop.is_set():
            path = self.w.wait_present(1.0)
            if not path:
                continue
            try:
                link = Link(path, opener=self.opener, hello_interval=self.hello_interval, log=self.log)
            except Exception as e:
                self.last_error = "open %s: %s" % (path, e)
                # the port is listed but not openable yet (enumeration in progress): wait for a change, no blind sleep
                self.w.wait_gone(0.3)
                continue
            self.log("opened %s" % path)
            with self.cv:
                self.port = path
                self.console_epoch += 1
            try:
                # handshake, but give up when the port vanishes
                while not self._stop.is_set():
                    try:
                        if link.wait_ready(1.0):
                            break
                    except LinkDown:
                        raise
                    if self.w.current != path:
                        raise LinkDown("port gone before handshake")
                else:
                    return
                with self.cv:
                    self.link = link
                    self.attached += 1
                    self.cv.notify_all()
                self.log("ready %s %s" % (path, link.hello))
                while not link.dead and not self._stop.is_set():
                    with link.cv:
                        link.cv.wait(0.5)
                    if self.w.current != path and not link.dead:
                        break
            except LinkDown as e:
                self.last_error = str(e)
            finally:
                with self.cv:
                    if self.link is link:
                        self.link = None
                        self.detached += 1
                    self.port = None
                    self.cv.notify_all()
                link.close()
                self.log("closed %s" % path)

    # ------------------------------------------------------------------ helpers
    def wait_link(self, timeout):
        end = time.monotonic() + timeout
        with self.cv:
            while self.link is None:
                left = end - time.monotonic()
                if left <= 0:
                    return None
                self.cv.wait(left)
            return self.link

    def need(self, timeout=0.0):
        l = self.wait_link(timeout) if timeout else self.link
        if l is None:
            raise LinkDown("no OBLink device attached")
        return l

    # ------------------------------------------------------------------ operations (each returns a dict)
    def op_status(self, r):
        l = self.link
        d = {"ok": True, "connected": l is not None, "port": self.port, "attached": self.attached, "detached": self.detached,
             "arrivals_seen": self.w.arrivals, "removals_seen": self.w.removals, "last_error": self.last_error,
             "epoch": self.console_epoch, "vid_pid": "%04x:%04x" % (self.w.vid, self.w.pid)}
        if l:
            d.update(hello=l.hello, stats=dict(l.stats, **l.dec.stats), console_offset=l.console_end())
        return d

    def op_wait_arrival(self, r):
        """Return when a handshake completes. `since`: the `attached` counter the caller saw (default: now, so only a NEW arrival counts);
        since=-1 returns at once if a device is attached."""
        since = r.get("since")
        timeout = float(r.get("timeout", 60))
        end = time.monotonic() + timeout
        with self.cv:
            if since is None:
                since = self.attached
            while True:
                if (self.link is not None) if since < 0 else (self.attached > since):
                    l = self.link
                    return {"ok": True, "port": self.port, "attached": self.attached, "hello": l.hello if l else None}
                left = end - time.monotonic()
                if left <= 0:
                    return {"ok": False, "why": "no arrival within %gs" % timeout, "attached": self.attached}
                self.cv.wait(left)

    def op_wait_removal(self, r):
        since = r.get("since")
        timeout = float(r.get("timeout", 60))
        end = time.monotonic() + timeout
        with self.cv:
            if since is None:
                since = self.detached
            while self.detached <= since:
                left = end - time.monotonic()
                if left <= 0:
                    return {"ok": False, "why": "no removal within %gs" % timeout, "detached": self.detached}
                self.cv.wait(left)
            return {"ok": True, "detached": self.detached}

    def drop_conn(self, conn):
        """A front-end connection closed: its leases go with it."""
        with self.lease_lock:
            for k in [k for k, v in self.leases.items() if v == conn]:
                del self.leases[k]

    def op_lease(self, r):
        """Exclusive claim on the writer side of a stream. `kd`: the guest's virtual UART rings have ONE host-side writer (`kd poll`), so only one
        connection may poll. Bound to the TCP connection and released when it closes. Bytes a `kd poll` took from the guest TX ring and handed to a
        connection that then died are gone: the next holder sees a gap and the kd protocol resynchronises."""
        name, action, conn = r.get("name", "kd"), r.get("action", "status"), r.get("_conn")
        if name != "kd":
            return {"ok": False, "why": "unknown lease %r" % name}
        with self.lease_lock:
            holder = self.leases.get(name)
            mine = holder is not None and holder == conn
            if action == "take":
                if holder is not None and not mine:
                    return {"ok": False, "why": "kd lease held by another client"}
                self.leases[name] = conn
                return {"ok": True, "held": True}
            if action == "drop":
                if holder is not None and not mine:
                    return {"ok": False, "why": "kd lease held by another client"}
                self.leases.pop(name, None)
                return {"ok": True, "held": False}
            return {"ok": True, "held": mine, "held_by_other": holder is not None and not mine, "last_gap_ms": self.lease_gap_ms}

    @staticmethod
    def _is_long(cmd):
        """Commands that can hold the single device monitor slot for seconds: they would starve the kd heartbeat (3 s window)."""
        w = cmd.split()
        if not w:
            return False
        if w[0] == "wait":
            return True
        if w[0] == "prof" and len(w) > 1 and w[1] == "dump":
            return True
        if w[0] == "crc32" and len(w) > 2:
            try:
                return int(w[2], 0) > LONG_CRC_BYTES
            except ValueError:
                return False
        return False

    def op_send_monitor(self, r):
        cmd, conn = r["cmd"], r.get("_conn")
        prio = "kd" if r.get("prio") == "kd" else "normal"
        w = cmd.split()
        with self.lease_lock:
            holder = self.leases.get("kd")
        mine = holder is not None and holder == conn
        if w[:2] == ["kd", "poll"] or prio == "kd":
            if not mine:
                return {"ok": False, "text": "", "why": "kd lease held by another client" if holder is not None else "kd lease needed (op lease name=kd action=take)"}
        force_long = bool(r.get("force_long"))
        if holder is not None and self._is_long(cmd) and not force_long:
            return {"ok": False, "text": "", "why": "refused while a kd lease is held (use --force-long): %s" % cmd.split()[0]}
        t0 = time.monotonic()
        try:
            l = self.need(float(r.get("wait", 0)))
            text, st, waited = l.monitor_ex(cmd, float(r.get("idle", 20)), float(r.get("total", 120)), prio)
        except LinkDown as e:
            return {"ok": False, "why": "link down: %s" % e, "text": ""}
        except MonStuck:
            return {"ok": False, "why": "monitor busy (device did not finish)", "text": ""}
        except MonTimeout:
            return {"ok": False, "why": "monitor busy (lock wait timeout)", "text": ""}
        d = {"ok": st is not None, "text": text, "status": st, "waited_ms": waited, **({} if st is not None else {"why": "no final reply (timeout)"})}
        if holder is not None and force_long and self._is_long(cmd):
            d["kd_gap_ms"] = int((time.monotonic() - t0) * 1000) - waited
            self.lease_gap_ms = max(self.lease_gap_ms, d["kd_gap_ms"])
        return d

    def op_info(self, r):
        d = self.op_send_monitor({"cmd": "info", "idle": r.get("idle", 10), "total": r.get("total", 30), "wait": r.get("wait", 0)})
        if d.get("ok"):
            kv = {}
            for line in d["text"].splitlines():
                m = re.match(r"^([A-Za-z][\w ]*?):\s*(.*)$", line)
                if m:
                    kv[m.group(1)] = m.group(2)
            d["fields"] = kv
            l = self.link
            d["hello"] = l.hello if l else None
        return d

    def op_ping(self, r):
        """PING/PONG round trip: proves the device-to-host path for a non-console frame. timeout default 2 s."""
        try:
            l = self.need(float(r.get("wait", 0)))
            t0 = time.monotonic()
            ok = l.ping(float(r.get("timeout", 2)))
        except LinkDown as e:
            return {"ok": False, "why": "link down: %s" % e}
        return {"ok": ok, "rtt_ms": round((time.monotonic() - t0) * 1000, 1), **({} if ok else {"why": "no PONG"})}

    def op_replay(self, r):
        """Ask the device for the console ring from its start (a new HELLO makes it replay: OBL_CAP_REPLAY) and return the text that follows.
        Reads until the stream is quiet for `quiet` s (default 1.0) or `total` s (default 15). The text also stays in the console ring (console-read since=0)."""
        try:
            l = self.need(float(r.get("wait", 0)))
            start = l.console_end()
            with l.cv:
                l.hello = None
            l._send_hello()
            if not l.wait_ready(float(r.get("hello_timeout", 5))):
                return {"ok": False, "why": "no HELLO_REPLY"}
            quiet = float(r.get("quiet", 1.0))
            end = time.monotonic() + float(r.get("total", 15))
            since, text, truncated = start, b"", False
            while time.monotonic() < end:
                data, since, trunc = l.console_read(since, quiet)
                truncated = truncated or trunc
                if not data:
                    break
                text += data
        except LinkDown as e:
            return {"ok": False, "why": "link down: %s" % e}
        return {"ok": True, "text": text.decode("utf-8", "replace"), "offset": since, "truncated": truncated, "epoch": self.console_epoch, "hello": l.hello}

    def op_push_image(self, r, progress=None):
        """r: path (a file readable by the daemon), addr (hex string or int, optional), chunk, reconnects (resume attempts after a link drop,
        default 3), timeout."""
        path = r["path"]
        with open(path, "rb") as f:
            data = f.read()
        addr = r.get("addr", 0)
        addr = int(addr, 16) if isinstance(addr, str) else int(addr)
        tries = int(r.get("reconnects", 3)) + 1
        timeout = float(r.get("timeout", 300))
        res = None
        why = None
        for i in range(tries):
            a0 = self.attached
            try:
                l = self.need(float(r.get("wait", 0)))
                a0 = self.attached
                res = pushmod.push(l, data, addr=addr, chunk=r.get("chunk"), timeout=timeout, progress=progress)
                res["attempts"] = i + 1
                return res
            except LinkDown as e:
                why = "link down: %s" % e
                # resume: wait for the device to re-attach (an event), then run the push again; the device reports what it already holds
                a = self.op_wait_arrival({"since": a0, "timeout": float(r.get("rewait", 60))})
                if not a["ok"]:
                    return {"ok": False, "why": why + "; no re-attach", "attempts": i + 1}
            except pushmod.PushError as e:
                return {"ok": False, "why": str(e)}
        return {"ok": False, "why": why or "push failed", "attempts": tries}

    def op_vbus_cycle(self, r):
        try:
            action = r.get("action", "cycle")
            res = vbusmod.vbus(action, r.get("location", self.vbus_location), r.get("port", self.vbus_port), r.get("delay", 2))
        except vbusmod.VbusError as e:
            return {"ok": False, "why": str(e)}
        res["ok"] = True
        return res

    def op_console_read(self, r):
        """One read of the console ring from absolute offset `since` (default: the end now). Returns text (utf-8, replace), offset, truncated."""
        l = self.link
        if l is None:
            return {"ok": False, "why": "no OBLink device attached"}
        since = r.get("since")
        if since is None:
            since = l.console_end()
        data, off, trunc = l.console_read(int(since), float(r.get("timeout", 0)))
        return {"ok": True, "text": data.decode("utf-8", "replace"), "offset": off, "truncated": trunc, "epoch": self.console_epoch}
