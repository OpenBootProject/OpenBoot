#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Judge the health reads of a cpu-native run (cpu-native-test.sh, integ-test.sh, allcores-test.sh): python3 -I cpu-native-check.py RUNDIR idle|load|claim|lat|give [OTHER_RUNDIR] [--expect-cpus N]

Reads RUNDIR/health-cpuperf.txt, RUNDIR/health-cpuperf-cppc.txt and RUNDIR/console.log (hw-run --health-extra "cpuperf; cpuperf cppc").
idle: the CPPC applier is on, the guard is armed (not DISARMED), Windows evaluated \\_SB._OSC (the `cppc osc: n=` line of cpuperf cppc, n > 0), Windows read and
      wrote the CPPC window, enabled CPUs exist, no cluster dead or faulted (hw-limited and refused raises are info). The `cppc regs:` line (reads and writes per CPPC register) is printed as info.
load: as idle, and Windows asks for more than at idle: a cluster request idx above the idle run's (or above 0), and every applied idx follows
      the wanted idx (a store still being verified, or a hw-limited cluster, is tolerated).
claim (integrated object, hw-run --health-extra "input; cpuperf; cpuperf cppc; cpuperf; cpuperf cppc" after obhid.sys loaded): the EL2 input service core
      handed the trackpad over (health-input.txt: `input: state handed`, claim 0) and the CPU control kept running after that: the G-TS rounds
      (`cpuperf gts ... rounds=`, health-cpuperf.txt then health-cpuperf-2.txt) and Windows' CPPC reads (`cppc: window live ... reads=`, health-cpuperf-cppc.txt then
      health-cpuperf-cppc-2.txt) both strictly increase between the two reads (the gts rounds also count as alive when both reads show a sensor age < 2000 ms: a round takes 1000 ms and two reads can be closer), both gts lines name `host=svc` (the sweep runs on the service core), the guard is not HARD-latched and the dead-man has not tripped (`deadman=0`).
