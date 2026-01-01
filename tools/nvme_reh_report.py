#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Turn the console and ring text of an R1 rehearsal run into the report that decides NVME_GPT_POLICY.

usage: python3 -I nvme_reh_report.py --s1 <gpt-hex.txt> --log <console+ring.txt> -o <report.md> [--extract-gpt <dir>]

--s1 is the `gpt-hex:` capture of the S1 GPT copy (the reference the diffs are made against), --log the console plus the
`monitor nvme rehearsal` totals line and `monitor nvme rehearsal log` lines. The report ends with
`reh-report: verdict=<refuse|validate|owner> findings=<n> truncated=<0|1>`.
--extract-gpt writes r1_gpt_writes.bin (per GPT block write, in log order: u32 seq, u64 lba, 4096 bytes, little endian) and r1_order.txt
(`seq <n> <lba>` per GPT block write, `seq <n> flush` per FLUSH, in log order; a FLUSH's seq is the FLUSH counter, a write's the write
counter).

The array rules are gpt_policy_array's (nvme_gpt_policy.c), re-implemented here only to classify; N12 runs the C code."""
import argparse
import os
import re
import struct
import sys
import uuid

CLASSES = ["PMBR", "PGPT-H", "PGPT-E", "BGPT-E", "BGPT-H", "WIN", "WIN-GAP", "APPLE", "OBLLLOG", "FREE"]
GPT_CLASSES = CLASSES[:5]
WIN_TYPES = {uuid.UUID(g).bytes_le for g in (
    "C12A7328-F81F-11D2-BA4B-00A0C93EC93B", "E3C9E316-0B5C-4DB8-817D-F92DF00215AE",
    "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7", "DE94BBA4-06D1-4D40-A16A-BFD50179D6AC")}
HDR_FIELDS = [("sig", 0, 8), ("rev", 8, 4), ("size", 12, 4), ("my", 24, 8), ("alt", 32, 8), ("first", 40, 8), ("last", 48, 8),
              ("disk", 56, 16), ("entries", 72, 8), ("count", 80, 4), ("esize", 84, 4)]
HEX_LINE = re.compile(r"(gpt-hex:|nvme-reh: blk) (\d+) lba=([0-9a-f]+) off=([0-9a-f]{4}) ([0-9a-f]{64})\s*$")
W_LINE = re.compile(r"nvme-reh: w lba=0x([0-9a-f]+) n=(\d+) class=([A-Z-]+)(?::(\d+))? seq=(\d+)")
FLUSH_LINE = re.compile(r"nvme-reh: flush seq=(\d+)")
DIFF_LINE = re.compile(r"nvme-reh: gpt (slot|hdr|pmbr) ")
WINDOW_LINE = re.compile(r"nvme-med: window first=0x([0-9a-f]+) last=0x([0-9a-f]+) ok")


def die(msg):
    sys.exit("nvme_reh_report: " + msg)


def parse_s1(path):
    """The 11 blocks of the S1 copy and their LBAs; the layout rules are nvme_gpt_fixture.py's."""
    blocks = [bytearray(4096) for _ in range(11)]
    lbas, seen = {}, set()
    for text in open(path, errors="replace"):
        m = HEX_LINE.search(text)
        if not m or m.group(1) != "gpt-hex:":
            continue
        idx, lba, off = int(m.group(2)), int(m.group(3), 16), int(m.group(4), 16)
        if idx > 10 or off % 32 or off >= 4096 or (idx, off) in seen or lbas.setdefault(idx, lba) != lba:
            die("bad S1 line: " + text.strip())
        seen.add((idx, off))
        blocks[idx][off:off + 32] = bytes.fromhex(m.group(5))
    if len(seen) != 11 * 128:
        die("the S1 capture has %d of %d lines" % (len(seen), 11 * 128))
    return [bytes(b) for b in blocks], [lbas[i] for i in range(11)]


