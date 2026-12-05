#!/usr/bin/env python3 -I
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Build the DXIL corpus of the compiler coverage run (host side, Linux).

  build_corpus.py OUTDIR [--dxgs DIR] [--dxc PATH] [--jobs N]

Sources (HLSL):  coverage/hlsl/*.hlsl (own + gpubench), the scene shaders of the repo (win/apps/d3d12tri/scenes, win/gpu/agxumd/m2,
tools/agxdxil/hlsl, tests/agxumd_host/data) and, when --dxgs is given, Microsoft DirectX-Graphics-Samples (MIT; fetch_dxgs.sh pins the commit).
Entry points are found by trying every function name of a file as vs / ps / cs (SM 6.0, default optimisation); dxc's own semantic validation
rejects helpers and wrong stages.  Output: OUTDIR/dxil/<group>__<file>__<entry>.<stage>.dxbc and OUTDIR/manifest.tsv (id, stage, group, source, entry).
Raytracing, mesh / amplification, geometry / hull / domain stages and work graphs are not in the corpus: the UMD has no use for them yet.
"""
import os, re, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
FN = re.compile(r'(?m)^[ \t]*(?:\[[^\]\n]*\][ \t]*\n?[ \t]*)*(?:(?:static|inline|precise|const|uniform|export)\s+)*[\w<>:,]+\s+(\w+)\s*\([^;{}]*\)\s*(?::\s*\w+)?\s*\{')
SKIP = {"if", "for", "while", "switch", "return", "else", "do"}
SKIP_DIRS = ("D3D12RaytracingFallback", "Raytracing", "MeshShaders", "WorkGraphs", "HelloWorkGraphs", "RTAO", "Fallback", "StateObject", "PartialGraphics")

def candidates(path):
    try:
        txt = open(path, encoding="utf-8", errors="replace").read()
    except OSError:
        return []
    names = []
    for m in FN.finditer(txt):
        n = m.group(1)
        if n not in SKIP and n not in names:
            names.append(n)
    cs = "numthreads" in txt or "#include" in txt
    return names, cs

def run_dxc(dxc, path, entry, prof, incs, out):
    cmd = [dxc, "-T", prof, "-E", entry, "-Fo", out, "-HV", "2021"] + sum([["-I", i] for i in incs] , []) + [path]
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
    return r.returncode == 0

def work(job):
    dxc, group, path, outdir, incs = job
    res = []
    got = candidates(path)
    if not got:
        return res
    names, cs = got
    if "main" not in names:
        names.append("main")      # wrapper files that #include the body (MiniEngine)
    base = os.path.splitext(os.path.basename(path))[0]
    rel = os.path.dirname(os.path.relpath(path, REPO if path.startswith(REPO) else os.path.dirname(os.path.dirname(path))))
    if group.startswith("dxgs"):      # unique ids: the sample directory is part of the name
        parts = [x for x in path.split("/") if x not in ("Samples", "Desktop", "src", "Shaders", "MiniEngine", "Core", "Model", "TechniqueDemos")]
        base = "_".join(parts[parts.index("dxgs") + 1:-1] + [base]) if "dxgs" in parts else base
    for n in names:
        for st, prof in (("cs", "cs_6_0"), ("ps", "ps_6_0"), ("vs", "vs_6_0")):
            if st == "cs" and not cs:
                continue
            sid = f"{group}__{base}__{n}.{st}"
            out = os.path.join(outdir, "dxil", sid + ".dxbc")
            if run_dxc(dxc, path, n, prof, incs, out):
                res.append((sid, st, group, os.path.relpath(path, REPO) if path.startswith(REPO) else path, n))
                break
    return res

def collect(dxgs):
    jobs = []
    def add(group, d, incs=()):
        if not os.path.isdir(d):
            return
        for root, _, files in os.walk(d):
            if any(s in root for s in SKIP_DIRS):
                continue
            for f in sorted(files):
                if f.endswith((".hlsl",)):
                    jobs.append((group, os.path.join(root, f), [root] + list(incs)))
    add("own", os.path.join(HERE, "hlsl"))
    for d in ("win/apps/d3d12tri/scenes", "win/gpu/agxumd/m2", "tools/agxdxil/hlsl", "tests/agxumd_host/data"):
        add("scene", os.path.join(REPO, d))
    if dxgs:
        mini = os.path.join(dxgs, "MiniEngine")
        add("dxgs-mini", os.path.join(mini, "Core", "Shaders"), [os.path.join(mini, "Core", "Shaders"), os.path.join(mini, "Core")])
        add("dxgs-mini", os.path.join(mini, "Model", "Shaders"), [os.path.join(mini, "Core", "Shaders"), os.path.join(mini, "Model", "Shaders")])
        add("dxgs-samples", os.path.join(dxgs, "Samples"))
        add("dxgs-demos", os.path.join(dxgs, "TechniqueDemos"))
    return jobs

def main():
    a = sys.argv[1:]
    if not a:
        sys.exit(__doc__)
    outdir = a[0]; dxgs = None; dxc = "./scratch/agxdxil-build/dl-dxc/bin/dxc"; jobsn = 16
    i = 1
    while i < len(a):
        if a[i] == "--dxgs": dxgs = a[i + 1]; i += 2
        elif a[i] == "--dxc": dxc = a[i + 1]; i += 2
        elif a[i] == "--jobs": jobsn = int(a[i + 1]); i += 2
        else: sys.exit("bad arg " + a[i])
    os.makedirs(os.path.join(outdir, "dxil"), exist_ok=True)
    jobs = [(dxc, g, p, outdir, inc) for g, p, inc in collect(dxgs)]
    rows = []
    with ThreadPoolExecutor(jobsn) as ex:
        for r in ex.map(work, jobs):
            rows += r
    rows.sort()
    with open(os.path.join(outdir, "manifest.tsv"), "w") as f:
        for r in rows:
            f.write("\t".join(r) + "\n")
    print(f"{len(jobs)} source files, {len(rows)} entry points compiled")

if __name__ == "__main__":
    main()
