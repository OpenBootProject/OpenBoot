# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Preflight (Task 4.3): everything that can stop an install before anything is asked or written. Reads only.

run(si, device, facts, groups, ...) -> Preflight(ok, refusals, warnings). Refusal names:
  model, macos-too-old, sfr-too-old, not-admin-console, on-battery, no-4096-lba, no-space, existing-openboot-<vgid>,
  pending-macos-update, no-raw-read (Terminal needs Full Disk Access; the path is printed).
  adopt-source-unreadable, adopt-mode0 (`opts["adopt"]` = the VGID of the install to adopt; `facts["adopt"]` = {"slot": dict|None, "error": str}).
`opts["dry_run"]` turns not-admin-console into the warning "would refuse" so the read-only rehearsal runs over ssh.
Warnings: filevault-on, tm-local-snapshots, low-free-after-install, other-install-present.
`opts["read_only"]` (the `check` subcommand: it only reads the installed slots) keeps the refusals that make a read wrong or
impossible (model, macos-too-old, sfr-too-old, no-4096-lba, no-raw-read) and turns every other one into a warning: nobody needs to sit
at the console, a pending update or an existing install does not matter, and the free space is not asked for.
`facts` is a dict the caller collects with injected commands (see collect_facts):
  invoker, console_is_admin, block_size, raw_gpt (a gptread.Gpt, or None when the raw read was refused),
  tm_snapshots (bool), pending_update (True / False / None = could not be determined).
