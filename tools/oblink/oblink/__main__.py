# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""python3 -m oblink [daemon|fake|ctl]  (default: daemon)"""
import argparse
import json
import socket
import sys
import threading

from . import discovery
from .daemon import Daemon
from .server import DEFAULT_PORT, serve


def main(argv=None):
    ap = argparse.ArgumentParser(prog="oblink", description=__doc__)
    sub = ap.add_subparsers(dest="cmd")
    d = sub.add_parser("daemon", help="run oblinkd")
    d.add_argument("--vidpid", default="%04x:%04x" % (discovery.DEFAULT_VID, discovery.DEFAULT_PID))
    d.add_argument("--port", help="use this serial device instead of discovery (fake device, fixed path)")
    d.add_argument("--which", default="first", help="which CDC port of the device: last|first|<index>")
    d.add_argument("--iface", type=int, help="select the CDC port by USB control-interface number")
    d.add_argument("--listen", default="127.0.0.1:%d" % DEFAULT_PORT)
    d.add_argument("--vbus-location", help="uhubctl hub location, e.g. 1-1")
    d.add_argument("--vbus-port", help="uhubctl port number")
    d.add_argument("-v", "--verbose", action="store_true")
    f = sub.add_parser("fake", help="run a fake device on a pty and print its path")
    c = sub.add_parser("ctl", help="send one request to a running oblinkd: ctl <op> [key=value ...]")
    c.add_argument("op")
    c.add_argument("kv", nargs="*")
    c.add_argument("--listen", default="127.0.0.1:%d" % DEFAULT_PORT)
    argv = sys.argv[1:] if argv is None else argv
    if not argv or argv[0].startswith("-") and argv[0] not in ("-h", "--help"):
        argv = ["daemon"] + list(argv)
    a = ap.parse_args(argv)
    if a.cmd == "fake":
        from .fakedev import FakeDevice
        fd = FakeDevice()
        print(fd.path, flush=True)
        try:
            threading.Event().wait()
        except KeyboardInterrupt:
            return 0
    if a.cmd == "ctl":
        host, port = a.listen.rsplit(":", 1)
        req = {"op": a.op}
        for kv in a.kv:
            k, v = kv.split("=", 1)
            try:
                v = json.loads(v)
            except ValueError:
                pass
            req[k] = v
        s = socket.create_connection((host, int(port)))
        s.sendall((json.dumps(req) + "\n").encode())
        for line in s.makefile():
            print(line.rstrip())
            o = json.loads(line)
            if "event" not in o:
                break
        return 0
    vid, pid = discovery.parse_vidpid(a.vidpid)
    if a.port:
        class P:  # a fixed path stands in for discovery
            device, vid_, pid_ = a.port, vid, pid
        P.vid, P.pid = vid, pid
        lister = lambda: [P]
    else:
        lister = discovery.system_ports
    w = discovery.Watcher(vid, pid, lister, a.which, a.iface)
    dm = Daemon(w, vbus_location=a.vbus_location, vbus_port=a.vbus_port, log=(lambda m: print("oblinkd:", m, file=sys.stderr, flush=True)) if a.verbose else None)
    dm.start()
    host, port = a.listen.rsplit(":", 1)
    srv = serve(dm, host, int(port))
    print("oblinkd listening on %s:%s, watching %04x:%04x" % (host, port, vid, pid), file=sys.stderr, flush=True)
    try:
        threading.Event().wait()
    except KeyboardInterrupt:
        pass
    dm.stop()
    return 0


if __name__ == "__main__":
    sys.exit(main())
