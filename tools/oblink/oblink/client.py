# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Client of oblinkd's TCP front end (PROTOCOL.md section 8) for host tools (kdbridge, el2crash).

Errors a caller can rely on:
  TimeoutError     the device sent no MON_END in time (or no arrival came)
  ConnectionError  the link is down, the daemon is gone or the connection was reset (never a bare OSError)
  RuntimeError     the request was refused or failed: the text is the daemon's `why` or the device's error text (E01, busy, lease refused)

One TCP reconnect per request, only where replaying cannot repeat a side effect: when the old connection is already dead before the request is
sent (a held kd lease is taken again first). A connection lost after the request went out is reported as ConnectionError and the request is not
repeated (a `kd poll` carries bytes for the guest).
"""
import json
import os
import select
import socket
import threading

DEFAULT_PORT = 7766


def _addr(host, port):
    if host is None:
        ctl = os.environ.get("OBLINK_CTL", "127.0.0.1:%d" % DEFAULT_PORT)
        host, _, p = ctl.rpartition(":")
        return host or "127.0.0.1", int(p)
    return host, int(port if port is not None else DEFAULT_PORT)


class Oblink:
    def __init__(self, host=None, port=None, connect_timeout=5.0):
        self.host, self.port = _addr(host, port)
        self.connect_timeout = connect_timeout
        self._sock = None
        self._buf = b""
        self._lock = threading.Lock()
        self._leases = set()
        self._n = 0

    # ------------------------------------------------------------------ plumbing
    def _connect(self):
        try:
            s = socket.create_connection((self.host, self.port), self.connect_timeout)
        except OSError as e:
            raise ConnectionError("oblinkd %s:%d: %s" % (self.host, self.port, e))
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self._sock, self._buf = s, b""

    def _dead(self):
        """True when the connection is known to be closed (EOF or error pending) before we send anything."""
        s = self._sock
        if s is None:
            return True
        try:
            r, _, _ = select.select([s], [], [], 0)
            if r:
                return True              # readable with no request outstanding: EOF (or stray data we never asked for)
        except (OSError, ValueError):
            return True
        return False

    def close(self):
        with self._lock:
            self._drop()

    def _drop(self):
        s, self._sock, self._buf = self._sock, None, b""
        if s:
            try:
                s.close()
            except OSError:
                pass

    def _readline(self, timeout):
        s = self._sock
        s.settimeout(timeout)
        while b"\n" not in self._buf:
            d = s.recv(65536)
            if not d:
                raise ConnectionError("oblinkd closed the connection")
            self._buf += d
        line, _, self._buf = self._buf.partition(b"\n")
        return line

    def _roundtrip(self, req, timeout):
        self._n += 1
        req = dict(req, id=self._n)
        try:
            self._sock.sendall((json.dumps(req) + "\n").encode())
        except OSError as e:
            raise _Unsent(e)
        try:
            while True:
                try:
                    line = self._readline(timeout)
                except socket.timeout:
                    raise TimeoutError("oblinkd: no reply to %s within %.1f s" % (req["op"], timeout))
                o = json.loads(line)
                if o.get("id") == req["id"] and "event" not in o:
                    return o
        except (OSError, ValueError) as e:
            if isinstance(e, (TimeoutError, ConnectionError)):
                raise
            raise ConnectionError("oblinkd: %s" % e)

    def _call(self, req, timeout=30.0):
        with self._lock:
            try:
                if self._dead():
                    self._drop()
                    self._connect()
                    for name in sorted(self._leases):
                        r = self._roundtrip({"op": "lease", "name": name, "action": "take"}, 10)
                        if not r.get("ok"):
                            self._leases.discard(name)
                            raise RuntimeError("lease %s lost: %s" % (name, r.get("why")))
                try:
                    return self._roundtrip(req, timeout)
                except _Unsent as e:
                    raise ConnectionError("oblinkd: %s" % e.args[0])
            except (ConnectionError, TimeoutError):
                self._drop()
                raise

    @staticmethod
    def _raise(r):
        why = r.get("why", "failed")
        if why.startswith("link down") or why.startswith("no OBLink device"):
            raise ConnectionError(why)
        if why.startswith("no final reply") or why.startswith("no arrival"):
            raise TimeoutError(why)
        raise RuntimeError(why)

    # ------------------------------------------------------------------ operations
    def mon_status(self, cmd, total=5.0, prio=None, force_long=False):
        """-> (text, status): status 0 OK, 1 E01, 0x10 busy. Raises as described in the module docstring."""
        req = {"op": "send-monitor", "cmd": cmd, "idle": total, "total": total}
        if prio:
            req["prio"] = prio
        if force_long:
            req["force_long"] = True
        r = self._call(req, total + 15)
        if not r.get("ok"):
            self._raise(r)
        self.last_waited_ms = r.get("waited_ms", 0)
        return r["text"], r["status"]

    def mon(self, cmd, total=5.0, prio=None, force_long=False):
        text, st = self.mon_status(cmd, total, prio, force_long)
        if st == 0x10:
            raise RuntimeError("monitor busy (device status 0x10)")
        if st:
            raise RuntimeError(text.strip() or "monitor error status %d" % st)
        return text

    def lease(self, name="kd"):
        r = self._call({"op": "lease", "name": name, "action": "take"})
        if not r.get("ok"):
            self._raise(r)
        self._leases.add(name)

    def drop_lease(self, name="kd"):
        r = self._call({"op": "lease", "name": name, "action": "drop"})
        self._leases.discard(name)
        if not r.get("ok"):
            self._raise(r)

    def status(self):
        return self._call({"op": "status"})

    def wait_arrival(self, timeout=60.0, since=None):
        req = {"op": "wait-arrival", "timeout": timeout}
        if since is not None:
            req["since"] = since
        r = self._call(req, timeout + 10)
        if not r.get("ok"):
            self._raise(r)
        return r


class _Unsent(Exception):
    pass
