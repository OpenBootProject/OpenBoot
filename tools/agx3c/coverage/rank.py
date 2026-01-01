#!/usr/bin/env python3 -I
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""rank.py RESULT.tsv [BEFORE.tsv]   -> markdown: pass rate per stage and group, and the ranked table of first-refusal causes (shaders blocked, distinct HLSL files, examples)."""
import collections, sys

def load(p):
    return [l.rstrip("\n").split("\t") for l in open(p)]

def main():
    rows = load(sys.argv[1])
    before = {r[0]: r for r in load(sys.argv[2])} if len(sys.argv) > 2 else {}
    def rate(sel):
        s = [r for r in rows if sel(r)]
        ok = sum(r[3] == "PASS" for r in s)
        b = [before[r[0]] for r in s if r[0] in before]
        bo = sum(x[3] == "PASS" for x in b)
        return f"{ok}/{len(s)}" + (f" (before {bo}/{len(b)})" if before else "")
    print("| set | pass |\n|---|---|")
    print(f"| all | {rate(lambda r: True)} |")
    for st in ("vs", "ps", "cs"):
        print(f"| {st} | {rate(lambda r, st=st: r[1] == st)} |")
    for g in sorted({r[2] for r in rows}):
        print(f"| group {g} | {rate(lambda r, g=g: r[2] == g)} |")
    c = collections.defaultdict(list)
    for r in rows:
        if r[3] != "PASS":
            c[(r[1], r[4], r[5])].append(r)
    print("\n| rank | stage | phase | blocked | HLSL files | first refusal | example |\n|---|---|---|---|---|---|---|")
    for i, (k, v) in enumerate(sorted(c.items(), key=lambda kv: -len(kv[1])), 1):
        files = {x[0].rsplit("__", 1)[0] for x in v}
        print(f"| {i} | {k[0]} | {k[1]} | {len(v)} | {len(files)} | {k[2][:150].replace('|', '/')} | {v[0][0]} |")

if __name__ == "__main__":
    main()