class Log:
    def __init__(self, path, lba_idx):
        self.build = {}
        self.window = None
        self.totals = None
        self.w_lines = []  # (seq, lba, n, class text)
        self.records = []  # one per GPT block write: seq, lba, idx, data, diffs
        self.order = []  # every `w` line and flush, in log order
        self.events = []  # ("blk", record) and ("flush", n), in log order
        cur = None  # the record whose hex lines are being read
        for text in open(path, errors="replace"):
            text = text.rstrip("\n")
            if "nowrite-proof: PASS" in text:
                self.build.setdefault("nowrite-proof", text.strip())
            for key, pat in (("build", "nvme: build NO_WRITE=1"), ("armed", "nvme-reh: armed")):
                if pat in text:
                    self.build.setdefault(key, text.strip())
            m = WINDOW_LINE.search(text)
            if m:
                self.window = (int(m.group(1), 16), int(m.group(2), 16))
                self.build.setdefault("window", text.strip())
            if "nvme-med: window" in text:
                self.build.setdefault("window", text.strip())
            if "nvme-reh: totals" in text:
                self.totals = text.split("nvme-reh: totals", 1)[1].split()
            m = HEX_LINE.search(text)
            if m and m.group(1) != "gpt-hex:":
                seq, lba, off = int(m.group(2)), int(m.group(3), 16), int(m.group(4), 16)
                if off == 0:
                    if lba not in lba_idx:
                        die("a GPT block record at LBA 0x%x is not one of the 11 S1 blocks" % lba)
                    cur = {"seq": seq, "lba": lba, "idx": lba_idx[lba], "data": bytearray(), "diffs": []}
                    self.records.append(cur)
                    self.events.append(("blk", cur))
                if cur is None or (cur["seq"], cur["lba"], len(cur["data"])) != (seq, lba, off):
                    die("block record out of order: " + text.strip())
                cur["data"] += bytes.fromhex(m.group(5))
                continue
            if DIFF_LINE.search(text) and cur is not None:
                cur["diffs"].append(text.split("nvme-reh: ", 1)[1])
                continue
            m = W_LINE.search(text)
            if m:
                self.w_lines.append((int(m.group(5)), int(m.group(1), 16), int(m.group(2)), m.group(3) + (":" + m.group(4) if m.group(4) else "")))
                self.order.append(("w", self.w_lines[-1]))
            m = FLUSH_LINE.search(text)
            if m:
                self.events.append(("flush", int(m.group(1))))
                self.order.append(("flush", int(m.group(1))))
        for r in self.records:
            if len(r["data"]) != 4096:
                die("block record seq %d lba 0x%x is cut at %d bytes" % (r["seq"], r["lba"], len(r["data"])))
            r["data"] = bytes(r["data"])
        if self.totals is None:
            die("no `nvme-reh: totals` line in the log")


def parse_totals(tokens):
    t = {"blocks": {}, "writes": {}}
    for tok in tokens:
        k, _, v = tok.partition("=")
        try:
            if k in CLASSES:
                b, w = v.split("/")
                t["blocks"][k], t["writes"][k] = int(b), int(w)
            elif k == "used":
                t[k] = int(v.split("/")[0])
            else:
                t[k] = int(v)
        except ValueError:
            die("bad token in the totals line: " + tok)
    # A decision function fails closed: a cut line (a monitor reply cut at the buffer limit) must not read as zero writes.
    missing = [k for k in CLASSES + ["flushes", "used", "full", "dropped", "lines"] if k not in t["blocks"] and k not in t]
    if missing:
        die("the totals line is cut, missing: " + " ".join(missing))
    return t


def entry(arr, slot):
    return arr[slot * 128:(slot + 1) * 128]


def inside(e, win):
    first, last = struct.unpack_from("<QQ", e, 32)
    return first <= last and win[0] <= first and last <= win[1]


def guid(b):
    return str(uuid.UUID(bytes_le=bytes(b)))