The guard is a last-resort safety net (PASSIVE 105 C, HARD 110 C; the SoC's own limiting handles normal thermals): a PASSIVE or HARD mode at
read time is info, not a failure.
fans (CPUPERF_FANS=1 image, maintainer decision 2026-11-14: the SMC owns the fans): the `fans mode=<auto|emergency|curve|max|hybrid> f0=<ac>/<tg> f1=<ac>/<tg>
      md=<F0md>/<F1md> t=<C> state=... st=... ` line is printed in both runs; under load it FAILs when the fan controller is not running (st=), when
      md is not 0 while mode=auto (something wrote F<n>md), and, with the emergency override engaged (mode=emergency), unless every fan with a target has its
      actual RPM within 300 of it. mode=auto with md=0 passes (the SMC runs the fans, nothing to track). The test modes curve|max|hybrid keep the old
      tracking check when the controller holds the fans (state=manual or mixed).
lat (all-cores image, hw-run --health-extra "el2 lat" after the load; OTHER_RUNDIR = the INPUT_SVC=core run of the same load, optional): the per-vCPU latency of the tick work
      and of the guest timer (T5 lines `lat cpu<N> work n= max= mean= hist=a/b/c/d/e vt n= max= hist=a/b/c/d/e`, buckets <=10, <=50, <=200, <=1000, >1000 us, in health-el2-lat.txt):
      every vCPU's work max < 250 us and mean < 20 us, and no guest-timer fire-to-entry over 1000 us (vt bucket e = 0). With OTHER_RUNDIR the share of work calls over 200 us
      (buckets d+e of all vCPUs) must not exceed the core run's by more than 1 percentage point.
give (all-cores test image with TICK_CONSOLE=1 TICK_STATUS=1, hw-run --no-monitor-after-launch; judged from console.log only): `el2: guest cpus 18 (debug cpu-1, service cpu-1)`,
      `dbgcore: given to the guest (cpu17)`, at least two `el2: tick status` lines, every one with cpus=18 and deadman=0, gts= rising from line to line, the last with cppc_cpus=0x3ffff
      and mtfw=ok, and the trackpad firmware line `input: settled ... trackpad load ok`.
--expect-cpus N (idle, load, claim, lat): the console carries the guest cpus line of an N-CPU boot (17: `el2: guest cpus 17 (debug cpu17, service cpu-1)`, 18: `el2: guest cpus 18
      (debug cpu-1, service cpu-1)`) and the trackpad firmware line. The gts host is `svc` (service core) or `tick` (INPUT_SVC=tick images).
FAIL only on: a HARD-latched guard, a dead cluster (lowerings or a re-sync dropped repeatedly), a faulted cluster, `cluster stuck` on the console, FATAL
(and the setup checks: image flags, owner, an armed guard, the window).
Prints one line per check and `cpu-native-check: PASS` or `cpu-native-check: FAIL <n>`; exit 0 / 1."""
import re
import sys


def read(p):
    try:
        with open(p, errors="replace") as f:
            return f.read()
    except OSError:
        return ""


def parse(cpuperf, cppc):
    d = {"clusters": {}, "cpus": []}
    m = re.search(r"build flags=0x([0-9a-f]+) owner=(\w+)", cpuperf)
    d["flags"], d["owner"] = (int(m.group(1), 16), m.group(2)) if m else (0, "?")
    m = re.search(r"guard mode=(\w+)", cpuperf)
    d["guard"] = m.group(1) if m else "?"
    m = re.search(r"guard mode=\w+.*?\blatched=(\d)", cpuperf)
    d["latched"] = int(m.group(1)) if m else 0
    for m in re.finditer(r"^c(\d) cppc req=(\S+) want=(\S+) applied=(\S+) cap=(\S+) taken=(\d+) refused=(\d+)(?: hwlim=(\d+))? stores=(\d+)\(.*?\) state=(\w+) status=0x([0-9a-f]+)", cpuperf, re.M):
        c = int(m.group(1))

        def idx(s):
            n = re.match(r"(\d+)", s)
            return int(n.group(1)) if n else None
        d["clusters"][c] = dict(req=idx(m.group(2)), want=idx(m.group(3)), applied=idx(m.group(4)), cap=idx(m.group(5)),
                                taken=int(m.group(6)), refused=int(m.group(7)), hwlim=int(m.group(8) or 0), stores=int(m.group(9)), state=m.group(10))
    for m in re.finditer(r"^c(\d) cap=\S+ target=\S+ psc=\S+ idx=\S+ mhz=\S+ writes=\d+ busy=\d+ reassert=\d+ fault=(\d+)", cpuperf, re.M):
        d["clusters"].setdefault(int(m.group(1)), {})["fault"] = int(m.group(2))
    m = re.search(r"cppc: window live cpus=(\d+) reads=(\d+) writes=(\d+) retry=(\d+) bad_access=(\d+) ro_writes=(\d+)", cppc)
    d["win"] = dict(zip(("cpus", "reads", "writes", "retry", "bad", "ro"), map(int, m.groups()))) if m else None
    m = re.search(r"^cppc osc: n=(\d+) w0=0x([0-9a-f]+) w1=0x([0-9a-f]+) w2=0x([0-9a-f]+) w3=0x([0-9a-f]+)", cppc, re.M)
    d["osc"] = dict(n=int(m.group(1)), w=[int(g, 16) for g in m.groups()[1:]], line=m.group(0)) if m else None
    m = re.search(r"^cppc regs:.*$", cppc, re.M)
    d["regs"] = m.group(0) if m else None
    for m in re.finditer(r"^cpu(\d+) c(\d) en=(\d) desired=(\d+) min=(\d+) max=(\d+) pl=(\d)", cppc, re.M):
        d["cpus"].append(dict(cpu=int(m.group(1)), cl=int(m.group(2)), en=int(m.group(3)), desired=int(m.group(4)), mn=int(m.group(5)), mx=int(m.group(6)), pl=int(m.group(7))))
    return d


FANS_RE = re.compile(r"^fans mode=(\w+) f0=(\S+)/(\S+) f1=(\S+)/(\S+) md=(\S+)/(\S+) t=(\S+) state=(\w+) st=(\w+) why=(\S+) polls=(\d+) max=(\d+) want=(\S+) mn=(-?\d+)/(-?\d+) mx=(-?\d+)/(-?\d+) w=(\d+) r=(\d+) err=(\d+) rb=(\d+)", re.M)
TRACK_RPM = 300  # emergency: actual within this of the target


def num(x):
    return None if x == "-" else int(x)


def parse_fans(cpuperf):
    """The fans line of `cpuperf` (dbg_cpuperf.c): mode, actual/target RPM per fan, the real F0md/F1md, temperature, state, Mn; None without it."""
    m = FANS_RE.search(cpuperf)
    if not m:
        return None
    g = m.groups()
    return {"line": m.group(0), "mode": g[0], "ac": [num(g[1]), num(g[3])], "tg": [num(g[2]), num(g[4])], "md": [num(g[5]), num(g[6])], "t": g[7],
            "state": g[8], "st": g[9], "why": g[10], "polls": int(g[11]), "mn": [int(g[14]), int(g[15])], "err": int(g[20]), "rb": int(g[21])}


fails = []

GUEST_CPUS_LINE = {17: "el2: guest cpus 17 (debug cpu17, service cpu-1)", 18: "el2: guest cpus 18 (debug cpu-1, service cpu-1)"}
TRACKPAD_RE = re.compile(r"input: settled .*trackpad load ok")
WORK_MAX_US, WORK_MEAN_US, AB_SHARE_PT = 250, 20, 1.0
LAT_RE = re.compile(r"^lat cpu(\d+) work n=(\d+) max=(\d+) mean=(\d+) hist=(\d+)/(\d+)/(\d+)/(\d+)/(\d+) vt n=(\d+) max=(\d+) hist=(\d+)/(\d+)/(\d+)/(\d+)/(\d+)", re.M)
HELPER_RE = re.compile(r"^lat helper work n=(\d+) max=(\d+) mean=(\d+)", re.M)
STATUS_RE = re.compile(r"el2: tick status t=(\d+) cpus=(\d+) on=(\d+) ticks_min=(\d+) work_max=(\d+) gts=(\d+) guard=(\w+) t_mc=(-?\d+) cppc_rd=(\d+) cppc_cpus=0x([0-9a-f]+) "
                       r"deadman=(\d+) claim=(\S+) mtfw=(\S+)")


def check(ok, text, bad=None):
    """One judged item: `ok   text`, or `FAIL bad` (text when no other wording is given)."""
    line = text if ok or bad is None else bad
    print(("ok   " if ok else "FAIL ") + line)
    if not ok:
        fails.append(line)


def first_int(pat, text):
    m = re.search(pat, text, re.M)
    return int(m.group(1)) if m else None


def fresh_age(text):
    """The smallest sensor age in ms of the `sensors sN=<mC>/<age>ms ...` line, None without one."""
    m = re.search(r"^sensors (.*)$", text, re.M)
    ages = [int(a) for a in re.findall(r"\bs\d=-?\d+/(\d+)ms", m.group(1))] if m else []
    return min(ages) if ages else None


def claim(run, expect=None):
    """The `claim` mode: see the docstring. The first read pair is the files without a number, the second pair the ones numbered -2 (hw-run health_file_names)."""
    names = ("health-cpuperf.txt", "health-cpuperf-2.txt", "health-cpuperf-cppc.txt", "health-cpuperf-cppc-2.txt")
    cp1, cp2, cc1, cc2 = (read(run + "/" + n) for n in names)
    inp, con = read(run + "/health-input.txt"), read(run + "/console.log")
    m = re.search(r"^input: state (\w+) .*?\bclaim (-?\d+) at", inp, re.M)
    check(bool(m) and m.group(1) == "handed" and m.group(2) == "0", "obhid claimed MTP: input state handed, claim 0",
          "no obhid claim (health-input.txt: %s)" % (m.group(0) if m else "no `input: state ... claim N at` line"))
    missing = [n for n, t in zip(names, (cp1, cp2, cc1, cc2)) if not t]
    check(not missing, "both reads exist (%s)" % ", ".join(names), "missing read file(s): " + ", ".join(missing))
    if not missing:
        r1, r2 = first_int(r"^cpuperf gts .*?\brounds=(\d+)", cp1), first_int(r"^cpuperf gts .*?\brounds=(\d+)", cp2)
        # a round completes once per 1000 ms, so two reads less than a second apart can show the same count: the sweep is also alive when both reads show a sensor that
        # was refreshed within the last 2000 ms (`sensors sN=<mC>/<age>ms`)
        ages = [fresh_age(t) for t in (cp1, cp2)]
        grew = r1 is not None and r2 is not None and r2 > r1
        fresh = all(a is not None and a < 2000 for a in ages)
        check(grew or fresh, "gts alive after the claim (rounds %s -> %s, sensor ages %s ms)" % (r1, r2, "/".join("-" if a is None else str(a) for a in ages)),
              "gts rounds did not advance after the claim (%s -> %s) and the sensors are not fresh (ages %s ms, want both < 2000)" % (r1, r2, "/".join("-" if a is None else str(a) for a in ages)))
        w1, w2 = first_int(r"^cppc: window live .*?\breads=(\d+)", cc1), first_int(r"^cppc: window live .*?\breads=(\d+)", cc2)
        check(w1 is not None and w2 is not None and w2 > w1, "CPPC reads advance after the claim (%s -> %s)" % (w1, w2),
              "CPPC reads did not advance after the claim (%s -> %s)" % (w1, w2))
        for i, t in enumerate((cp1, cp2), 1):
            m = re.search(r"^cpuperf gts .*\bhost=(svc|tick)\b", t, re.M)
            check(m is not None, "read %d: the gts line names host=%s" % (i, m.group(1) if m else "svc|tick"),
                  "read %d: the gts line does not name host=svc or host=tick (no gts line, or an image without the service-core or tick-hosted sweep)" % i)
            lat = first_int(r"^guard mode=\w+.*?\blatched=(\d)", t)
            check(lat == 0, "read %d: guard not HARD-latched (latched=%s)" % (i, lat))
            dm = first_int(r"\bdeadman=(\d)", t)
            check(dm == 0, "read %d: dead-man not tripped (deadman=%s)" % (i, dm))
    check("cluster stuck" not in con, "console has no `cluster stuck` line (dead)")
    check("FATAL" not in con, "console has no FATAL")
    if expect:
        check_guest_cpus(con, expect)
    print("cpu-native-check: " + ("PASS" if not fails else "FAIL %d" % len(fails)))
    return 0 if not fails else 1


def check_guest_cpus(con, n):
    """The console says how many CPUs the guest got: the exact line of a 17- (debug core kept) or 18-CPU boot, `guest cpus N (` for any other count; and the trackpad firmware loaded."""
    want = GUEST_CPUS_LINE.get(n)
    ok = (want in con) if want else (re.search(r"el2: guest cpus %d \(" % n, con) is not None)
    check(ok, "console has `%s`" % (want or "el2: guest cpus %d (" % n), "the console has no `%s`: the guest did not get %d CPUs the way this boot should give them" % (want or "el2: guest cpus %d (" % n, n))
    check(TRACKPAD_RE.search(con) is not None, "console has `input: settled ... trackpad load ok` (the trackpad firmware loaded)",
          "the console has no `input: settled ... trackpad load ok`: the built-in trackpad firmware did not load")


def lat_rows(text):
    """[(cpu, work n, max, mean, [hist a..e], vt n, vt max, [vt hist a..e])] of the `lat cpu<N>` lines of `el2 lat`."""
    rows = []
    for m in LAT_RE.finditer(text):
        g = [int(x) for x in m.groups()]
        rows.append((g[0], g[1], g[2], g[3], g[4:9], g[9], g[10], g[11:16]))
    return rows


def over_200_share(rows):
    """Percent of the tick work calls that took more than 200 us (histogram buckets d and e of every vCPU), None without calls."""
    n = sum(r[1] for r in rows)
    return 100.0 * sum(r[4][3] + r[4][4] for r in rows) / n if n else None


def lat(run, other, expect):
    """The `lat` mode: see the docstring."""
    text, con = read(run + "/health-el2-lat.txt"), read(run + "/console.log")
    rows = lat_rows(text)
    check(bool(rows), "health-el2-lat.txt has `lat cpu<N>` lines (%d vCPU rows)" % len(rows), "no `lat cpu<N> work ...` line in health-el2-lat.txt: an image without the T5 counters, or `el2 lat` was not read")
    for cpu, n, mx, mean, h, vn, vmx, vh in rows:
        check(n > 0, "cpu%d: the tick work was timed (n=%d)" % (cpu, n), "cpu%d: no tick work was timed (n=0): the vCPU never ticked" % cpu)
        check(mx < WORK_MAX_US, "cpu%d: work max %d us < %d" % (cpu, mx, WORK_MAX_US), "cpu%d: work max %d us, must be under %d (the tick work steals guest time)" % (cpu, mx, WORK_MAX_US))
        check(mean < WORK_MEAN_US, "cpu%d: work mean %d us < %d" % (cpu, mean, WORK_MEAN_US), "cpu%d: work mean %d us, must be under %d" % (cpu, mean, WORK_MEAN_US))
        check(vh[4] == 0, "cpu%d: guest timer fire-to-entry never over 1000 us (vt max %d us)" % (cpu, vmx),
              "cpu%d: %d guest timer fire(s) took over 1000 us to reach the guest (vt hist %s)" % (cpu, vh[4], "/".join(map(str, vh))))
    hm = HELPER_RE.search(text)
    if hm:
        print("info launch helper work n=%s max=%s us mean=%s us" % hm.groups())
    share = over_200_share(rows)
    print("info work calls over 200 us: %s" % ("-" if share is None else "%.2f%%" % share))
    if other:
        base = over_200_share(lat_rows(read(other + "/health-el2-lat.txt")))
        check(base is not None, "the core run (%s) has lat rows" % other, "the core run (%s) has no `lat cpu<N>` rows: nothing to compare with" % other)
        if base is not None and share is not None:
            check(share <= base + AB_SHARE_PT, "over-200 us share %.2f%% <= core run %.2f%% + %.0f pt" % (share, base, AB_SHARE_PT),
                  "over-200 us share %.2f%% is more than %.0f pt above the core run's %.2f%%" % (share, AB_SHARE_PT, base))
    if expect:
        check_guest_cpus(con, expect)
    check("FATAL" not in con, "console has no FATAL")
    print("cpu-native-check: " + ("PASS" if not fails else "FAIL %d" % len(fails)))
    return 0 if not fails else 1


def give(run):
    """The `give` mode: see the docstring. Judged from console.log alone: the run sent nothing on ch-0 after the jump."""
    con = read(run + "/console.log")
    check(GUEST_CPUS_LINE[18] in con, "console has `%s`" % GUEST_CPUS_LINE[18], "the console has no `%s`: the guest was not given 18 CPUs" % GUEST_CPUS_LINE[18])
    check("dbgcore: given to the guest (cpu17)" in con, "console has `dbgcore: given to the guest (cpu17)`", "the console has no `dbgcore: given to the guest (cpu17)`: cpu17 was not handed over")
    st = [m for m in STATUS_RE.finditer(con)]
    check(len(st) >= 2, "%d `el2: tick status` lines (at least 2)" % len(st), "only %d `el2: tick status` line(s), need at least 2 (a status comes every 10 s)" % len(st))
    if st:
        bad = [m.group(0) for m in st if int(m.group(2)) != 18]
        check(not bad, "every status line has cpus=18", "status line without cpus=18: " + (bad[0] if bad else ""))
        bad = [m.group(0) for m in st if int(m.group(11)) != 0]
        check(not bad, "every status line has deadman=0", "status line with deadman not 0: " + (bad[0] if bad else ""))
        gts = [int(m.group(6)) for m in st]
        check(all(b > a for a, b in zip(gts, gts[1:])) and len(gts) >= 2, "gts rises from line to line (%s)" % "->".join(map(str, gts)),
              "gts does not rise from line to line (%s): the guard sweep stopped" % "->".join(map(str, gts)))
        last = st[-1]
        check(int(last.group(10), 16) == 0x3ffff, "last status line: cppc_cpus=0x%s" % last.group(10), "last status line has cppc_cpus=0x%s, want 0x3ffff (every one of the 18 CPUs wrote its CPPC window)" % last.group(10))
        check(last.group(13) == "ok", "last status line: mtfw=ok", "last status line has mtfw=%s, want ok (the trackpad firmware must load)" % last.group(13))
        print("info last status: " + last.group(0))
    check(TRACKPAD_RE.search(con) is not None, "console has `input: settled ... trackpad load ok`", "the console has no `input: settled ... trackpad load ok`: the built-in trackpad firmware did not load")
    check("FATAL" not in con, "console has no FATAL")
    print("cpu-native-check: " + ("PASS" if not fails else "FAIL %d" % len(fails)))
    return 0 if not fails else 1


def split_args(argv):
    """(positional args, expect-cpus or None); None for the positionals when --expect-cpus is not followed by a number."""
    pos, expect, i = [], None, 1
    while i < len(argv):
        if argv[i] == "--expect-cpus":
            if i + 1 >= len(argv) or not argv[i + 1].isdigit():
                return None, None
            expect, i = int(argv[i + 1]), i + 2
        else:
            pos.append(argv[i])
            i += 1
    return pos, expect


def main(argv):
    pos, expect = split_args(argv)
    if pos is None or len(pos) < 2 or pos[1] not in ("idle", "load", "claim", "lat", "give"):
        print(__doc__)
        return 2
    argv = [argv[0]] + pos
    run, mode = argv[1], argv[2]
    if mode == "claim":
        return claim(run, expect)
    if mode == "lat":
        return lat(run, argv[3] if len(argv) > 3 else None, expect)
    if mode == "give":
        return give(run)
    cp, cc, con = read(run + "/health-cpuperf.txt"), read(run + "/health-cpuperf-cppc.txt"), read(run + "/console.log")
    d = parse(cp, cc)

    check(bool(cp) and bool(cc), "health-cpuperf.txt and health-cpuperf-cppc.txt exist")
    check(bool(d["flags"] & 0x80), "image has the CPPC applier (build flags bit 0x80)")
    check(d["owner"] == "svc", "the service core hosts the guard (owner=svc), got %s" % d["owner"])
    check(d["guard"] in ("NORMAL", "PASSIVE", "HARD"), "guard is armed (mode %s)" % d["guard"])
    if d["guard"] in ("PASSIVE", "HARD"):
        print("info guard mode %s: the last-resort net stepped in (PASSIVE >= 105 C steps the cap down one idx per round, HARD >= 110 C is idx 0); not a failure" % d["guard"])
    check(d["latched"] == 0, "guard not HARD-latched (latched=%d)" % d["latched"])
    w = d["win"]
    check(w is not None, "cpuperf cppc: window live")
    if w:
        check(w["reads"] > 0, "Windows read the CPPC registers (reads=%d)" % w["reads"])
        check(w["writes"] > 0, "Windows wrote the CPPC registers (writes=%d)" % w["writes"])
        check(w["bad"] == 0, "no bad accesses (bad_access=%d)" % w["bad"])
    o = d["osc"]
    check(o is not None and o["n"] > 0, "Windows evaluated _OSC (n>0): %s" % (o["line"] if o else "no `cppc osc:` line (image older than status page v6, or window not live)"))
    if o and o["n"] > 0:
        # w0 is the evaluation count the AML kept itself, w1 the last DWORD2 Windows asked for, w2 what we granted (0x4060 = CPPC, CPPC v2, flexible
        # address space), w3 the last DWORD1; informational, the judged item is n > 0
        print("info _OSC evaluations=%d requested=0x%x granted=0x%x query/status=0x%x" % (o["w"][0], o["w"][1], o["w"][2], o["w"][3]))
    if d["regs"]:
        print("info " + d["regs"])
    en = [c for c in d["cpus"] if c["en"]]
    check(len(en) > 0, "some CPUs have CPPC enabled by Windows (%d of %d)" % (len(en), len(d["cpus"])))
    check(len(d["clusters"]) == 3, "three cluster lines")
    for c, v in sorted(d["clusters"].items()):
        # hw-limited (the SoC accepted the target and holds CUR below it: thermal / power) is native behaviour: info. Refused = the hardware
        # dropped a request (TGT stayed); that is a FAIL here, a refused raise is retried after a back-off but should not happen at all
        if v.get("hwlim", 0):
            print("info c%d: hw-limited %d time(s): the SoC held CUR below an accepted target (native limiting, not a failure; applied idx %s)" % (c, v["hwlim"], v.get("applied")))
        if v.get("refused", 0):
            print("info c%d: %d raise(s) dropped by the hardware (refused); capped for a back-off and retried, dead only after repeated lowering failures" % (c, v["refused"]))
        check(v.get("fault", 0) == 0, "c%d: not faulted" % c)
        check(v.get("state") != "dead", "c%d: not dead" % c)
    for ln in con.splitlines():
        if "hw-limited" in ln and "cpuperf:" in ln:
            print("info console: " + ln.strip())
    for ln in con.splitlines():
        if "cpuperf:" in ln and "not taken" in ln and "cluster stuck" not in ln:
            print("info console: " + ln.strip())
    check("cluster stuck" not in con, "console has no `cluster stuck` line (dead)")
    check("FATAL" not in con, "console has no FATAL")
    if expect:
        check_guest_cpus(con, expect)
    fans = parse_fans(cp)
    if fans:
        print("info " + fans["line"])
    if mode == "load":
        check(fans is not None and fans["st"] == "run",
              "the fan controller runs (st=%s why=%s polls=%d)" % (fans["st"], fans["why"], fans["polls"]) if fans else
              "the fan controller runs (no `fans` line: image without CPUPERF_FANS=1 or status page older than v8)")
        if fans:
            if fans["mode"] == "auto":
                # the SMC owns the fans: md must be 0 (an unread md is info, not a failure)
                for i in range(2):
                    if fans["md"][i] is None:
                        print("info fan %d: F%dmd not read yet (md=-)" % (i, i))
                    else:
                        check(fans["md"][i] == 0, "fans in SMC auto: F%dmd is %d, must be 0 while mode=auto (the SMC runs the fans, nothing of ours wrote it)" % (i, fans["md"][i]))
            elif fans["mode"] == "emergency" or fans["state"] != "auto":
                what = "emergency override engaged" if fans["mode"] == "emergency" else "mode=%s" % fans["mode"]
                for i in range(2):
                    ac, tg = fans["ac"][i], fans["tg"][i]
                    if fans["mn"][i] < 0 or tg is None:
                        continue
                    check(ac is not None and abs(ac - tg) <= TRACK_RPM, "fan %d tracks its target (%s: actual %s RPM, target %s RPM, md=%s)" % (i, what, ac, tg, fans["md"][i]))
            else:
                print("info fans in SMC auto (test mode %s), nothing to track" % fans["mode"])
    if mode == "load":
        top = max([v["req"] for v in d["clusters"].values() if v.get("req") is not None] + [0])
        base = 0
        if len(argv) > 3:
            bi = parse(read(argv[3] + "/health-cpuperf.txt"), read(argv[3] + "/health-cpuperf-cppc.txt"))
            base = max([v["req"] for v in bi["clusters"].values() if v.get("req") is not None] + [0])
        check(top > base, "Windows asks for more under load (max request idx %d, idle %d)" % (top, base))
        for c, v in sorted(d["clusters"].items()):
            if v.get("want") is None or v.get("applied") is None:
                continue
            check(v["applied"] == v["want"] or v["state"] in ("verify", "resync", "hwlim") or v.get("hwlim", 0) > 0,
                  "c%d: applied idx %s follows wanted idx %s (state %s)" % (c, v["applied"], v["want"], v["state"]))
    print("cpu-native-check: " + ("PASS" if not fails else "FAIL %d" % len(fails)))
    return 0 if not fails else 1


sys.exit(main(sys.argv))
