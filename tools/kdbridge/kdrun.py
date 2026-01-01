#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""kdrun.py: run kd.exe on build-vm under a pty and drive it from a control FIFO, so a script (or another tool) can send commands and Ctrl+C.

  kdrun.py --dir DIR [--kd-args "..."]          creates DIR/in (FIFO), DIR/out.log (everything kd prints); runs until `q` or EOF of the process
  echo 'vertarget' > DIR/in                      one line = one kd command; the line `^C` sends Ctrl+C (break in), `^BREAK` too
Default kd command: x64 kd of the EWDK on build-vm, com:port=$KD_BRIDGE_HOST,ipport=5025 (the kdbridge.py TCP server on this host).
"""
import argparse, os, pty, select, subprocess, sys, time

KD = r'"E:\Program Files\Windows Kits\10\Debuggers\x64\kd.exe" -k com:port=' + os.environ.get("KD_BRIDGE_HOST", "192.0.2.1") + r',ipport=5025,baud=115200'

ap = argparse.ArgumentParser()
ap.add_argument("--dir", required=True)
ap.add_argument("--kd-args", default="")
ap.add_argument("--host", default="build-vm")
a = ap.parse_args()
os.makedirs(a.dir, exist_ok=True)
fifo = os.path.join(a.dir, "in")
if not os.path.exists(fifo):
    os.mkfifo(fifo)
log = open(os.path.join(a.dir, "out.log"), "ab", buffering=0)
m, s = pty.openpty()
p = subprocess.Popen(["ssh", "-tt", a.host, KD + " " + a.kd_args], stdin=s, stdout=s, stderr=s, close_fds=True)
os.close(s)
ctl = os.open(fifo, os.O_RDONLY | os.O_NONBLOCK)
buf = b""
while p.poll() is None:
    r, _, _ = select.select([m, ctl], [], [], 0.5)
    if m in r:
        try:
            d = os.read(m, 65536)
        except OSError:
            break
        log.write(d)
    if ctl in r:
        try:
            d = os.read(ctl, 4096)
        except BlockingIOError:
            continue
        if not d:   # the last writer closed the FIFO: reopen it, else select() reports EOF forever
            os.close(ctl)
            ctl = os.open(fifo, os.O_RDONLY | os.O_NONBLOCK)
            time.sleep(0.05)
            continue
        buf += d
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            line = line.strip()
            os.write(m, b"\x03" if line in (b"^C", b"^BREAK") else line + b"\r\n")
