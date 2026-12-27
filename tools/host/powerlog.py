#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Power, battery and temperatures of the M5 next to a hardware run, from the EL2 monitor command `power` (SMC_TELEM=1 images) over the debug link.
Read-only: the command prints values EL2 has cached.

  powerlog.py may-start [--over 30] [--load-watts 60] [--free-batt 50] [--min-batt 30]
                                             reads for 30 s and judges the averages; "may start: yes|no|unknown: reason". Exit 0 yes, 1 no, 2 not known (treat it
                                             as no). No when the battery drains, when less comes in than is used, at 30 % or less, and when less than 60 W come
                                             in with the battery at 50 % or less (the load of the run comes on top)
  powerlog.py log FILE [--every 5] [--for S] [--pid PID]
                                             appends "UTC-time line" every 5 s until S seconds are over or PID (the run) has ended; a failed read is
                                             logged as "NO READING: why" and the log goes on. Exit 0; 2 when not one reading came
Link: oblinkd at OBLINK_CTL (host:port, default 127.0.0.1:17766)."""
import argparse, datetime, os, re, sys, time

MAX_AGE_MS = 5000  # a value older than this does not answer may-start
SLACK_W = 1.0      # pdc and psys are read at different moments: a smaller deficit is not called one


def parse(line):
    """{name: int, float or str}; a '?' becomes None. None when the line is not the answer of `power`."""
    line = line.strip()
    if not line.startswith("power: page="):
        return None
    d = {}
    for name, v in re.findall(r"(\w+)=(\S+)", line):
        m = re.fullmatch(r"(-?\d+(?:\.\d+)?)(mA|mV|mW|ms|rpm|C|%)?", v)
        d[name] = None if v == "?" else (float(m[1]) if "." in m[1] else int(m[1])) if m else v
    return d


def usable(d):
    """None when the reading can be judged, else why not"""
    if d is None:
        return "no `power` line (an image without SMC_TELEM, or no EL2 monitor)"
    if d.get("page") != "live":
        return "the telemetry page is %s" % d.get("page")
    for age in ("src_age", "pwr_age"):
        if d.get(age) is None or d[age] > MAX_AGE_MS:
            return "no fresh reading of the battery current or the power"
    if any(d.get(k) is None for k in ("batt_i", "psys", "pdc")):
        return "battery current, system power or power coming in is missing"
    return None


def may_start(ds, min_batt=30, load_w=60, free_batt=50, min_n=5):
    """The readings of one stretch of time -> (True yes / False no / None not known, reason).
    Judged by the averages of the battery current and the watts. The mains and charging flags are not used: on 2026-12-22 both said 1 while the battery drained.
    pdc is what the machine draws from its source now, not what the source could give: a strong charger on a full, idle machine reads low as well. Then the battery
    percentage has to answer (above free_batt)."""
    bad = [w for w in map(usable, ds) if w]
    good = [d for d in ds if not usable(d)]
    if len(good) < min_n or len(bad) > len(ds) // 4:
        return None, "%d of %d readings usable%s" % (len(good), len(ds), ", last problem: " + bad[-1] if bad else "")
    cur, psys, pdc = (sum(d[k] for d in good) / len(good) / u for k, u in (("batt_i", 1), ("psys", 1000), ("pdc", 1000)))
    pcts = [d["batt"] for d in good if d.get("batt") is not None]
    pct = min(pcts) if pcts else None
    seen = "%.1f W in, %.1f W used, battery %+.0f mA, %s" % (pdc, psys, cur, "%d %%" % pct if pct is not None else "percentage not known")
    if cur < 0:
        return False, "the battery is discharging: " + seen
    if pdc < psys - SLACK_W:
        return False, "less power comes in than is used: " + seen
    if pct is not None and pct <= min_batt:
        return False, "battery not above %d %%: %s" % (min_batt, seen)
    if pdc < load_w and (pct is None or pct <= free_batt):
        return False, "less than %g W coming in and the battery not above %d %%, no margin for the load: %s" % (load_w, free_batt, seen)
    return True, seen


def link():
    sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "oblink"))
    from oblink.client import Oblink

    host, _, port = os.environ.get("OBLINK_CTL", "127.0.0.1:17766").rpartition(":")
    return Oblink(host or "127.0.0.1", int(port))


def reader():
    """One reading per call; the connection is made again after a failure."""
    box = []

    def read():
        try:
            if not box:
                box.append(link())
            return box[0].mon("power").strip()
        except Exception:
            if box:
                try:
                    box.pop().close()
                except OSError:
                    pass
            raise

    return read


def collect(read, over, every=3.0, now=time.monotonic, sleep=time.sleep):
    """-> (the parsed readings of `over` seconds, None for a failed one; the last text)"""
    t0, ds, last = now(), [], ""
    while True:
        try:
            last = read()
            ds.append(parse(last))
        except Exception as x:
            last = "%s %s" % (type(x).__name__, x)
            ds.append(None)
        if now() - t0 + every > over:
            return ds, last
        sleep(every)


def alive(pid):
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        pass
    return True


def log(read, out, every, total=None, running=lambda: True, now=time.monotonic, sleep=time.sleep):
    """-> the number of readings. Every reading is flushed at once: the last line before a power loss is the one that counts."""
    t0, n, k = now(), 0, 0
    while running() and (total is None or now() - t0 < total):
        try:
            line = read()
            ok = parse(line) is not None
            line = line if ok else "NO READING: " + (line.splitlines() or ["empty answer"])[0]
            n += ok
        except Exception as x:
            line = "NO READING: %s %s" % (type(x).__name__, x)
        out.write("%s %s\n" % (datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"), line))
        out.flush()
        os.fsync(out.fileno())
        k = max(k + 1, int((now() - t0) / every))  # a slow answer skips a turn, it does not make the next ones pile up
        while running() and now() - t0 < k * every and (total is None or now() - t0 < total):
            sleep(0.25)
    return n


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    a = sub.add_parser("may-start")
    a.add_argument("--min-batt", type=int, default=30)
    a.add_argument("--over", type=float, default=30, help="seconds to average over")
    a.add_argument("--load-watts", type=float, default=60, help="power that must come in when the battery is not above --free-batt")
    a.add_argument("--free-batt", type=int, default=50, help="above this percentage the power coming in is not asked for")
    a = sub.add_parser("log")
    a.add_argument("file")
    a.add_argument("--every", type=float, default=5)
    a.add_argument("--for", dest="total", type=float)
    a.add_argument("--pid", type=int)
    a = ap.parse_args(argv)
    if a.cmd == "may-start":
        ds, last = collect(reader(), a.over)
        yes, why = may_start(ds, a.min_batt, a.load_watts, a.free_batt)
        print("may start: %s: %s" % ({True: "yes", False: "no", None: "unknown"}[yes], why))
        print("last reading: " + last)
        return {True: 0, False: 1, None: 2}[yes]
    with open(a.file, "a") as f:
        n = log(reader(), f, a.every, a.total, (lambda: alive(a.pid)) if a.pid else (lambda: True))
    return 0 if n else 2


if __name__ == "__main__":
    sys.exit(main())
