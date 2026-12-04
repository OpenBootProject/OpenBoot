#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The expected window of the firmware's slot line, computed on the host from the slot and the firmware's own console text.

The firmware prints (obslot_window_format): `slot: window=<w> verdict=<v> src=<s> path=<p>` where <w> is `<first>-<last>[+<first2>-<last2>]`
in decimal LBAs or `refused:<why>`, and <v> is ok | slot-empty | slot-readonly | refused. This tool runs the independent Python derive model (derive.py) on

  - the slot (--slot, the 256 KiB region as installed or as packed for a shadow run), and
  - the live disk as the console shows it: `nvme: idns nsze=... lbads=... nguid=... eui64=...` and the `gpt: part N first= last= type= uniq= name=` lines,

and prints `window=<w>`. The console text does not carry the attributes and the UTF-16 names of the entries, so the table is rebuilt as a canonical GPT whose
entries take attr and name from the slot's Apple entry that matches on type, GUID, first and last LBA (what the install saw); an entry that differs there
differs in what the console prints. The disk GUID comes from `gpt: apple ... disk=<guid>` when the console has it, else from the slot. The volume-group check
follows the firmware's own `obslot: ... vgid=ok|DIFFERS|unknown` line (the firmware compares against /chosen; the host has no other source), or --vgid.
When the console is not enough (GPT lines cut, no idns line) the result is `unknown:<why>` and a caller must not judge the window.

verdict(window) is the firmware's verdict rule (window_verdict), so a caller can check the line's verdict too.

Usage: expect.py --slot slot.bin --console console.log [--vgid <uuid>]      prints `window=<w>`
"""
import argparse
import re
import sys
import uuid

import derive
import gptmodel as G
import obslot as O

PASS_VERDICTS = ("ok", "slot-empty", "slot-readonly")
FAIL_VERDICTS = ("refused",)


def guid(s):
    return uuid.UUID(s).bytes_le


def parse_console(text):
    """dict(nsze, lbads, nguid, eui64, disk_guid|None, entries={index: dict}, truncated, vgid_state|None) from the console lines (last occurrence wins)."""
    out = dict(nsze=None, lbads=None, nguid=None, eui64=None, disk_guid=None, entries={}, truncated=False, vgid_state=None)
    for line in text.splitlines():
        line = re.sub(r"^\[[^\]]*\]\s*", "", line)
        m = re.match(r"nvme: idns nsze=0x([0-9a-f]+) .*?lbads=(\d+) .*?nguid=([0-9a-f]{32}) eui64=([0-9a-f]{16})", line)
        if m:
            out.update(nsze=int(m.group(1), 16), lbads=int(m.group(2)), nguid=bytes.fromhex(m.group(3)), eui64=bytes.fromhex(m.group(4)))
        m = re.match(r"gpt: part (\d+) first=0x([0-9a-f]+) last=0x([0-9a-f]+) type=(\S+) uniq=(\S+)(?: name=(.*))?$", line)
        if m:
            out["entries"][int(m.group(1))] = dict(first=int(m.group(2), 16), last=int(m.group(3), 16), type=guid(m.group(4)), uniq=guid(m.group(5)),
                                                   name=m.group(6) or "")
        if re.match(r"gpt: \d+ more lines not shown", line):
            out["truncated"] = True
        m = re.match(r"gpt: apple digest=0x[0-9a-f]+ count=\d+ disk=(\S+)", line)
        if m:
            try:
                out["disk_guid"] = guid(m.group(1))
            except ValueError:
                pass
        m = re.match(r"obslot: (?:sideload-shadow )?id=\S+ vgid=(ok|DIFFERS|unknown)\b", line)
        if m:
            out["vgid_state"] = m.group(1)
    return out


def window_text(w):
    if isinstance(w, str):
        return "refused:" + w
    t = "%d-%d" % (w.first, w.last)
    if w.log_first is not None:
        t += "+%d-%d" % (w.log_first, w.log_last)
    return t


def expected_window(slot_bytes, console_text, vgid=None):
    """`<first>-<last>[+<first2>-<last2>]`, `refused:<why>` or `unknown:<why>`."""
    s = O.parse(slot_bytes)
    if isinstance(s, str) or s.get("empty"):
        return "refused:slot-empty"      # the firmware's slot is none: derive_window(NULL)
    c = parse_console(console_text)
    if c["nsze"] is None:
        return "unknown:no-idns-line"
    if c["truncated"] or not c["entries"]:
        return "unknown:gpt-lines-cut"
    apple = {(e[16:32], int.from_bytes(e[32:40], "little"), int.from_bytes(e[40:48], "little"), e[0:16]): e for e in s["apple_entries"]}
    rows = []
    for i in range(G.ENTRY_COUNT):
        e = c["entries"].get(i)
        if e is None:
            rows.append(bytes(G.ENTRY_SIZE))
            continue
        raw = apple.get((e["uniq"], e["first"], e["last"], e["type"]))
        rows.append(raw if raw is not None else G.entry(e["type"], e["uniq"], e["first"], e["last"], 0, e["name"]))
    disk = c["disk_guid"] or s["disk_guid"]
    view = G.build(rows, c["nsze"], disk, 1 << c["lbads"])
    geo = G.Geometry(c["nsze"], 1 << c["lbads"], 1, c["nguid"], c["eui64"], 1)
    if vgid is None:
        st = c["vgid_state"] or "ok"
        vgid = None if st == "unknown" else bytes([s["vgid"][0] ^ 0xFF]) + s["vgid"][1:] if st == "DIFFERS" else s["vgid"]
    return window_text(derive.derive(s, view, geo, vgid))


def end_problem(slot_given, n_lines, bad, require=False, n_obslot=None):
    """The end-of-run rule of --shadow-slot: a reason when the run must fail (no `slot: window=` line although a slot was given, or a bad one), else None."""
    if bad:
        return "slot window compare failed: " + bad
    if require and not n_obslot:
        return "--require-shadow: the console never showed an `obslot:` line (the firmware has no slot boot path)"
    if (slot_given or require) and not n_lines:
        return "--shadow-slot/--require-shadow: the console never showed a `slot: window=` line"
    return None


def parse_shadow_line(line):
    """dict(window, verdict, src, path) of a `slot: window=...` line, or None."""
    m = re.search(r"slot: window=(\S+) verdict=(\S+) src=(\S+) path=(\S+)\s*$", line)
    return dict(zip(("window", "verdict", "src", "path"), m.groups())) if m else None


def verdict(window):
    """window_verdict's verdict from the window text."""
    if window.startswith("refused:"):
        why = window[len("refused:"):]
        return why if why in ("slot-empty", "slot-readonly") else "refused"
    return "ok"


