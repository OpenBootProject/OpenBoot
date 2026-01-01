# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Localhost TCP front end: one JSON object per line in, one or more per line out (PROTOCOL.md section 7)."""
import json
import socketserver
import threading
import time

DEFAULT_PORT = 7766


class Handler(socketserver.StreamRequestHandler):
    def setup(self):
        super().setup()
        self.wl = threading.Lock()

    def send(self, obj):
        with self.wl:
            self.wfile.write((json.dumps(obj) + "\n").encode())
            self.wfile.flush()

    def handle(self):
        d = self.server.daemon
        for line in self.rfile:
            line = line.strip()
            if not line:
                continue
            try:
                req = json.loads(line)
                op = req["op"]
            except (ValueError, KeyError) as e:
                self.send({"ok": False, "why": "bad request: %s" % e})
                continue
            rid = req.get("id")
            req["_conn"] = id(self)      # set here, never taken from the client: leases belong to this connection
            try:
                if op == "console-tail":
                    self.tail(d, req, rid)
                    continue
                if op == "push-image":
                    last = [0.0]

                    def prog(done, total):
                        now = time.monotonic()
                        if now - last[0] > 0.5 or done >= total:
                            last[0] = now
                            self.send({"id": rid, "event": "progress", "done": done, "total": total})
                    res = d.op_push_image(req, progress=prog)
                else:
                    fn = getattr(d, "op_" + op.replace("-", "_"), None)
                    if fn is None:
                        res = {"ok": False, "why": "unknown op %r" % op}
                    else:
                        res = fn(req)
            except Exception as e:  # keep the connection alive: the caller sees the error
                res = {"ok": False, "why": "%s: %s" % (type(e).__name__, e)}
            res["id"] = rid
            try:
                self.send(res)
            except OSError:
                return

    def finish(self):
        self.server.daemon.drop_conn(id(self))
        super().finish()

    def tail(self, d, req, rid):
        """Stream console text: {"event":"console","text":..,"offset":..,"epoch":..} until `timeout` s (default 10), `until` (substring)
        appears, or the client goes away. `since` = absolute offset in the current attach (default: the end now). With `follow`, a device
        re-attach continues the stream from offset 0 of the new attach (epoch changes), so the device's boot log replay is not missed."""
        end = time.monotonic() + float(req.get("timeout", 10))
        until = req.get("until")
        follow = bool(req.get("follow", False))
        since = req.get("since")
        cur = None
        seen = ""
        reason = "timeout"
        while True:
            left = end - time.monotonic()
            if left <= 0:
                break
            l = d.link
            if l is None or l.dead:
                if not follow:
                    reason = "no device" if l is None else "link down"
                    break
                d.wait_link(min(left, 0.5))
                continue
            if l is not cur:
                since = 0 if cur is not None else (int(since) if since is not None else l.console_end())
                cur = l
            data, off, trunc = l.console_read(since, min(left, 0.5))
            if data:
                text = data.decode("utf-8", "replace")
                self.send({"id": rid, "event": "console", "text": text, "offset": off, "epoch": d.console_epoch, "truncated": trunc})
                since = off
                seen = (seen + text)[-4096:]
                if until and until in seen:
                    reason = "until"
                    break
        self.send({"id": rid, "ok": True, "done": True, "reason": reason, "offset": since})


class Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True

    def __init__(self, addr, daemon):
        super().__init__(addr, Handler)
        self.daemon = daemon


def serve(daemon, host="127.0.0.1", port=DEFAULT_PORT):
    srv = Server((host, port), daemon)
    threading.Thread(target=srv.serve_forever, daemon=True, name="oblink-tcp").start()
    return srv
