# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Hand-off to the 1TR step 2 (Task 4.12): `bless` the stub, check the boot volume, tell the user how to start 1TR, shut down.

Choreography on the stub's System volume (the Asahi order): SystemVersion.plist present for `bless` (prepare_for_bless), the bless,
the boot-volume check, the typed Enter, then SystemVersion.plist -> SystemVersion-disabled.plist with the .IAPhysicalMedia marker
enabled (prepare_for_step2), and only then the shutdown. recoveryOS then offers the volume as install media and opens the marker's
AppName. Any refusal before the Enter leaves SystemVersion.plist in place.

The admin password is typed on /dev/tty by the user (D5): never read from a file or the environment, never stored, never
printed, passed to `bless --stdinpass` on stdin only. Nothing is shut down before a typed Enter and a verified boot volume.
Legacy installs print the carrier procedure and run nothing.

The `bless --getBoot` and `nvram -p` boot-volume shapes were measured read-only on macOS 27.3; `bless --setBoot` is not proven on hardware.
[SECURITY-CRITICAL: password handling, shutdown only after a verified boot volume. Opus review.]
"""
import argparse
import os
import plistlib
import re
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import accept  # noqa: E402
import bootvol  # noqa: E402
import diskutil  # noqa: E402
import vgroups  # noqa: E402
import state as state_mod  # noqa: E402
import stub as stub_mod  # noqa: E402

DEV_RE = re.compile(r"^disk\d+s\d+$")
UUID_RE = re.compile(r"^[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}$")
USER_RE = re.compile(r"^[A-Za-z0-9_][A-Za-z0-9._ -]{0,62}$")
RESUME_FROM = "ready_for_handoff"
DONE = "handoff_done"

LEGACY_TEXT = """The legacy volume group is updated from the carrier kit, not from here:
  1. Start 1TR from the macOS group (hold the power button, choose Options).
  2. Open Terminal and run: sh <carrier>/obinstall/install.sh
  3. Reboot when it says POST-CHECK OK. Rollback: sh <carrier>/obinstall/rollback.sh
