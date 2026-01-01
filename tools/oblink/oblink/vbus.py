# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""VBUS control through uhubctl (a software replug of the M5's USB port). Clear error when it is not installed."""
import shutil
import subprocess


class VbusError(Exception):
    pass


def vbus(action="cycle", location=None, port=None, delay=2, runner=subprocess.run, which=shutil.which):
    exe = which("uhubctl")
    if not exe:
        raise VbusError("uhubctl is not installed (Pi: apt install uhubctl; macOS: brew install uhubctl) or not in PATH")
    if action not in ("cycle", "on", "off"):
        raise VbusError("action must be cycle|on|off")
    if not location or not port:
        raise VbusError("vbus needs the hub location and port: start oblinkd with --vbus-location 1-1 --vbus-port 2 (see `uhubctl` listing)")
    cmd = [exe, "-l", str(location), "-p", str(port), "-a", action, "-d", str(delay)]
    p = runner(cmd, capture_output=True, text=True, timeout=60)
    if p.returncode != 0:
        raise VbusError("uhubctl failed (%d): %s" % (p.returncode, (p.stdout + p.stderr).strip()[-300:]))
    return {"cmd": cmd, "out": (p.stdout + p.stderr).strip()[-500:]}
