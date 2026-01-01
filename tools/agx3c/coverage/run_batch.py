#!/usr/bin/env python3 -I
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""run_batch.py CORPUS_DIR AGX3COV RESULT.tsv [--jobs N]
Runs agx3cov on every shader of CORPUS_DIR/manifest.tsv (one child process each, 120 s limit).
RESULT.tsv: id, stage, group, status (PASS|FAIL|CRASH|TIMEOUT), phase, cause, message.
`cause` is the message with numbers / ids folded so equal refusals group together (see fold())."""
import os, re, subprocess, sys
from concurrent.futures import ThreadPoolExecutor

def fold(msg):
    m = re.sub(r"0x[0-9a-fA-F]+", "N", msg)
    m = re.sub(r"\b\d+\b", "N", m)
    return m.strip()[:160]

def one(args):
    cov, corpus, row = args
    sid, st, grp = row[0], row[1], row[2]
    f = os.path.join(corpus, "dxil", sid + ".dxbc")
    try:
        r = subprocess.run([cov, st, f], capture_output=True, text=True, timeout=120)
    except subprocess.TimeoutExpired:
        return (sid, st, grp, "TIMEOUT", "compile", "timeout", "")
    out = (r.stdout.strip().splitlines() or [""])[-1].split("\t")
    err = [l for l in r.stderr.splitlines() if l.strip()]
    if len(out) == 4 and out[0] in ("PASS", "FAIL", "CRASH"):
        status, phase, msg = out[0], out[2], out[3]
    else:
        status, phase, msg = "CRASH", "compile", "no result (rc %d)" % r.returncode
    if status != "PASS" and err and (status == "CRASH" or not msg.strip()):
        msg = (msg + " | " + err[-1])[:400]
    return (sid, st, grp, status, phase, fold(msg) if status != "PASS" else "", msg.replace("\t", " "))

def main():
    corpus, cov, res = sys.argv[1:4]
    jobs = int(sys.argv[5]) if len(sys.argv) > 5 and sys.argv[4] == "--jobs" else 8
    rows = [l.rstrip("\n").split("\t") for l in open(os.path.join(corpus, "manifest.tsv"))]
    with ThreadPoolExecutor(jobs) as ex:
        out = list(ex.map(one, [(cov, corpus, r) for r in rows]))
    with open(res, "w") as f:
        for o in out:
            f.write("\t".join(o) + "\n")
    tot = len(out); ok = sum(o[3] == "PASS" for o in out)
    print(f"{ok}/{tot} PASS")
    for st in ("vs", "ps", "cs"):
        s = [o for o in out if o[1] == st]
        print(f"  {st}: {sum(o[3]=='PASS' for o in s)}/{len(s)}")

if __name__ == "__main__":
    main()