Nothing was changed by this command."""

POWER_TEXT = """The Mac will shut down. Then:
  1. Press and hold the power button until "Loading startup options" appears.
  2. Choose "OpenBoot" (the stub), then Options and enter the admin password if asked.
  3. In recovery, "Finish Installation" should open by itself; if it does not, open Terminal and run
     sh "/Volumes/<stub volume>/Finish Installation.app/Contents/Resources/step2.sh"."""

NET_TEXT = "Note: this step may need a network connection in recovery (Wi-Fi in the recoveryOS menu bar) to personalise the stub."


class Refused(Exception):
    pass


def tty_password(prompt):
    """The only password source: the controlling terminal, echo off. Raises Refused without one."""
    import termios
    try:
        fd = os.open("/dev/tty", os.O_RDWR | os.O_NOCTTY)
    except OSError as e:
        raise Refused("no terminal to type the password on (%s)" % e)
    try:
        old = termios.tcgetattr(fd)
        new = list(old)
        new[3] = new[3] & ~termios.ECHO
        os.write(fd, prompt.encode())
        termios.tcsetattr(fd, termios.TCSADRAIN, new)
        try:
            buf = b""
            while True:
                c = os.read(fd, 1)
                if not c or c == b"\n":
                    break
                buf += c
        finally:
            termios.tcsetattr(fd, termios.TCSADRAIN, old)
            os.write(fd, b"\n")
        return buf.decode()
    finally:
        os.close(fd)


def _check_stub(stub):
    if not UUID_RE.match(stub.get("vgid", "")):
        raise Refused("stub volume group id is not a UUID")
    if not DEV_RE.match(stub.get("system_dev", "")):
        raise Refused("stub System volume device is not diskNsM")
    if not USER_RE.match(stub.get("admin", "")):
        raise Refused("bad admin user name")


def _plist(run, argv):
    r = run(list(argv), capture_output=True)
    if r.returncode != 0 or not r.stdout:
        return None
    try:
        return plistlib.loads(r.stdout)
    except (ValueError, plistlib.InvalidFileException):
        return None


def resolve_system_dev(run, vgid):
    """The device of the stub's System volume NOW: the volume with role System in volume group `vgid` (`diskutil apfs list -plist`).
    APFS synthesized diskN numbers change across reboots and when other storage attaches, so the name recorded by stage 1 is never
    used for bless. Exactly one such volume, else Refused."""
    r = run(["diskutil", "apfs", "list", "-plist"], capture_output=True)
    if r.returncode != 0 or not r.stdout:
        raise Refused("cannot read the APFS volumes (diskutil apfs list)")
    try:
        # `apfs list` has no group id on macOS 27.3: the group of each System/Data volume comes from `diskutil info` (vgroups)
        vg = vgroups.volume_groups(run, diskutil.parse_containers(r.stdout))
    except (vgroups.VGroupError, ValueError, KeyError, plistlib.InvalidFileException) as e:
        raise Refused("cannot establish the volume groups (%s); nothing was blessed" % e)
    found = list(vg.get(vgid.upper(), {}).get("systems", []))
    if len(found) != 1 or not DEV_RE.match(found[0]):
        raise Refused("%d System volumes found in the stub's volume group (exactly one expected); nothing was blessed" % len(found))
    return found[0]


def system_mount(run, dev):
    """Where the System volume `dev` is mounted (mounted first when it is not), else Refused."""
    for attempt in (0, 1):
        d = _plist(run, ["diskutil", "info", "-plist", dev])
        mp = str((d or {}).get("MountPoint") or "")
        if mp:
            return mp
        if attempt == 0:
            run(["diskutil", "mount", dev], capture_output=True)
    raise Refused("the stub System volume %s is not mounted and could not be mounted" % dev)


def _group_of(run, dev):
    d = _plist(run, ["diskutil", "info", "-plist", dev])
    return str(d.get("APFSVolumeGroupID") or "").upper() if d else ""


def _boot_ok(run, stub):
    """True when the device `bless --getBoot` names belongs to the stub's volume group (diskutil info: APFSVolumeGroupID), judged by
    group id and not by comparing device names. `bless --getBoot` reports the NVRAM default (this is what the hand-off wants to
    check: it is not the running group, which is /chosen apfs-preboot-uuid). When getBoot names nothing usable, the group id of the
    NVRAM `boot-volume` is the fallback, read from `nvram -p` (`nvram boot-volume` by name does not find it on macOS 27.3);
    a getBoot device of another group is never rescued by it."""
    vgid = stub["vgid"].upper()
    gb = run(["bless", "--getBoot"], capture_output=True)
    got = [w.replace("/dev/", "") for w in gb.stdout.decode("utf-8", "replace").split()] if gb.returncode == 0 else []
    got = [w for w in got if DEV_RE.match(w)]
    if got:
        return all(_group_of(run, w) == vgid for w in got)
    bv = bootvol.read_boot_volume(run)
    return bv is not None and bv.vgid == vgid


def adopt_accept_check(run, adopt, gpt_reader=None):
    """The hand-off guard of an adopt install: (True, "") only when the stored accept verifies against the adopt source's slot
    (the copy stage 1 saved) and the live table. Anything else is (False, reason); nothing is written."""
    try:
        slot = accept.read_slot(adopt["source_slot"])
    except (accept.Refused, OSError) as e:
        return False, "the adopt source slot copy cannot be read (%s)" % e
    if slot["install_id"].hex() != str(adopt.get("from_install_id", "")).lower():
        return False, "the adopt source slot copy is not the one stage 1 recorded"
    try:
        gpt = (gpt_reader or accept.read_gpt)(run)
    except accept.Refused as e:
        return False, str(e)
    return accept.verify_stored(run, slot, gpt)


def run_handoff(stub, run=subprocess.run, ask=input, password=tty_password, out=print, state_path=None, net_note=False,
                adopt_guard=None):
    """Returns 0 handed off (shutdown issued), 1 not confirmed, 2 refused, 3 bless failed, 4 boot volume wrong, 5 shutdown failed,
    6 the volume could not be prepared for step 2 (nothing shut down)."""
    if stub.get("legacy"):
        out(LEGACY_TEXT)
        return 0
    try:
        _check_stub(stub)
    except Refused as e:
        out("REFUSED: %s" % e)
        return 2
    ad = stub.get("adopt")
    if ad:  # F2: the legacy group is the rollback only with the accept stored; the hand-off refuses without a verified one
        ok, why = (adopt_guard or adopt_accept_check)(run, ad)
        if not ok:
            out("REFUSED (adopt-accept-missing): %s; nothing was blessed. Run `obinstall accept-apple --vgid %s` and try again"
                % (why, ad.get("from_vgid", "<adopt source>")))
            return 2
        out("accept for the adopt source: ok")
    out("Hand-off to the stub %s (admin %s)." % (stub["vgid"].upper(), stub["admin"]))
    try:
        typed = ask('Type "bless" to make the stub the boot volume: ').strip()
    except EOFError:
        typed = ""
    if typed != "bless":
        out("not confirmed, nothing changed")
        return 1
    try:
        stub_mod.prepare_for_bless(system_mount(run, resolve_system_dev(run, stub["vgid"])))   # bless must see an installed macOS
    except (Refused, stub_mod.StubError, OSError) as e:
        out("REFUSED: %s; nothing was blessed" % e)
        return 2
    blessed = False
    for attempt in range(1, 4):
        try:
            pw = password("Password for %s: " % stub["admin"])
        except Refused as e:
            out("REFUSED: %s" % e)
            return 2
        try:
            dev = resolve_system_dev(run, stub["vgid"])  # resolved immediately before the command, from the group id
        except Refused as e:
            out("REFUSED: %s" % e)
            return 2
        r = run(["bless", "--setBoot", "--device", "/dev/" + dev, "--user", stub["admin"], "--stdinpass"],
                input=(pw + "\n").encode(), capture_output=True)
        pw = None
        if r.returncode == 0:
            blessed = True
            break
        out("bless failed (attempt %d of 3); wrong password?" % attempt)
    if not blessed:
        out("STOPPED: bless did not succeed; the boot volume is unchanged.")
        return 3
    if not _boot_ok(run, stub):
        out("STOPPED: the boot volume is not the stub after bless. Not shutting down. Check `bless --getBoot` and `nvram -p`.")
        return 4
    out("boot volume is the stub.")
    out(POWER_TEXT)
    if net_note:
        out(NET_TEXT)
    try:
        ask("Press Enter to shut down now: ")
    except EOFError:
        out("no Enter: not shutting down")
        return 1
    try:
        sysdir = system_mount(run, resolve_system_dev(run, stub["vgid"]))
        try:
            stub_mod.prepare_for_step2(sysdir)
        except (stub_mod.StubError, OSError) as e:
            try:
                stub_mod.prepare_for_bless(sysdir)   # put SystemVersion.plist back
            except (stub_mod.StubError, OSError):
                pass
            raise Refused(str(e))
    except Refused as e:
        out("STOPPED: the stub could not be prepared for step 2 (%s). Not shutting down." % e)
        return 6
    if state_path:
        state_mod.update(state_path, **{DONE: True})
    r = run(["shutdown", "-h", "now"])
    return 0 if r.returncode == 0 else 5


def main(argv, run=subprocess.run, ask=input, password=tty_password, out=print):
    ap = argparse.ArgumentParser(prog="obinstall handoff")
    ap.add_argument("--state", default=None)
    ap.add_argument("--again", action="store_true", help="hand off again although the state says it was done")
    ap.add_argument("--network-note", action="store_true")
    a = ap.parse_args(argv)
    path = a.state or state_mod.default_path()
    try:
        st = state_mod.load(path)
    except state_mod.StateError as e:
        out("REFUSED: %s" % e)
        return 2
    if not st.get(RESUME_FROM) or not isinstance(st.get("stub"), dict):
        out("REFUSED: the state is not at ready-for-handoff (nothing to hand off)")
        return 2
    if st.get(DONE) and not a.again:
        out("REFUSED: the hand-off was already done; pass --again to repeat it")
        return 2
    return run_handoff(st["stub"], run, ask, password, out, path, a.network_note)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