def policy_array(ref, arr, win):
    """None, or the first reason gpt_policy_array refuses with."""
    def apple(s):
        e = entry(ref, s)
        return any(e[:16]) and not inside(e, win)

    for slot in range(128):
        e = entry(arr, slot)
        if apple(slot):
            if e != entry(ref, slot):
                return "apple-slot %d" % slot
            continue
        if not any(e):
            continue
        if e[:16] not in WIN_TYPES:
            return "win-type %d" % slot
        if not inside(e, win):
            return "win-range %d" % slot
        first, last = struct.unpack_from("<QQ", e, 32)
        for o in range(128):
            p = entry(arr, o)
            if o == slot or not any(p[:16]) or not (o < slot or apple(o)):
                continue
            if e[16:32] == p[16:32]:
                return "dup-guid %d" % slot
            pf, pl = struct.unpack_from("<QQ", p, 32)
            if first <= pl and pf <= last:
                return "overlap %d" % slot
    return None


def slot_changes(ref, arr):
    """(slot, text, is_attr) for every slot whose entry differs from the reference."""
    out = []
    for s in range(128):
        a, b = entry(ref, s), entry(arr, s)
        if a == b:
            continue
        if a[:48] == b[:48] and a[56:] == b[56:]:
            out.append((s, "attr 0x%x->0x%x" % (struct.unpack_from("<Q", a, 48)[0], struct.unpack_from("<Q", b, 48)[0]), True))
            continue
        first, last = struct.unpack_from("<QQ", b, 32)
        kind = "new" if not any(a[:16]) else "removed" if not any(b[:16]) else "changed"
        out.append((s, "%s type=%s first=0x%x last=0x%x" % (kind, guid(b[:16]), first, last), False))
    return out


def flush_split(events):
    """A FLUSH between two GPT writes of one table that lie in different copies (idx 1-5 primary, 6-10 backup). A table is a run of GPT
    writes with no block twice; the PMBR is not a copy."""
    seen, last, pending = set(), None, False
    for kind, ev in events:
        if kind == "flush":
            pending = last is not None
            continue
        idx = ev["idx"]
        if idx == 0:
            continue
        if idx in seen:
            seen, last, pending = set(), None, False
        seen.add(idx)
        if pending and last is not None and (last > 5) != (idx > 5):
            return True
        last, pending = idx, False
    return False


def slot_range(s1_arr, win, type_text):
    """The first slot of this type inside the Windows window (OBLLLOG is a Basic Data entry too, outside it)."""
    want = uuid.UUID(type_text).bytes_le
    for s in range(128):
        e = entry(s1_arr, s)
        if e[:16] == want and win is not None and inside(e, win):
            first, last = struct.unpack_from("<QQ", e, 32)
            return "slot %d lba 0x%x-0x%x" % (s, first, last)
    return "no such slot in the S1 window"


