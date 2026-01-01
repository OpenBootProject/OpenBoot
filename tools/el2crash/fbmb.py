#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""fbmb.py: batch transport for the EL2 debug monitor (runs on the M1).

Keeps ONE native-KIS ch-0 session open. Reads one monitor command per stdin line,
runs it, writes the reply followed by a line holding only "\\x01END" (flushed).
Needs /tmp/hwrun_m1.py (frame, RspStream) like fbm.py. One KIS reader at a time.
"""
import os, sys, time, select, termios
src = open("/tmp/hwrun_m1.py").read()
ns = {"re": __import__("re"), "__name__": "x"}
m1 = src.index("def frame"); m2 = src.index("class RspStream"); m3 = src.index("\nclass ", m2 + 10)
exec(src[m1:src.index("\n\n\n", m1)], ns)
exec(src[m2:m3], ns)
frame = ns["frame"]; RS = ns["RspStream"]
NODE = os.environ.get("KIS_NODE", "/dev/cu.kis-100000-ch-0")
fd = os.open(NODE, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
a = termios.tcgetattr(fd); a[0] = a[1] = a[3] = 0
a[2] = (a[2] & ~termios.CSIZE) | termios.CS8 | termios.CREAD | termios.CLOCAL
a[6][termios.VMIN] = 0; a[6][termios.VTIME] = 0
termios.tcsetattr(fd, termios.TCSANOW, a)
st = RS(); pk = []

def pump(t):
    r, _, _ = select.select([fd], [], [], t)
    if r:
        try: d = os.read(fd, 65536)
        except BlockingIOError: return
        c, p = st.feed(d); pk.extend(p)

def send(b):
    b = bytes(b); b += b" " * (-len(b) % 4)
    while b:
        try: n = os.write(fd, b); b = b[n:]
        except BlockingIOError: select.select([], [fd], [], 0.2)

def rpc(payload, total=60):
    del pk[:]; send(frame(payload)); out = b""; t0 = time.time()
    while time.time() - t0 < total:
        pump(0.02)
        while pk:
            b = pk.pop(0); send(b"+")
            if b[:1] == b"O" and b != b"OK": out += bytes.fromhex(b[1:].decode())
            else: return out, b
    return out, None

for line in sys.stdin:
    c = line.strip()
    if not c: continue
    o, f = rpc("qRcmd," + c.encode().hex(), 20)
    if f is None:                      # drain a late reply so it cannot answer the next command
        t0 = time.time()
        while time.time() - t0 < 5: pump(0.05)
        del pk[:]
    sys.stdout.write(o.decode(errors="replace") + ("" if f is not None else "\n@@TIMEOUT\n") + "\n\x01END\n")
    sys.stdout.flush()
