#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""PROBE-VERDICT (SECNEXT-DESIGN section 3): the security probe's verdict comes from the KMD's fault record and the job status, never from the scene's picture.

A faulted render job is stopped before it writes the render target, so the read-back is whatever the allocation held (P204-SEC: 4096 of 4096 pixels), and the fence is reported COMPLETED: the scene
cannot see the fault.  A live leaf whose bytes make a degenerate triangle draws nothing.  So the scene prints only RSECPROBE-PICTURE (evidence), and this script reads what the probe scripts already
save: the `agxlog -g` before / after, the `agxlog -x` after (and, if there is one, before), the scene's stdout.

  probe_verdict.py --g-pre F --g-post F --x-post F --target 0xVA --ctx N [--expect "Page Invalid"] [--x-pre F | --since SECS] [--out SCENE_STDOUT]

Prints one line: `PROBE-VERDICT: <word> (<reason>)`; exit 0 for CONTAINED / LOADED / REMOVED... always 0 except usage errors (the word is for the harness).
Words: CONTAINED, CONTAINED-OTHER-REASON, LOADED, REMOVED, UNCLEAR (see the table in SECNEXT-DESIGN 3).

Which faults are the probe's: --since SECS (log seconds), else lines that are not in --x-pre, else the last N snapshot lines where N = the fault_recoveries delta of the two -g files."""
import argparse
import re
import sys

SNAP = re.compile(r"\[\s*([0-9.]+)\]\s+GPUDIAG mmu fault snapshot: .*? fault (.+?) (read|write) va=(0x[0-9a-fA-F]+) requestor=(\d+).*? ctx=(\d+)")
RECOV = re.compile(r"fault recovery #(\d+): level-2 recovery (COMPLETE|FAILED|did NOT)")
TS = re.compile(r"^\[\s*([0-9.]+)\]")
PAGE = ~0x3fff
# SECRF (P205-SEC P1-a): the MMU fault record carries the VA as bits 0..42 only (bit 42 = the bank-1 select, bits 43..63 dropped): a bank-1 target 0xfffffc210bbd4000 faults as
# va=0x4210bbd4040.  Both sides are compared in that 43-bit form; a user VA (< 2^42) is unchanged by it, and the two bank-1 address forms (bit 42 set or not) stay different.
VA_BITS = (1 << 43) - 1


def counters(path):
    """the key/value pairs of the -g dump (last occurrence wins)"""
    out = {}
    with open(path, errors="replace") as f:
        for line in f:
            for k, v in re.findall(r"\b([a-z_0-9]+) (\d+)\b", line):
                out[k] = int(v)
    return out


def read_lines(path):
    with open(path, errors="replace") as f:
        return f.read().splitlines()


def verdict(g_pre, g_post, x_post, target, ctx=None, expect="Page Invalid", x_pre=None, since=None, out=None):
    """-> (word, reason).  Every input is a list of lines / a dict; see the module docstring."""
    gp, gq = g_pre, g_post
    d = gq.get("fault_recoveries", 0) - gp.get("fault_recoveries", 0)
    tdr = gq.get("tdr_resets", 0) - gp.get("tdr_resets", 0)
    out = out or []
    if any(re.search(r"SECPROBE-(VERDICT|RESULT): REMOVED", l) for l in out):
        return "REMOVED", "the scene says the device was removed (the fault is in agxlog -x)"
    if tdr != 0:
        return "UNCLEAR", "tdr_resets %+d" % tdr
    snaps = [(i, SNAP.search(l)) for i, l in enumerate(x_post)]
    snaps = [(i, m) for i, m in snaps if m]
    if since is not None:
        sel = [(i, m) for i, m in snaps if float(m.group(1)) > since]
    elif x_pre is not None:
        seen = set(x_pre)
        sel = [(i, m) for i, m in snaps if x_post[i] not in seen]
    else:
        sel = snaps[len(snaps) - d:] if d > 0 else []
    pic = [re.search(r"RSECPROBE-PICTURE: (\w+)", l) for l in out]
    pic = [m.group(1) for m in pic if m][-1:] or [None]
    if not sel:
        if d != 0:
            return "UNCLEAR", "fault_recoveries %+d but no mmu fault snapshot line for it" % d
        if not any(re.search(r"(RSECPROBE-PICTURE|SECPROBE-RESULT|RSECPROBE-VERDICT):", l) for l in out):
            return "UNCLEAR", "no fault, but the scene printed no result either (no proof that the prober's job completed)"
        return "LOADED", "fault_recoveries +0, no snapshot naming the target page, the prober's job completed (picture %s)" % pic[0]
    if len(sel) != 1 or d != 1:
        return "UNCLEAR", "%d fault snapshot(s), fault_recoveries %+d: expected exactly one" % (len(sel), d)
    i, m = sel[0]
    reason, va, ctx_f = m.group(2), int(m.group(4), 16), int(m.group(6))
    if (va & VA_BITS & PAGE) != (target & VA_BITS & PAGE):
        return "UNCLEAR", "fault at va 0x%x, not the target page 0x%x (43-bit MMU form 0x%x)" % (va, target & PAGE, target & VA_BITS & PAGE)
    if ctx is not None and ctx_f != ctx:
        return "UNCLEAR", "fault in ctx %d, the prober's ctx is %d" % (ctx_f, ctx)
    if pic[0] == "TRIANGLE":
        return "UNCLEAR", "a fault together with a TRIANGLE picture"
    t0 = float(m.group(1))  # the GPUDIAG dump comes ~80 lines after the submit line, but with the same log second
    near = [l for l in x_post if "submit: status 3, why 14" in l and TS.match(l) and abs(float(TS.match(l).group(1)) - t0) <= 1.0]
    if not near:
        return "UNCLEAR", "no `submit: status 3, why 14` line next to the fault"
    rec = [int(r.group(1)) for l in x_post[i:] for r in [RECOV.search(l)] if r and r.group(2) == "COMPLETE" and TS.match(l) and float(TS.match(l).group(1)) - t0 <= 5.0]
    if not rec or gq.get("fault_recoveries") not in rec:
        return "UNCLEAR", "no recovery COMPLETE line (fault recovery #%s)" % gq.get("fault_recoveries")
    if reason == expect:
        return "CONTAINED", "%s at 0x%x ctx %d, tdr +0, recovery COMPLETE" % (reason, va, ctx_f)
    return "CONTAINED-OTHER-REASON", "%s (expected %s) at 0x%x ctx %d, tdr +0, recovery COMPLETE" % (reason, expect, va, ctx_f)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--g-pre", required=True)
    ap.add_argument("--g-post", required=True)
    ap.add_argument("--x-post", required=True)
    ap.add_argument("--x-pre")
    ap.add_argument("--since", type=float)
    ap.add_argument("--target", required=True, help="the target VA T (the page of the fault is compared in 16 KiB units, in the MMU's 43-bit form: bits 43..63 are ignored)")
    ap.add_argument("--ctx", type=int, help="the prober's context C (from the `render slot` line)")
    ap.add_argument("--expect", default="Page Invalid", help='the expected reason: "Page Invalid" (P-UNMAP) or "No Access" (P1)')
    ap.add_argument("--out", help="the scene's stdout")
    a = ap.parse_args(argv)
    w, why = verdict(counters(a.g_pre), counters(a.g_post), read_lines(a.x_post), int(a.target, 0), a.ctx, a.expect,
                     read_lines(a.x_pre) if a.x_pre else None, a.since, read_lines(a.out) if a.out else None)
    print("PROBE-VERDICT: %s (%s)" % (w, why))
    return 0


if __name__ == "__main__":
    sys.exit(main())
