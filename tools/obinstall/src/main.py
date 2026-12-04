# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Installer entry: collect, plan, show, confirm, run stage 1. Runner and prompts are injected."""
import argparse
import os
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import diskutil  # noqa: E402
import osenum  # noqa: E402
import planner  # noqa: E402
import state as state_mod  # noqa: E402
import sysinfo  # noqa: E402
from sysinfo import Refused  # noqa: E402


def _out(run, argv):
    r = run(argv, capture_output=True)
    return r.stdout if r.returncode == 0 else b""


def version_check(out=print):
    """Smoke check for the bundled runtime: prints the release version, touches nothing."""
    vf = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VERSION")
    try:
        with open(vf, encoding="utf-8") as f:
            ver = f.read().strip()
    except OSError:
        ver = "unknown"
    out("obinstall %s python %s" % (ver, sys.version.split()[0]))
    return 0


def main(argv, run=subprocess.run, ask=input, out=print, hooks=None):
    if "--version-check" in argv:
        return version_check(out)
    ap = argparse.ArgumentParser(prog="obinstall")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--vgid")
    ap.add_argument("--state", default="obinstall-state.json")
    ap.add_argument("--device", required=True, help="device descriptor (devices/<soc>/<board>.toml)")
    ap.add_argument("--backup-ack", action="store_true")
    a = ap.parse_args(argv)
    hooks = hooks or {}
    try:
        device = sysinfo.load_device(a.device)
        si = sysinfo.collect(run)
        disk_raw = _out(run, ["diskutil", "list", "-plist"])
        apfs_raw = _out(run, ["diskutil", "apfs", "list", "-plist"])
        conts = diskutil.parse_containers(apfs_raw)
        texts = {}
        for g in osenum.groups(conts, {}):
            texts[g.vgid] = _out(run, ["bputil", "-d", "-v", g.vgid]).decode("utf-8", "replace")
        grps = osenum.groups(conts, texts)
        ack = a.backup_ack or a.dry_run
        choice = {"backup_ack": ack, "vgid": a.vgid}
        pl = planner.plan(si, disk_raw, apfs_raw, grps, choice, device, state_mod.load(a.state))
    except Refused as e:
        out("REFUSED: %s" % e)
        return 2
    for w in pl.warnings:
        out("warning: %s" % w)
    for ac in pl.actions:
        out("stage %d%s: %s" % (ac.stage, " (writes)" if ac.writes else "", " ".join(ac.cmd)))
    if pl.manual_step2:
        out("step 2 is manual in 1TR for this group")
    if a.dry_run:
        return 0
    if not a.backup_ack:
        out("REFUSED: pass --backup-ack after a verified backup")
        return 2
    if ask('Type "install" to continue: ').strip() != "install":
        out("not confirmed, nothing changed")
        return 1
    resolve = hooks.get("resolve")
    for ac in pl.actions:
        if ac.stage == 1 and not ac.cmd[0].startswith("ob:") and any("{" in c for c in ac.cmd) and resolve is None:
            out("REFUSED: device placeholders cannot be resolved in this build, nothing changed")
            return 3
    for ac in pl.actions:
        if ac.stage != 1:
            continue
        if resolve is not None:
            ac = resolve(ac)
        if ac.cmd[0].startswith("ob:"):
            h = hooks.get(ac.cmd[0])
            if h is None:
                out("REFUSED: step %s is not available in this build" % ac.cmd[0])
                return 3
            h(ac)
        else:
            r = run(list(ac.cmd))
            if r.returncode != 0:
                out("FAILED: %s" % " ".join(ac.cmd))
                return 4
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
