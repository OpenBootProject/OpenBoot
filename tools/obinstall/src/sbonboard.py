# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Secure Boot onboarding for a fresh install (Task 4.8, decision D7): print the sequence and say where a Windows is in it.

D7 default sequence: Windows Setup with Secure Boot off -> first boot -> turn test signing on -> install the code-integrity
policy (PKCS#7 v1) and the ceremony-signed driver package -> turn Secure Boot on and arm the latch -> turn test signing off.

`check` reads a small text file the user exports on the Windows side (see EXPORT_HELP): one `key=value` per line, keys
  secureboot  on|off      testsigning  on|off      cks_policy  present|absent
  obans       installed|absent      obans_loaded  yes|no      latch  armed|unarmed
and prints the phase and the next step. It reads nothing else and changes nothing.
[NOT VERIFIED END TO END: the sequence has not been run in the QEMU Setup VM yet (Task 4.8 Step 1) nor on hardware (G4c2).]
"""
import argparse
import sys

EXPORT_HELP = """On the Windows side, write these lines into one text file (ob-sbstate.txt):
  secureboot=on|off        Confirm-SecureBootUEFI (True = on)
  testsigning=on|off       bcdedit /enum {current}: testsigning Yes = on
  cks_policy=present|absent  the code-integrity policy file is in place
  obans=installed|absent     the signed driver package is installed
  obans_loaded=yes|no        the driver is running (not refused by code integrity)
  latch=armed|unarmed        the Secure Boot latch line the OpenBoot menu reports
"""

KEYS = {"secureboot": ("on", "off"), "testsigning": ("on", "off"), "cks_policy": ("present", "absent"),
        "obans": ("installed", "absent"), "obans_loaded": ("yes", "no"), "latch": ("armed", "unarmed")}

SEQUENCE = (
    "1. Install Windows with stock Setup while Secure Boot is off.",
    "2. First boot: turn test signing on (bcdedit /set testsigning on), reboot.",
    "3. Install the code-integrity policy (PKCS#7 v1) and the signed driver package; the drivers must load.",
    "4. Turn Secure Boot on and arm the latch; every internal Windows boot must then have Secure Boot on.",
    "5. Turn test signing off (bcdedit /set testsigning off), reboot; the drivers must still load.",
)


class StateError(Exception):
    pass


def parse_state(text):
    s = {}
    for ln in text.splitlines():
        ln = ln.strip()
        if not ln or ln.startswith("#"):
            continue
        k, sep, v = ln.partition("=")
        k, v = k.strip(), v.strip().lower()
        if not sep or k not in KEYS:
            raise StateError("unknown line %r" % ln)
        if v not in KEYS[k]:
            raise StateError("%s must be %s, not %r" % (k, "|".join(KEYS[k]), v))
        s[k] = v
    missing = [k for k in KEYS if k not in s]
    if missing:
        raise StateError("missing: %s" % ", ".join(missing))
    return s


def phase(s):
    """(phase name, message, ok). ok is False for a state that needs fixing before going on."""
    sb, ts = s["secureboot"] == "on", s["testsigning"] == "on"
    pol, pkg, loaded, latch = s["cks_policy"] == "present", s["obans"] == "installed", s["obans_loaded"] == "yes", s["latch"] == "armed"
    if latch and not sb:
        return "latch-without-secureboot", "the latch is armed but Secure Boot is off: this boot is not allowed; boot with Secure Boot on", False
    if sb and not pol and not pkg and not ts:
        return "sb-on-nothing-installed", "Secure Boot is on before the policy and package are installed: drivers cannot load. Turn Secure Boot off (step 4 comes after step 3)", False
    if sb and pkg and not loaded:
        return "drivers-refused", "Secure Boot is on and the driver package does not load: the policy or the package signature does not match; fix step 3", False
    if not sb and not pol and not pkg:
        return ("setup-done", "next: step 2 and 3 (turn test signing on, install the policy and the package)", True) if not ts else \
               ("testsigning-on", "next: step 3 (install the policy and the package)", True)
    if not sb and (pol != pkg):
        return "half-installed", "the policy and the package go in together: install the missing one (step 3)", False
    if not sb and pol and pkg:
        return ("ready-for-secureboot", "next: step 4 (turn Secure Boot on, arm the latch)", True) if loaded else \
               ("installed-not-loaded", "installed but the driver is not running yet: reboot, then check again (test signing must be on)", True)
    if sb and ts:
        return "secureboot-on-testsigning-on", "next: step 5 (turn test signing off)", True
    if sb and not ts and pol and pkg and loaded and latch:
        return "done", "done: Secure Boot on, test signing off, drivers loaded, latch armed", True
    if sb and not ts and pol and pkg and loaded and not latch:
        return "latch-not-armed", "Secure Boot is on and drivers load but the latch is not armed: arm it (step 4)", False
    return "unknown", "this combination is not part of the sequence; compare with the steps", False


def check(text):
    s = parse_state(text)
    name, msg, ok = phase(s)
    return name, msg, ok


def main(argv, out=print):
    ap = argparse.ArgumentParser(prog="sbonboard")
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("steps")
    c = sub.add_parser("check")
    c.add_argument("state", help="the exported key=value file")
    a = ap.parse_args(argv)
    if a.cmd == "steps":
        for ln in SEQUENCE:
            out(ln)
        out("")
        out(EXPORT_HELP.rstrip())
        return 0
    try:
        with open(a.state, encoding="utf-8") as f:
            name, msg, ok = check(f.read())
    except (OSError, StateError) as e:
        out("REFUSED: %s" % e)
        return 2
    out("phase: %s" % name)
    out(msg)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
