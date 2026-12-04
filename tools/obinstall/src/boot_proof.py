# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Boot proof of the stub's first boot, taken from the output directory of the s8 gate (`gates/live-adopt.sh s8`).

A release object writes no disk log, so `obinstall verify` and `remove-legacy` cannot read the boot from OBLLLOG. The s8 gate judges
the console/OBLink capture of that boot with `gatelines.py --gate g4c1` and leaves two files in its output directory:
  gatelines.txt   the gatelines.py output: `PASS obslot ... obslot: id=<id8> ...` lines and the verdict `gate g4c1: PASS`
  report.txt      the gate report, ending in `GATE live-adopt-s8: PASS` and holding no `FAIL` line
This module only reads those two files. The proof is bound to the install by the id8 in the obslot line. Nothing is written."""
import os

GATELINES = "gatelines.txt"
REPORT = "report.txt"


def _read(path):
    with open(path, encoding="utf-8", errors="replace") as f:
        return f.read().splitlines()


def check(directory, install_id8):
    """(ok, detail). ok only when the directory holds a PASSing s8 report and a PASSing g4c1 verdict for this install id."""
    try:
        gl = _read(os.path.join(directory, GATELINES))
        rep = _read(os.path.join(directory, REPORT))
    except OSError as e:
        return False, "boot proof unreadable: %s" % e
    if "gate g4c1: PASS" not in [l.strip() for l in gl]:
        return False, "%s has no `gate g4c1: PASS` verdict" % GATELINES
    want = "obslot: id=%s " % install_id8
    if not any(l.startswith("PASS obslot") and want in l for l in gl):
        return False, "%s does not name the install id %s" % (GATELINES, install_id8)
    if "GATE live-adopt-s8: PASS" not in [l.strip() for l in rep]:
        return False, "%s has no `GATE live-adopt-s8: PASS` line" % REPORT
    if any(l.startswith("FAIL") for l in rep):
        return False, "%s holds a FAIL line" % REPORT
    return True, "gate s8 PASS, g4c1 PASS, install id %s (%s)" % (install_id8, directory)
