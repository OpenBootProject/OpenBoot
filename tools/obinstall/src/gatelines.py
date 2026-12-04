# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Expected console / log lines of the installer hardware gates (Task 4.15), checked against a captured text.

A gate PASSES only when every expected line is present after the last `obslot:` line (the last boot). The lines come from the
plan: G4b (release object with the lab hold, lab key set) and G4c1 session S2 (the stub's first boot). Pure text logic; the
capture itself is taken by hw-run or read from OBLLLOG.

The `rollback` gate is the in-stub rollback object (an older slot-v1 object rebound to the stub): the slot lines and the window,
and the trackpad firmware from the slot or from the object's embedded copy; there is no N1 pin, so no `wlan:` line.

usage: gatelines.py --gate g4b|g4c1|rollback --log FILE --install-id8 HEX8 --mode N --window-line TEXT [--keyset-line TEXT]
"""
import argparse
import sys


MTFW_ROLLBACK = "mtfw: load ok src="  # followed by slot or embedded
MTFW_SOURCES = ("slot", "embedded")


def _line_ok(line, want):
    if want != MTFW_ROLLBACK:
        return want in line
    i = line.find(want)
    return i >= 0 and line[i + len(want):].split(" ", 1)[0].strip() in MTFW_SOURCES


def expected(gate, install_id8, mode, window_line, keyset_line=None):
    """[(name, substring)] for a gate."""
    common = [
        ("obslot", "obslot: id=%s vgid=ok mode=%s src=measured" % (install_id8, mode)),
        ("window", window_line),
        ("mtfw", "mtfw: load ok src=slot"),
        ("wlan", "wlan: fw ok src=esp pin=slot"),
    ]
    if gate == "g4b":
        if not keyset_line:
            raise ValueError("g4b needs the expected key-set line")
        return [("profile", "profile=release lab-hold=1"), ("keyset", keyset_line)] + common
    if gate == "g4c1":
        return common
    if gate == "rollback":
        return common[:2] + [("mtfw", MTFW_ROLLBACK)]
    raise ValueError("unknown gate %r" % gate)


def check(text, gate, install_id8, mode, window_line, keyset_line=None):
    """[(name, ok, wanted)]. The profile and key-set lines are printed before `obslot:`, so they are searched in the whole
    text; the others only after the last obslot line."""
    i = text.rfind("obslot: id=")
    tail = text[i:] if i >= 0 else ""
    res = []
    for name, want in expected(gate, install_id8, mode, window_line, keyset_line):
        hay = text if name in ("profile", "keyset") else tail
        res.append((name, any(_line_ok(l, want) for l in hay.splitlines()), want))
    return res


def main(argv=None, out=print):
    ap = argparse.ArgumentParser(prog="gatelines")
    ap.add_argument("--gate", required=True)
    ap.add_argument("--log", required=True)
    ap.add_argument("--install-id8", required=True)
    ap.add_argument("--mode", required=True)
    ap.add_argument("--window-line", required=True)
    ap.add_argument("--keyset-line")
    a = ap.parse_args(argv)
    try:
        with open(a.log, encoding="utf-8", errors="replace") as f:
            text = f.read()
        res = check(text, a.gate, a.install_id8, a.mode, a.window_line, a.keyset_line)
    except (OSError, ValueError) as e:
        out("REFUSED: %s" % e)
        return 2
    for name, ok, want in res:
        out("%s %-8s %s" % ("PASS" if ok else "FAIL", name, want))
    bad = [n for n, ok, _ in res if not ok]
    out("gate %s: %s" % (a.gate, "FAIL (%s)" % ", ".join(bad) if bad else "PASS"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
