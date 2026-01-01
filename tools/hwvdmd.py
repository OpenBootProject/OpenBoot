#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Tiny root helper: lets one local user trigger a fixed set of macvdmtool commands over a unix socket.

usage: hwvdmd.py <uid> <ttl_seconds>

Only the commands in ALLOWED are accepted; the socket is 0600 and owned by <uid>.
The daemon exits by itself after <ttl_seconds> or on "quit".
"""
import os
import socket
import subprocess
import sys
import time

DIR = "/private/var/run/hwvdmd"
SOCK = DIR + "/sock"
TOOL = os.environ.get("HWVDMD_TOOL", DIR + "/macvdmtool")  # a copy of macvdmtool (third party)
LOG = DIR + "/log"

ALLOWED = {
    "nop": ["nop"],
    "serial": ["serial"],
    "reboot serial": ["reboot", "serial"],
}


def log(msg):
    with open(LOG, "a") as f:
        f.write(f"{time.strftime('%F %T')} {msg}\n")


def main(uid, ttl):
    deadline = time.time() + ttl
    try:
        os.unlink(SOCK)
    except FileNotFoundError:
        pass

    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    old = os.umask(0o177)
    srv.bind(SOCK)
    os.umask(old)
    os.chown(SOCK, uid, -1)
    os.chmod(SOCK, 0o600)
    srv.listen(4)
    srv.settimeout(5)
    log(f"started uid={uid} ttl={ttl}")

    while time.time() < deadline:
        try:
            conn, _ = srv.accept()
        except socket.timeout:
            continue
        with conn:
            conn.settimeout(5)
            try:
                line = conn.recv(128).decode("utf-8", "replace").strip()
            except Exception:
                continue
            log(f"request: {line!r}")
            if line == "quit":
                conn.sendall(b"bye\n")
                break
            args = ALLOWED.get(line)
            if args is None:
                conn.sendall(b"refused: not in allowlist\n")
                continue
            try:
                r = subprocess.run([TOOL] + args, capture_output=True, timeout=120)
                out = (r.stdout + r.stderr).decode("utf-8", "replace")
                conn.sendall(out.encode() + f"\n[exit {r.returncode}]\n".encode())
            except subprocess.TimeoutExpired:
                conn.sendall(b"timeout\n")

    log("stopped")
    try:
        os.unlink(SOCK)
    except FileNotFoundError:
        pass
    # launchd would otherwise respawn the job
    subprocess.run(["/bin/launchctl", "remove", "com.openboot.hwvdmd"])


if __name__ == "__main__":
    main(int(sys.argv[1]), int(sys.argv[2]))
