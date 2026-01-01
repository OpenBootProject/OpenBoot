#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Capture the target's debug UART (/dev/cu.debug-console) with timestamps.

usage: serial-tail.py <seconds> <outfile> [baud]

Reads until <seconds> elapse (default baud 115200, 8N1), prints each chunk as it
arrives and appends the raw bytes to <outfile>. Start it BEFORE
`tools/vdm "reboot serial"` so nothing from early boot is missed. Read-only.
"""
import sys, time, glob
import serial

secs = float(sys.argv[1]); out = sys.argv[2]
baud = int(sys.argv[3]) if len(sys.argv) > 3 else 115200
dev = "/dev/cu.debug-console"
t0 = time.time()
n = 0
s = None
print(f"[serial-tail] {dev} @ {baud}, {secs:.0f}s -> {out}", flush=True)
with open(out, "ab") as f:
    while time.time() - t0 < secs:
        if s is None:
            if not glob.glob(dev):
                time.sleep(0.2); continue
            try:
                s = serial.Serial(dev, baud, timeout=0.2)
                print(f"[{time.time()-t0:7.2f}s] (opened)", flush=True)
            except Exception as e:
                time.sleep(0.2); continue
        try:
            b = s.read(4096)
        except Exception as e:
            print(f"[{time.time()-t0:7.2f}s] (lost: {e.__class__.__name__}; reopening)", flush=True)
            try: s.close()
            except Exception: pass
            s = None
            continue
        if b:
            n += len(b)
            f.write(b); f.flush()
            sys.stdout.write(f"[{time.time()-t0:7.2f}s] " + b.decode("latin1").replace("\r", ""))
            sys.stdout.flush()
print(f"\n[serial-tail] done, {n} bytes", flush=True)