def analyse(s1, log, totals):
    final = list(s1)
    ref_arr, win = b"".join(s1[2:6]), log.window
    res = {"reasons": [], "identical_only": False, "split": False, "changes": []}
    gpt_blocks = sum(totals["blocks"].get(c, 0) for c in GPT_CLASSES)
    res["has_gpt"] = bool(log.records) or gpt_blocks > 0 or any(w[3].split(":")[0] in GPT_CLASSES for w in log.w_lines)
    for key in ("nowrite-proof", "build", "armed", "window"):
        if key not in log.build:
            res["reasons"].append("void run: %s line missing" % key)
    if win is None and res["has_gpt"] and "window" in log.build:
        res["reasons"].append("window refused: no Windows window to judge the slots against")
    if gpt_blocks != len(log.records):
        res["reasons"].append("GPT blocks in totals (%d) differ from the block records (%d)" % (gpt_blocks, len(log.records)))
    # Every intermediate state is judged: a change that Setup later reverts was still on the disk in between.
    for r in log.records:
        final[r["idx"]] = r["data"]
        r["same"] = r["data"] == s1[r["idx"]]
        if r["same"]:
            continue
        step = "after seq %d: " % r["seq"]
        if final[0] != s1[0]:
            res["reasons"].append(step + "pmbr changed")
        for name, i in (("pri", 1), ("bak", 10)):
            for f, off, n in HDR_FIELDS:
                if final[i][off:off + n] != s1[i][off:off + n]:
                    res["reasons"].append(step + "hdr %s field %s changed" % (name, f))
        if win is not None:
            for name, idxs in (("pri", range(2, 6)), ("bak", range(6, 10))):
                why = policy_array(ref_arr, b"".join(final[i] for i in idxs), win)
                if why:
                    res["reasons"].append(step + "array %s: %s" % (name, why))
    for name, arr_idx in (("pri", range(2, 6)), ("bak", range(6, 10))):
        arr = b"".join(final[i] for i in arr_idx)
        res["changes"] += [(s, text, attr, name) for s, text, attr in slot_changes(ref_arr, arr)]
    if res["has_gpt"] and log.records and all(r["same"] for r in log.records):
        res["identical_only"] = True
    elif res["has_gpt"]:
        res["split"] = flush_split(log.events)
        if b"".join(final[2:6]) != b"".join(final[6:10]):
            res["reasons"].append("pair: primary and backup array differ")
        if res["split"]:
            res["reasons"].append("flush-split: a FLUSH between the primary and the backup copy of one table")
    res["reasons"] = list(dict.fromkeys(res["reasons"]))
    return res, final


def statements(s1, log, totals, res):
    w = totals["writes"]
    wrote = sum(w.values()) > 0
    win_text = "WIN writes=%d blocks=%d over all Windows slots; the rehearsal counts WIN writes and does not log them, so the first LBA" % (
        w.get("WIN", 0), totals["blocks"].get("WIN", 0))
    arr = b"".join(s1[2:6])
    out = []
    if w.get("WIN", 0):
        out.append("S2: manual: %s of %s is manual: read it in the overlay" % (win_text, slot_range(arr, log.window, "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7")))
        out.append("S3: manual: %s of %s (the boot sector) is manual: read it in the overlay" % (win_text, slot_range(arr, log.window, "C12A7328-F81F-11D2-BA4B-00A0C93EC93B")))
    else:
        out += ["S2: not reached", "S3: not reached"]
    for tag, attr in (("S5", False), ("S6", True)):
        ch = {}
        for s, text, is_attr, copy in res["changes"]:
            if is_attr == attr:
                ch.setdefault((s, text), []).append(copy)
        if ch:
            out.append("%s: measured: %s" % (tag, "; ".join("slot %d %s [%s]" % (s, text, " ".join(c)) for (s, text), c in ch.items())))
        elif res["has_gpt"]:
            out.append("%s: measured: GPT written, no %s" % (tag, "attribute change" if attr else "new or changed slot"))
        else:
            out.append("%s: not reached" % tag)
    if res["has_gpt"]:
        out.append("S7: measured: " + " ".join("%s=%d/%d" % (c, totals["blocks"].get(c, 0), w.get(c, 0)) for c in GPT_CLASSES))
        seqs = {ev["seq"] for k, ev in log.events if k == "blk"}
        order = " ".join("%d:0x%x" % (e["seq"], e["lba"]) if k == "blk" else "flush%d" % e for k, e in log.events)
        first = next((e for k, e in log.events if k == "blk"), None)
        out.append("S8: measured: %s; first written: %s; %d commands; flush-split: %s" % (
            order, "none recorded" if first is None else "backup" if first["idx"] > 5 else "primary", len(seqs), "yes" if res["split"] else "no"))
    else:
        out += ["S7: not reached", "S8: not reached"]
    if wrote:
        out.append("S9: measured: " + " ".join("%s=%d/%d" % (c, totals["blocks"].get(c, 0), w.get(c, 0)) for c in ("APPLE", "FREE", "OBLLLOG")))
    else:
        out.append("S9: not reached")
    return out


