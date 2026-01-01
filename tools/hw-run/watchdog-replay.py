#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""watchdog-replay: what the silence watchdog of hw-run would have done to the recorded runs. No hardware, nothing sent anywhere, read-only on runs/.

  watchdog-replay.py [--runs DIR] [--since YYYY-MM-DD] [--last-good N] [--label L ...] [--json]

For every run directory with a result.json and a monitor.log of the native chain the probe's own commands (result.json monitor_commands.caller, matched in order against monitor.log, which
holds one line `<run s> <cmd> ok|NO-REPLY <s>s` per read) are fed through the SAME functions the tool uses (hw-run's mon_budget, silent_streak, SILENT_K), and the hand-over / first-reply
phases of result.json against HANDOVER_BANNER_S / NATIVE_UP_S:
  * a recorded NO-REPLY of 0.8 x 20 s or more is a timeout when the new budget of that command is 20 s (the observation is valid); when the new budget is longer (`-t`, table) the recorded
    20 s proves nothing about the longer wait: counted as a reply that might have come (the streak is reset: the conservative side for the false-abort count, the slow side for the time to abort);
  * a recorded NO-REPLY of a few seconds or less is a reply dropped as another command's: no count, no reset (as in the tool);
  * the abort is at the start of the SILENT_K-th timeout plus its budget.
Prints, per run that would be aborted, the second of the run it would end at against the second it did end at, and the false aborts among the runs whose verdict was OK (must be 0).
"""
import argparse, importlib.machinery, importlib.util, json, os, re, sys

HERE = os.path.dirname(os.path.realpath(__file__))


def load_hw():
    loader = importlib.machinery.SourceFileLoader("hwrun", os.path.join(HERE, "hw-run"))
    spec = importlib.util.spec_from_loader("hwrun", loader)
    mod = importlib.util.module_from_spec(spec)
    loader.exec_module(mod)
    return mod


LINE = re.compile(r"^(\d+\.\d+) (.*) (ok|NO-REPLY) (\d+\.\d+)s$")


def read_monitor_log(path):
    out = []
    try:
        for ln in open(path, errors="replace"):
            m = LINE.match(ln.rstrip("\n"))
            if m:
                out.append((float(m.group(1)), m.group(2), m.group(3) == "ok", float(m.group(4))))
    except OSError:
        pass
    return out


def caller_commands(res):
    mc = (res.get("monitor_commands") or {}).get("caller") or []
    return [c["cmd"] for c in mc if c.get("phase") in ("mon", "mon-after")]


def align(entries, cmds):
    """The monitor.log entries that are the probe's own commands: the in-order match of `cmds` (the first occurrence after the previous match)."""
    out, i = [], 0
    for c in cmds:
        while i < len(entries) and entries[i][1] != c:
            i += 1
        if i == len(entries):
            break
        out.append(entries[i])
        i += 1
    return out


def health_tail(entries, probe):
    """The health reads (info, nvme, el2cpus) that follow the last probe command in monitor.log: they count in the same streak."""
    if not probe:
        return []
    i = entries.index(probe[-1]) + 1
    out = []
    for e in entries[i:i + 3]:
        if e[1] in ("info", "nvme", "el2cpus"):
            out.append(e)
        else:
            break
    return out


def replay_commands(hw, probe, k=None, idle_old=None):
    """-> None (never aborted) or {"at": run seconds of the abort, "k": streak, "sent": n, "skipped": n, "first_silent": run seconds, "cmd": the first silent command}."""
    k = k or hw.SILENT_K
    idle_old = idle_old or hw.MON_IDLE_S
    streak, first = 0, None
    for n, (t0, cmd, ok, dur) in enumerate(probe):
        idle, _ = hw.mon_budget(cmd)
        if ok:
            streak, first = 0, None
            continue
        was_timeout = dur >= 0.8 * idle_old
        if not was_timeout:
            continue                                   # dropped as another command's: neither
        if idle is not None and idle > idle_old:
            streak, first = 0, None                    # a longer wait than the recorded one: unknown outcome
            continue
        if streak == 0:
            first = (t0, cmd)
        streak += 1
        if streak >= k:
            return {"at": round(t0 + dur, 1), "k": streak, "sent": n + 1, "skipped": len(probe) - n - 1, "first_silent": first[0], "cmd": first[1]}
    return None


def replay_handover(hw, phases):
    """-> (would_abort, at_s_after_the_handover_command, which) from result.json phases: the banner deadline, readiness and the first reply deadline."""
    ph = {p["name"]: p for p in phases or []}
    h = ph.get("native handover")
    if h and h["s"] > hw.HANDOVER_BANNER_S + hw.HANDOVER_READY_S:       # 180 s: no banner; 97 s: banner, no readiness: both ran into the old ceilings
        return True, hw.HANDOVER_BANNER_S, "handover"
    u = ph.get("new image (native)")
    if u and u["s"] > hw.NATIVE_UP_S:
        return True, hw.NATIVE_UP_S, "first reply"
    return False, None, None


def runs(rundir, since=None):
    for label in sorted(os.listdir(rundir)):
        rj = os.path.join(rundir, label, "result.json")
        if not os.path.isfile(rj):
            continue
        try:
            res = json.load(open(rj))
        except ValueError:
            continue
        if since and (res.get("started_utc") or "") < since:
            continue
        yield label, res


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--runs", default=os.environ.get("HWRUN_DIR", os.path.join(os.environ.get("OB_REPO", "."), ".hwrun")) + "/runs")
    ap.add_argument("--since", default="2026-11-17")
    ap.add_argument("--last-good", type=int, default=200)
    ap.add_argument("--label", action="append", default=[])
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args(argv)
    hw = load_hw()
    good, bad, aborted = [], [], []
    for label, res in runs(a.runs, a.since):
        if (res.get("chain") or {}).get("mode") != "native" or res.get("profile") != "probe":
            continue
        cmds = caller_commands(res)
        probe = align(read_monitor_log(os.path.join(a.runs, label, "monitor.log")), cmds)
        r = replay_commands(hw, probe + health_tail(read_monitor_log(os.path.join(a.runs, label, "monitor.log")), probe))
        h = replay_handover(hw, res.get("phases"))
        row = {"label": label, "started": res.get("started_utc"), "verdict": res.get("verdict"), "exit": res.get("exit_code"), "duration_s": res.get("duration_s"), "cmds": len(probe)}
        if r:
            row.update(abort="monitor", abort_at=r["at"], first_silent=r["first_silent"], first_cmd=r["cmd"], skipped=r["skipped"])
        elif h[0]:
            row.update(abort=h[2], abort_at=None, after_s=h[1])
        if res.get("verdict") == "OK" and res.get("exit_code") == 0:
            good.append(row)
        if row.get("abort"):
            aborted.append(row)
        if a.label and label in a.label:
            bad.append(row)
    good.sort(key=lambda r: r["started"] or "")
    last = good[-a.last_good:]
    out = {"good_runs": len(good), "false_aborts_all_good": [r["label"] for r in good if r.get("abort")],
           "last_good": {"n": len(last), "from": last[0]["label"] if last else None, "to": last[-1]["label"] if last else None, "false_aborts": [r["label"] for r in last if r.get("abort")]},
           "aborted": aborted, "asked": bad}
    if a.json:
        print(json.dumps(out, indent=1))
    else:
        print("good (OK, exit 0) native probe runs since %s: %d; false aborts: %s" % (a.since, len(good), out["false_aborts_all_good"] or "none"))
        print("last %d of them (%s .. %s): false aborts: %s" % (len(last), out["last_good"]["from"], out["last_good"]["to"], out["last_good"]["false_aborts"] or "none"))
        print("%d runs would be aborted:" % len(aborted))
        for r in aborted:
            print("  %-22s %s verdict %-9s exit %-3s ran %7.1f s, abort at %s (first silent command at %s s: %s) skipped %s" % (
                r["label"], r["started"], r["verdict"], r["exit"], r["duration_s"] or 0, ("%.1f s" % r["abort_at"]) if r.get("abort_at") else "%d s after the hand-over command" % r["after_s"],
                r.get("first_silent"), r.get("first_cmd"), r.get("skipped")))
    return 1 if out["false_aborts_all_good"] else 0


if __name__ == "__main__":
    sys.exit(main())
