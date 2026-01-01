#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""hwwatch_classify.py: classify the M5 desktop from `agxlog -n`, `agxlog -g` and dwm's pid / CPU.

Pure text in, one verdict line out; it touches no machine. See TOOLWATCH.md for the rules.
  hwwatch_classify.py --n FILE --g FILE [--dwm FILE] [--prev JSON] [--now EPOCH] [--save JSON]
Verdicts: OK / IDLE / DEGRADED / BROKEN. Exit code 0 always (the verdict is in the output).
"""
import argparse, json, re, sys, time

BUSY_PCT = 3.0  # dwm CPU share (of one core) above which "dwm is working" counts


def num(rx, text, default=None):
    m = re.findall(rx, text)
    return int(m[-1]) if m else default


def parse_g(t):
    f = {}
    f["latched"] = num(r"GPUDIAG state:.*?\blatched=(\d+)", t, 0)
    f["latch_fault"] = num(r"GPUDIAG state:.*?\blatch_fault=(\d+)", t, 0)
    f["latch_hung"] = num(r"GPUDIAG state:.*?\blatch_hung=(\d+)", t, 0)
    for k in ("refused", "tdr_resets", "gpu_lost", "eng_hung", "fault_recoveries"):
        f[k] = num(r"GPUDIAG submit:.*?\b%s (\d+)" % k, t, 0)
    f["hang_reports"] = num(r"hang reports taken by this driver instance: (\d+)", t, 0)
    f["g_ok"] = "GPUDIAG state:" in t
    return f


def parse_n(t):
    f = {}
    h = [l for l in t.splitlines() if "agxkmd: health:" in l and "flips/s" in l]
    if h:
        l = h[-1]
        for k, rx in (("flips_s", r"\bflips/s (\d+)"), ("submits_s", r"submits/s (\d+)"),
                      ("a2copy_s", r"2A-copy/s (\d+)"), ("a2route_s", r"2A-route/s (\d+)")):
            f[k] = num(rx, l, 0)
    else:
        f.update(flips_s=None, submits_s=None, a2copy_s=0, a2route_s=0)
    s = re.findall(r"SVSA #(\d+)", t)
    f["svsa"] = int(s[-1]) if s else None
    sl = [l for l in t.splitlines() if "display: SVSA #" in l]
    f["svsa_2a"] = bool(sl) and "boot framebuffer + 2A" in sl[-1]
    ev = []
    for m in re.finditer(r"2B full \(\d+\): (live|off)|2B full off: the service is dead|2B full off: ", t):
        ev.append("live" if m.group(1) == "live" else ("dead" if "dead" in m.group(0) else "off"))
    if not ev:
        f["b2"] = "unknown"
    elif ev[-1] == "live":
        f["b2"] = "live"
    else:  # "off" after a "service is dead" line is still dead
        f["b2"] = "dead" if "dead" in ev else "off"
    return f


def parse_dwm(t):
    best = None
    for l in t.splitlines():
        p = l.split()
        if len(p) >= 3 and p[0] == "dwm":
            try:
                c = float(p[2])
            except ValueError:
                continue
            if best is None or c > best[1]:
                best = (int(p[1]), c)
    return best  # None = gone


def classify(g, n, dwm, dwm_known, prev, now):
    R = []
    verdict = "OK"
    rank = {"OK": 0, "IDLE": 0, "DEGRADED": 1, "BROKEN": 2}

    def up(v, code, text):
        nonlocal verdict
        R.append((code, text))
        if rank[v] > rank[verdict]:
            verdict = v

    p = prev or {}
    dt = (now - p["t"]) if p.get("t") else None
    dsvsa = None
    if p.get("svsa") is not None and n["svsa"] is not None and n["svsa"] >= p["svsa"]:
        dsvsa = n["svsa"] - p["svsa"]
    dcpu = None
    if dwm and p.get("dwm_pid") == dwm[0] and p.get("dwm_cpu") is not None and dt and dt > 0:
        dcpu = 100.0 * (dwm[1] - p["dwm_cpu"]) / dt
    if p.get("refused") is not None:
        rising = g["refused"] > p["refused"]
    else:
        rising = g["refused"] > 0  # no earlier sample: any refusal on a latched GPU counts
    if not g["g_ok"]:
        up("DEGRADED", "nog", "no GPUDIAG state in agxlog -g")
    if dwm_known and dwm is None:
        up("BROKEN", "nodwm", "dwm.exe is gone")
    if g["gpu_lost"]:
        up("BROKEN", "lost", "GPU LOST")
    if g["eng_hung"]:
        up("BROKEN", "enghung", "engine hung")
    if g["latched"]:
        kind = "fault" if g["latch_fault"] else ("hung" if g["latch_hung"] else "other")
        if rising:
            up("BROKEN", "latched-refusing", "latched (%s), submissions refused (refused %d)" % (kind, g["refused"]))
        else:
            up("DEGRADED", "latched", "latched (%s), no new refusals" % kind)
    stalled = dsvsa == 0 and dcpu is not None and dcpu > BUSY_PCT
    if n["b2"] in ("dead", "off"):
        fb = n["a2copy_s"] > 0 or n["a2route_s"] > 0 or n["svsa_2a"] or (dsvsa or 0) > 0
        if g["latched"] or stalled or not fb:
            up("BROKEN", "b2-down", "2B %s, latched or no working 2A fallback" % n["b2"])
        else:
            up("DEGRADED", "b2-2a", "2B %s, 2A fallback copies" % n["b2"])
    elif stalled:
        up("DEGRADED", "stall", "dwm busy (%.0f%% CPU) but no flips" % dcpu)
    if p.get("hang_reports") is not None and g["hang_reports"] > p["hang_reports"]:
        up("DEGRADED", "hang", "hang report(s) +%d since last sample" % (g["hang_reports"] - p["hang_reports"]))
    if p.get("tdr_resets") is not None and g["tdr_resets"] > p["tdr_resets"]:
        up("DEGRADED", "tdr", "TDR reset(s) +%d since last sample" % (g["tdr_resets"] - p["tdr_resets"]))
    if verdict == "OK" and not ((n["flips_s"] or 0) > 0 or (dsvsa or 0) > 0):
        verdict = "IDLE"
        R.append(("idle", "no flips, GPU healthy"))
    return verdict, R


def main():
    a = argparse.ArgumentParser()
    a.add_argument("--n", required=True)
    a.add_argument("--g", required=True)
    a.add_argument("--dwm")
    a.add_argument("--prev")
    a.add_argument("--now", type=float, default=None)
    a.add_argument("--save")
    o = a.parse_args()
    rd = lambda p: open(p, errors="replace").read()
    g, n = parse_g(rd(o.g)), parse_n(rd(o.n))
    dwm = parse_dwm(rd(o.dwm)) if o.dwm else None
    prev = None
    if o.prev:
        try:
            prev = json.load(open(o.prev))
        except (OSError, ValueError):
            prev = None
    now = o.now if o.now is not None else time.time()
    v, R = classify(g, n, dwm, bool(o.dwm), prev, now)
    line = "%s %s | %s | latched=%d fault=%d refused=%d tdr=%d hangs=%d lost=%d 2B=%s flips/s=%s 2A-copy/s=%d svsa=%s dwm=%s" % (
        time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(now)), v, "; ".join(t for _, t in R) or "all signals normal",
        g["latched"], g["latch_fault"], g["refused"], g["tdr_resets"], g["hang_reports"], g["gpu_lost"], n["b2"],
        n["flips_s"], n["a2copy_s"], n["svsa"], ("%d/%.1fs" % dwm) if dwm else ("gone" if o.dwm else "n/a"))
    print(line)
    print("KEY %s %s" % (v, ",".join(sorted(c for c, _ in R))))
    if o.save:
        json.dump(dict(t=now, verdict=v, svsa=n["svsa"], refused=g["refused"], tdr_resets=g["tdr_resets"],
                       hang_reports=g["hang_reports"], dwm_pid=dwm[0] if dwm else None,
                       dwm_cpu=dwm[1] if dwm else None), open(o.save, "w"))


if __name__ == "__main__":
    main()
