# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""hwrun_events: the waits of the target machine hardware-run tooling that end on an event, with a ceiling that is only a failure bound.

Pure helpers, no hardware: every clock, sleep, socket and subprocess is a parameter, so the tests run them in virtual time.

  tcp_probe       one TCP connect (and the SSH banner) to a host: the "ssh accepts" event of the internal Windows on targethost
  ssh_endpoint    the (host, port) an ssh destination name resolves to by the ssh config (`ssh -G`, nothing is connected to)
  wait_for_event  poll a probe every `every` seconds until it reports the event; the ceiling is the failure, and its reason says what was seen last
  silence_note    what the console and the monitor last said, for the reason of a wait that reached its ceiling
"""
import os
import re
import socket
import subprocess
import time


def load_site_config(path=None):
    """Read KEY=VALUE lines of the site config (HWRUN_CONFIG, else ~/.config/openboot/hwrun.env, see docs/hwrun-config.md) into os.environ; a variable that is already set wins."""
    path = path or os.environ.get("HWRUN_CONFIG") or os.path.expanduser("~/.config/openboot/hwrun.env")
    try:
        lines = open(path).read().splitlines()
    except OSError:
        return
    for ln in lines:
        ln = ln.strip()
        if ln and not ln.startswith("#") and "=" in ln:
            k, v = ln.split("=", 1)
            os.environ.setdefault(k.strip(), v.strip().strip("\"'"))


load_site_config()
M5WIN_HOST = os.environ.get("OB_M5WIN_HOST", "192.0.2.1")   # the internal Windows (OpenSSH, fixed address): set OB_M5WIN_HOST
SSH_PORT = 22


class WaitTimeout(Exception):
    """A wait that reached its ceiling: `reason` says what was awaited, for how long, and the last thing seen."""
    def __init__(self, reason):
        Exception.__init__(self, reason)
        self.reason = reason


def tcp_probe(host, port=SSH_PORT, timeout=1.0, banner=True, connect=socket.create_connection):
    """(ok, detail) of one connect to host:port within `timeout` s. With `banner`, the server must also say `SSH-` (sshd prints its banner as soon as the connection is accepted; a listener that accepts
    and says nothing is not ready). `detail` is the banner line, or the error."""
    try:
        s = connect((host, port), timeout)
    except OSError as e:
        return False, "%s: %s" % (type(e).__name__, e)
    try:
        if not banner:
            return True, "accepted"
        s.settimeout(timeout)
        try:
            data = s.recv(64)
        except OSError as e:
            return False, "accepted, no banner: %s: %s" % (type(e).__name__, e)
        line = data.decode("ascii", "replace").strip().splitlines()[0] if data.strip() else ""
        return (True, line) if line.startswith("SSH-") else (False, "accepted, banner %r is not SSH" % line[:40])
    finally:
        try:
            s.close()
        except OSError:
            pass


def ssh_endpoint(dest, run=subprocess.run):
    """(host, port) that the ssh destination `dest` (an alias of ~/.ssh/config, a name, an address, user@host) means: `ssh -G` prints the resolved configuration without connecting. A destination ssh
    cannot say anything about is returned as it is, port 22."""
    name = dest.rsplit("@", 1)[-1]
    try:
        out = run(["ssh", "-G", dest], capture_output=True, text=True, timeout=5).stdout
    except (OSError, subprocess.TimeoutExpired):
        return name, SSH_PORT
    host = re.search(r"^hostname (\S+)$", out, re.M)
    port = re.search(r"^port (\d+)$", out, re.M)
    return (host.group(1) if host else name), (int(port.group(1)) if port else SSH_PORT)


def wait_for_event(probe, ceiling, what, every=1.0, clock=time.monotonic, nap=time.sleep):
    """Call probe() -> (done, note) now and then every `every` s until done; returns (seconds waited, tries, note of the last probe). At `ceiling` seconds raises WaitTimeout naming `what`, the tries and
    the last note. The sleep is the poll period of a source that has no way to push an event (a TCP port, ioreg); it never outlasts the ceiling."""
    t0 = clock()
    tries = 0
    while True:
        done, note = probe()
        tries += 1
        waited = clock() - t0
        if done:
            return waited, tries, note
        if waited >= ceiling:
            raise WaitTimeout("%s not reached within %d s (ceiling): %d tries, last: %s" % (what, ceiling, tries, note))
        nap(max(0.0, min(every, ceiling - waited)))


def silence_note(now, last_console_t, last_console_line, console_lines, last_event, last_mon_ok_t):
    """The end of a reason for a wait that reached its ceiling: how long the console has been silent and what it said last, the last event, the last monitor reply. All times are the run's seconds; a
    value that is None was never seen."""
    parts = []
    if last_console_t is None:
        parts.append("the console never spoke")
    else:
        parts.append("console: %d lines, last %.0f s ago%s" % (console_lines, now - last_console_t, (" (%r)" % last_console_line[:100]) if last_console_line else ""))
    if last_event:
        parts.append("last event %s at +%.1f s" % (last_event[0], last_event[1]))
    parts.append("last monitor reply %s" % ("%.0f s ago" % (now - last_mon_ok_t) if last_mon_ok_t is not None else "never"))
    return "; " + "; ".join(parts)