"""
import re
import subprocess
from dataclasses import dataclass, field
from typing import List

import sysinfo

FDA_HINT = ("System Settings > Privacy & Security > Full Disk Access: enable Terminal, then run the installer again")
MIN_MACOS = "26.0"  # equals `min_macos` in tools/obinstall/python.lock (a test keeps them equal); the descriptor may not carry one


READ_ONLY_REFUSALS = ("model", "macos-too-old", "sfr-too-old", "no-4096-lba", "no-raw-read")
LOGIN_HINT = ("log in to the Mac at its own screen (the login window or an ssh session alone is not enough: the console user is "
              "'%s') with an administrator account and run the installer from that account's Terminal")
NO_FIT_HINT = ("; the free gaps of this disk cannot hold the Windows area. `--stub-only` plans the stub container and the ESP "
               "only; making room for the Windows area needs the macOS container resized, which this build does not do (G4c2)")


class NoSpace(Exception):
    """Raised by planner_check when the free space does not hold the install."""


@dataclass
class Preflight:
    refusals: List[str] = field(default_factory=list)
    warnings: List[str] = field(default_factory=list)
    messages: dict = field(default_factory=dict)

    @property
    def ok(self):
        return not self.refusals


SWUPDATE = ["softwareupdate", "-l", "--no-scan"]
SWUPDATE_TIMEOUT = 30


def parse_pending_update(text):
    """`softwareupdate -l --no-scan` (cached catalog, no network, changes nothing; macOS 27.3): True when a macOS update is listed
    (`* Label: macOS ...`), False when it says nothing is available or lists only other software (Command Line Tools), None when
    the text is neither (unknown, never a pass)."""
    labels = [l.split(":", 1)[1].strip() for l in text.splitlines() if l.startswith("* Label:")]
    if any(x.lower().startswith("macos") for x in labels):
        return True
    if labels or "No new software available" in text:
        return False
    return None


def probe_pending_update(run):
    try:
        r = run(SWUPDATE, capture_output=True, stdin=subprocess.DEVNULL, timeout=SWUPDATE_TIMEOUT)
    except (subprocess.TimeoutExpired, OSError):
        return None
    if r.returncode != 0 or not isinstance(r.stdout, (bytes, bytearray)):
        return None
    return parse_pending_update(r.stdout.decode("utf-8", "replace"))


def staged_not_applied(preboot, vgid, running_build, nsih):
    """True when the update `softwareupdate -l --no-scan` lists is only downloaded (staged), not applied; False when it is applied
    or its state cannot be read (then the refusal stays).

    `softwareupdate -l --no-scan` lists a downloaded Beta/update that is still sitting in Preboot/staging, so the listing alone
    cannot tell "staged" from "pending install". The same rule as local_source.check_consistency decides: an update is applied
    (pending reboot/install) when the active restore/ tree is not the running build or boot/active is not the policy's nsih.
    A staged update leaves both untouched, so the stub can be built from the active tree and the staged one stays staged.
    An unknown nsih is never a pass (the nsih check is what shows a prepared boot)."""
    if not (preboot and vgid and running_build and nsih):
        return False
    import local_source
    try:
        local_source.check_consistency(preboot, vgid, running_build, nsih=nsih)
    except (local_source.LocalSourceError, OSError):
        return False
    return True


def settle_pending(facts, staged_only):
    """A listed macOS update that is only staged is not pending: facts['pending_update'] becomes False and 'staged_update' True.
    staged_only() -> bool (staged_not_applied with the running group's data); it is asked only when the listing says True."""
    if facts.get("pending_update") is True and staged_only():
        facts["pending_update"] = False
        facts["staged_update"] = True
    return facts


def vkey(v):
    return tuple(int(x) for x in re.findall(r"\d+", v or "")) or (0,)


def collect_facts(run, disk="disk0", read_gpt=None, env=None):
    """Read-only commands through the runner. A missing answer becomes a refusal in run(), never a pass."""
    import plistlib

    def out(argv):
        r = run(argv, capture_output=True)
        return r.stdout if r.returncode == 0 else None
    f = {}
    me = out(["id", "-un"])
    me = me.decode().strip() if me else ""
    f["invoker"] = (env or {}).get("SUDO_USER") or me if me == "root" else me  # the person behind sudo, else the user
    info = out(["diskutil", "info", "-plist", disk])
    try:
        f["block_size"] = plistlib.loads(info).get("DeviceBlockSize") if info else None
    except Exception:
        f["block_size"] = None
    snaps = out(["tmutil", "listlocalsnapshots", "/"])
    f["tm_snapshots"] = bool(snaps and any(l.startswith(b"com.apple.TimeMachine") for l in snaps.splitlines()))
    f["pending_update"] = probe_pending_update(run)  # None = unknown (warning in run()), never a pass
    f["raw_gpt"] = None
    if read_gpt is not None:
        try:
            f["raw_gpt"] = read_gpt()
        except Exception as e:
            f["raw_gpt_error"] = str(e)
    return f


def admin_of(run, user):
    r = run(["id", "-Gn", user], capture_output=True)
    return r.returncode == 0 and b"admin" in r.stdout.split()


def run(si, device, facts, groups, opts=None, planner_check=None):
    """planner_check(gpt) -> None or raises when the space for the new install is not there (partition.plan)."""
    opts = opts or {}
    p = Preflight()

    def refuse(name, msg):
        if opts.get("dry_run") and name == "not-admin-console":
            p.warnings.append("would refuse (%s): %s (--dry-run goes on; a real install refuses here)" % (name, msg))
            return
        if opts.get("read_only") and name not in READ_ONLY_REFUSALS:
            p.warnings.append("%s: %s (not needed to read; ignored for check)" % (name, msg))
            return
        p.refusals.append(name)
        p.messages[name] = msg
    try:
        sysinfo.check_device(si, device)
    except sysinfo.Refused as e:
        refuse("model", str(e))
    inst = device.get("installer", {})
    min_macos = inst.get("min_macos", MIN_MACOS)
    if vkey(si.macos) < vkey(min_macos):
        refuse("macos-too-old", "macOS %s is older than the required %s" % (si.macos, min_macos))
    if inst.get("min_sfr") and vkey(si.sfr or si.macos) < vkey(inst["min_sfr"]):
        refuse("sfr-too-old", "system firmware release %s is older than the required %s" % (si.sfr or si.macos, inst["min_sfr"]))
    # console user "root" (nobody logged in: login window, or ssh after a cold boot with FileVault) is never an admin session
    lab = opts.get("lab_console_user")
    if lab:
        # LAB OVERRIDE (--lab-console-user NAME, owner-run sessions over ssh as root, where the console user is root or nobody).
        # Safest minimal form: NAME must be a named local administrator (main checked `id -Gn NAME` and made it si.console_user,
        # the account the stub records as its admin and bless uses), never root/nobody, and the invoker must be that user or plain
        # root over ssh. The installer's commands keep running as the invoker, unchanged; nothing is elevated or impersonated.
        if lab in ("", "root", "nobody") or not facts.get("console_is_admin") or si.console_user != lab \
                or facts.get("invoker") not in (lab, "root"):
            refuse("not-admin-console", "--lab-console-user %s needs an existing administrator account other than root, run by that "
                   "user or by root" % lab)
        else:
            p.warnings.append("lab-console-user: the administrator account %s stands in for the console user (no one is logged in at "
                              "the screen); a normal install never takes this path" % lab)
    elif not facts.get("console_is_admin") or si.console_user in ("", "root", "nobody") or facts.get("invoker") != si.console_user:
        refuse("not-admin-console", "run this from an administrator account: " + LOGIN_HINT % (si.console_user or "nobody"))
    if not si.on_ac:
        refuse("on-battery", "connect the power adapter")
    if facts.get("block_size") != 4096:
        refuse("no-4096-lba", "the internal disk does not report 4096-byte blocks (%r)" % facts.get("block_size"))
    adopt_ok = True
    if opts.get("adopt"):
        ad = facts.get("adopt") or {}
        slot = ad.get("slot")
        if slot is None:
            adopt_ok = False
            refuse("adopt-source-unreadable", "the installed object of group %s cannot be read, so its window cannot be adopted (%s)"
                   % (opts["adopt"], ad.get("error") or "no detail"))
        elif slot.get("empty") or not slot.get("mode"):
            adopt_ok = False
            refuse("adopt-mode0", "the slot of group %s is mode 0 (no window): nothing to adopt" % opts["adopt"])
    gpt = facts.get("raw_gpt")
    if gpt is None:
        refuse("no-raw-read", "the raw disk read was refused (%s); %s" % (facts.get("raw_gpt_error", "no detail"), FDA_HINT))
    elif planner_check is not None and adopt_ok and not opts.get("vgid") and not opts.get("read_only"):
        try:
            planner_check(gpt)
        except NoSpace as e:
            refuse("no-space", str(e))
        except Exception as e:
            refuse("no-prediction", "cannot read the existing installs to plan around them: %s" % e)
    for g in ([] if opts.get("vgid") or opts.get("read_only") else groups):
        if g.coih and not g.legacy and g.vgid.upper() != str(opts.get("adopt") or "").upper():
            refuse("existing-openboot-%s" % g.vgid, "an OpenBoot install already exists (group %s); `obinstall update --vgid` updates it" % g.vgid)
    if facts.get("pending_update"):
        refuse("pending-macos-update", "a macOS update is pending; finish or cancel it first")
    elif facts.get("pending_update") is None:
        p.warnings.append("could not check for a pending macOS update")
    if facts.get("staged_update"):
        p.warnings.append("staged-macos-update: a downloaded macOS update is staged, not applied; it stays staged and is not touched")
    if si.filevault:
        p.warnings.append("filevault-on: the recovery steps need the console user's password")
    if facts.get("tm_snapshots"):
        p.warnings.append("tm-local-snapshots: Time Machine local snapshots exist; they are not touched")
    if any(g.coih for g in groups):
        p.warnings.append("other-install-present: no ob-* NVRAM variable will be changed")
    return p
