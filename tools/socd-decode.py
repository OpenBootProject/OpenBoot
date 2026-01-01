#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Decode a macOS panic-base+socd-*.panic report: classify the producer and dump
readable strings from each SOCDContainer.

usage: socd-decode.py <path-to-.panic>

Classifies the boot outcome from the SOCD bytes / panicString:
  - "AP watchdog expired" -> the AP hung (the generic silent-hang signature)
  - "iBoot panic"         -> iBoot rejected/paniced (decodes the Boot Panic text)
  - "SPTM PANIC"/VIOLATION -> SPTM raised a violation == our code reached a
                              dispatched genter (the beacon's success signal)
Read-only. 
"""
import sys, json, base64, re

SIGNALS = [
    (b"SPTM PANIC", "SPTM PANIC (SPTM-side violation -> openboot executed + genter dispatched)"),
    (b"VIOLATION_", "SPTM VIOLATION_* (SPTM-side violation -> openboot executed + genter dispatched)"),
    (b"Invalid Dispatch", "SPTM invalid-dispatch (beacon selector reached the dispatcher)"),
    (b"Dispatch Command", "SPTM dispatch-command panic (reached the dispatcher)"),
    (b"Boot Panic", "iBoot panic"),
    (b"watchdog", "AP watchdog (AP hung; no SPTM record => did NOT reach a dispatched genter)"),
]

def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    txt = open(sys.argv[1], "r", errors="replace").read()
    nl = txt.index("\n")
    hdr = json.loads(txt[:nl])
    j = json.loads(txt[nl + 1:])
    print("== %s" % sys.argv[1].split("/")[-1])
    print("timestamp     :", hdr.get("timestamp"))
    print("panicString   :", j.get("panicString"))
    print("PanicMedic    :", [(m.get("PanicMedicEntryBootStage"),
                               m.get("PanicMedicEntryTimestampDiff", m.get("PanicMedicEntryTimestamp")))
                              for m in j.get("PanicMedicReports", [])])
    verdicts = set()
    blob = (j.get("panicString", "") or "").encode()
    for i, c in enumerate(j.get("SOCDContainers", [])):
        raw = base64.b64decode(c["SOCDContainer"])
        blob += b"\n" + raw
        print("\n-- SOCDContainer[%d] %d bytes, header %s" % (i, len(raw), raw[:8].hex()))
        strs = [s.decode("latin1") for s in re.findall(rb"[ -~]{6,}", raw)]
        for s in strs[:60]:
            print("   ", s)
    print("\n== VERDICT ==")
    hit = False
    for needle, meaning in SIGNALS:
        if needle in blob:
            print("  *", meaning)
            hit = True
    if not hit:
        print("  (no known signal string found; inspect the dump above)")

if __name__ == "__main__":
    main()
