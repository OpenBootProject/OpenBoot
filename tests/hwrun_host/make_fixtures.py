#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""One-off: builds tests/hwrun_host/fixtures from the run directories of 2026-11-11 (perf-run.sh).
Needs Pillow for the screenshots. The fixtures are in git; this script only records where they came from.

  console-good.log.gz          serr-acc-1  boot from the stick to WinPE, ref main 136b260 (TZ unmap lines, `[dbg] lost`, ExitBootServices)
  console-internal-esp.log.gz  usb-1       the stock firmware booted the INTERNAL ESP (HD(3,GPT,184DEB02..)): the run must abort
  console-fatal.log.gz         usb-2       SError `EL2 GUEST FATAL` 0.1 s after ExitBootServices; the keyboard never came
  console-stall.log.gz         fixp-2      the console stops in the firmware's trace burst; the guest booted (monitor only)
  mon-healthy.txt              rtc-1/after.txt   monitor nvme, el2, el2vgic, el2cpus, info, vxhci, usbpt of a healthy WinPE
  mon-parked.txt               usb-2/after.txt   the same after the FATAL (main: PARKED, ctx: fault, vxhci untouched)
  m1-port-prodb1-bad.txt       prodb-1/vdm-1-1.txt, its `ioreg -r -n Port-USB-C@1` section verbatim (lines 5-259, trailing blank lines dropped): the M1 as sink/UFP (Status Reg <1db60010>,
                               Data Status Reg <9300001000>, "Host", mode 5, USB2 DataRole 1); test_hwrun_vdm_role.py derives the host state from it
  screen-setup.rle, screen-prompt.rle, screen-boot.rle   ready.png, cmd.png of rtc-1 and final.png of usb-2, every 8th pixel
                               (scale 2 -> scale 16, 216x139), in the debug core's RGB565 RLE format
  screen-running/ok/fail.rle   screen-prompt with the console window's black replaced by the Windows console palette's
                               dark yellow (193,156,0), dark green (19,161,14), dark red (197,15,31): `color 60`, `20`, `40`
"""
import gzip, re, shutil, struct, sys

# The unique GUIDs of the maintainer's disks (GPT partition GUIDs of the internal disk and of the Setup stick) identify the machine and are
# replaced by fixed fake ones in every fixture. The internal ESP's GUID 184DEB02-... stays: it is the synthetic ESP of the fixture GPT
# (tests/fixtures/mk_owner_slot.py), and the abort tests need it. The fake GUIDs are digits only, so the upper-case EDK2 form and the lower-case `gpt:` form of OpenBoot both match.
DISK_GUIDS = ["1308db47-05b0-4c81-ac52-d60476afb930", "bab9289a-a74d-4f42-bd34-5a878bc9f59f", "3efc2b4d-0b95-476d-a409-00bccde417eb",
              "ec97bba7-1960-41a8-99df-06694926396f", "fe25e3b0-7200-4f5f-a261-2c5d163dbcdd", "66157636-63d3-40c0-b613-7d47908757f2",
              "fc83e952-8fd7-4dde-8479-e0303b08ab99", "1F3E25EA-5918-4745-A912-D8DFE9A182F0", "418A3D2D-48C6-4A19-97B8-3319A6685AD4"]


def redact(data):
    """bytes -> bytes: every GUID of DISK_GUIDS (either case) becomes 00000000-0000-4000-8000-00000000000N (digits only, so case does not matter)."""
    for n, g in enumerate(DISK_GUIDS, 1):
        data = re.sub(g.encode(), ("00000000-0000-4000-8000-%012x" % n).encode(), data, flags=re.I)
    return data


RUNS = os.environ.get("HWRUN_PERF_RUNS", ".hwrun/perf-runs") + "/"
OUT = "fixtures/"


def rle(px):
    out, i = bytearray(), 0
    while i < len(px):
        j = i
        while j + 1 < len(px) and px[j + 1] == px[i] and j - i < 128:
            j += 1
        if j > i:
            out += bytes([0x80 + (j - i + 1) - 2]) + struct.pack("<H", px[i])
            i = j + 1
        else:
            out += bytes([0]) + struct.pack("<H", px[i])
            i += 1
    return bytes(out)


def shot(src, dst, recolour=None):
    from PIL import Image
    im = Image.open(RUNS + src).convert("RGB")
    w, h = im.size
    px = []
    for y in range(4, h, 8):
        for x in range(4, w, 8):
            r, g, b = im.getpixel((x, y))
            if recolour and r < 40 and g < 40 and b < 40:
                r, g, b = recolour
            px.append((r >> 3) << 11 | (g >> 2) << 5 | b >> 3)
    open(OUT + dst, "wb").write(rle(px))
    print(dst, len(range(4, w, 8)), len(range(4, h, 8)))


if __name__ == "__main__":
    for src, dst in (("serr-acc-1", "good"), ("usb-1", "internal-esp"), ("usb-2", "fatal"), ("fixp-2", "stall")):
        with open(RUNS + src + "/console.log", "rb") as f, gzip.GzipFile(OUT + "console-%s.log.gz" % dst, "wb", 9, mtime=0) as g:
            g.write(redact(f.read()))
    for src, dst in (("rtc-1/after.txt", "mon-healthy.txt"), ("usb-2/after.txt", "mon-parked.txt")):
        data = open(RUNS + src, "rb").read()
        open(OUT + dst, "wb").write(redact(data))
    shot("rtc-1/ready.png", "screen-setup.rle")
    shot("rtc-1/cmd.png", "screen-prompt.rle")
    shot("usb-2/final.png", "screen-boot.rle")
    shot("rtc-1/cmd.png", "screen-running.rle", (193, 156, 0))
    shot("rtc-1/cmd.png", "screen-ok.rle", (19, 161, 14))
    shot("rtc-1/cmd.png", "screen-fail.rle", (197, 15, 31))