def judge_shadow_line(line, expect=None):
    """(ok, why) for one console line `slot: window=...`: well formed, the verdict is the rule's verdict of its own window, not a failing verdict, and, when
    expect is a window text (not `unknown:...`), the window equals it."""
    d = parse_shadow_line(line)
    if d is None:
        return False, "malformed slot window line: %s" % line.strip()[:160]
    if not re.fullmatch(r"\d+-\d+(\+\d+-\d+)?|refused:\S+", d["window"]):
        return False, "slot window=%r is not a window" % d["window"]
    if d["verdict"] not in PASS_VERDICTS + FAIL_VERDICTS:
        return False, "unknown slot verdict %r" % d["verdict"]
    want = verdict(d["window"])
    if want != d["verdict"]:
        return False, "slot verdict %s does not follow from window=%s (rule says %s)" % (d["verdict"], d["window"], want)
    if d["verdict"] in FAIL_VERDICTS:
        return False, "slot verdict %s: window=%s src=%s" % (d["verdict"], d["window"], d["src"])
    if expect and not expect.startswith("unknown:") and d["window"] != expect:
        return False, "slot window=%s, the host model expects %s" % (d["window"], expect)
    return True, ""


def main(argv=None):
    ap = argparse.ArgumentParser(prog="expect")
    ap.add_argument("--slot", required=True)
    ap.add_argument("--console", required=True)
    ap.add_argument("--vgid")
    a = ap.parse_args(argv)
    with open(a.slot, "rb") as f:
        slot = f.read()
    with open(a.console, "r", errors="replace") as f:
        text = f.read()
    print("window=" + expected_window(slot, text, guid(a.vgid) if a.vgid else None))
    return 0


if __name__ == "__main__":
    sys.exit(main())
