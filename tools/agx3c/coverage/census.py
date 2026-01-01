#!/usr/bin/env python3 -I
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""census.py CORPUS_DIR AGX3COV RESULT.tsv OUT.json [--jobs N]
Second view of the coverage run, independent of the first refusal: dumps the NIR the back end sees for every shader (AGX3C_NIR_DUMP; vertex shaders whose key the UMD cannot derive are forced through
with the widest base, AGX3COV_FORCE_KEY) and records which NIR operations / intrinsics / texture ops / variable kinds / control flow each shader contains.
OUT.json: {id: {"status": PASS|FAIL..., "ops": [...], "features": [...]}}"""
import json, os, re, subprocess, sys
from concurrent.futures import ThreadPoolExecutor

OP = re.compile(r"=\s+(?:\((?:[a-z0-9]+)\))?(@?[a-z][a-z0-9_]*)")
def one(a):
    cov, corpus, sid, st = a
    env = dict(os.environ, AGX3C_NIR_DUMP="1", AGX3COV_FORCE_KEY="1")
    try:
        r = subprocess.run([cov, st, os.path.join(corpus, "dxil", sid + ".dxbc")], capture_output=True, text=True, timeout=120, env=env)
    except subprocess.TimeoutExpired:
        return sid, {"ops": [], "features": ["timeout"]}
    ops, feat = set(), set()
    for l in r.stderr.splitlines():
        t = l.strip()
        m = OP.search(l)
        if m and re.match(r"^(con|div)\s", t):
            ops.add(m.group(1))
        if t.startswith("decl_var"):
            parts = t.split()
            feat.add("var:" + parts[1] + (":array" if "[" in t else ""))
            for k in ("image", "texture", "sampler", "atomic"):
                if k in t: feat.add("var:" + k)
        if t.startswith("loop {"): feat.add("loop")
        if t.startswith("if "): feat.add("if")
        if t.startswith("decl_function") and "main" not in t: feat.add("function")
    return sid, {"ops": sorted(ops), "features": sorted(feat)}

def main():
    corpus, cov, res, out = sys.argv[1:5]
    jobs = int(sys.argv[6]) if len(sys.argv) > 6 and sys.argv[5] == "--jobs" else 8
    rows = [l.rstrip("\n").split("\t") for l in open(res)]
    status = {r[0]: r[3] for r in rows}
    stage = {r[0]: r[1] for r in rows}
    with ThreadPoolExecutor(jobs) as ex:
        got = dict(ex.map(one, [(cov, corpus, r[0], r[1]) for r in rows]))
    for k, v in got.items():
        v["status"] = status[k]; v["stage"] = stage[k]
    json.dump(got, open(out, "w"), indent=0, sort_keys=True)
    print(len(got), "shaders")

if __name__ == "__main__":
    main()