def findings(log, totals):
    out = []
    for c in ("APPLE", "FREE", "OBLLLOG"):
        if totals["writes"].get(c, 0):
            out.append("%s writes: %d blocks in %d writes" % (c, totals["blocks"][c], totals["writes"][c]))
    if totals.get("full", 0):
        out.append("full: %d command(s) refused, the overlay was full" % totals["full"])
    if totals.get("dropped", 0):
        out.append("dropped: %d log line(s) lost" % totals["dropped"])
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--s1", required=True)
    ap.add_argument("--log", required=True)
    ap.add_argument("-o", required=True)
    ap.add_argument("--extract-gpt")
    a = ap.parse_args()

    s1, lbas = parse_s1(a.s1)
    log = Log(a.log, {l: i for i, l in enumerate(lbas)})
    totals = parse_totals(log.totals)
    res, final = analyse(s1, log, totals)
    fnd = findings(log, totals)
    fnd += [r for r in res["reasons"] if r.startswith("void run")]
    truncated = int(totals.get("full", 0) > 0 or totals.get("dropped", 0) > 0)

    if not res["has_gpt"]:
        verdict = "refuse"
    elif res["reasons"]:
        verdict = "owner"
    else:
        verdict = "validate"

    md = ["# R1 rehearsal report", "", "## Build"]
    for key in ("nowrite-proof", "build", "armed", "window"):
        md.append("- " + log.build.get(key, "MISSING: " + key))
    md += ["", "## Totals", "", "`" + " ".join(log.totals) + "`", "", "## Order", ""]
    order = ["seq %d lba=0x%x n=%d class=%s" % ev if kind == "w" else "seq %d flush" % ev
             for kind, ev in log.order if kind == "flush" or ev[3].split(":")[0] != "WIN"]
    md += order or ["(no non-WIN write)"]
    md += ["", "## GPT writes", ""]
    for r in log.records:
        md.append("seq %d lba 0x%x (block %d): identical-to-S1: %s" % (r["seq"], r["lba"], r["idx"], "yes" if r["same"] else "no"))
        md += ["  " + d for d in r["diffs"]]
    if not log.records:
        md.append("(none)")
    md += ["", "## Statements", ""] + statements(s1, log, totals, res)
    md += ["", "## Findings", ""] + (["- " + f for f in fnd] or ["(none)"])
    md += ["", "## Policy", ""]
    if res["identical_only"]:
        md.append("identical-only: every GPT write is byte-identical to S1 (B-0 refuses those too)")
    md += ["owner: " + r for r in res["reasons"]]
    arr = b"".join(s1[2:6])
    md += ["manual (c): SYSTEM hive of the installed image has Services\\obans Start=0 and the driver store holds obans: read the overlay of the "
           "Basic Data " + slot_range(arr, log.window, "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7"),
           "manual (d): a `bcdedit /store` edit of the ESP BCD lands in the overlay: read the overlay of the ESP " + slot_range(arr, log.window, "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"),
           "reh-report: verdict=%s findings=%d truncated=%d" % (verdict, len(fnd), truncated)]
    open(a.o, "w").write("\n".join(md) + "\n")

    if a.extract_gpt:
        os.makedirs(a.extract_gpt, exist_ok=True)
        with open(os.path.join(a.extract_gpt, "r1_gpt_writes.bin"), "wb") as f:
            for r in log.records:
                f.write(struct.pack("<IQ", r["seq"], r["lba"]) + r["data"])
        with open(os.path.join(a.extract_gpt, "r1_order.txt"), "w") as f:
            for kind, ev in log.events:
                f.write("seq %d %s\n" % ((ev["seq"], "0x%x" % ev["lba"]) if kind == "blk" else (ev, "flush")))


main()
