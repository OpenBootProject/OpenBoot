# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Uninstall (`remove`) and the evening rollback (`remove --stub-only`).

Every disk object is found from a unique GUID recorded at install time, resolved to a device name
immediately before each command (diskutil renumbers `diskNsM` after a deletion). Nothing is ever selected by
name pattern, label or size. The runner, the prompts and the prediction gate are injected.

The diskutil/bless/nvram command shapes below are NOT yet proven on hardware (host fakes only).
"""
import argparse
import os
import plistlib
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import diskutil  # noqa: E402
import state as state_mod  # noqa: E402

ISC_PREBOOT = "/System/Volumes/iSCPreboot"


class Stop(Exception):
    """Raised to stop before the next write; the message is shown to the user."""


def _plist(run, argv):
    r = run(list(argv), capture_output=True)
    if r.returncode != 0 or not r.stdout:
        raise Stop("cannot read: %s" % " ".join(argv))
    return plistlib.loads(r.stdout)


def read_entries(run, disk="disk0"):
    """Ordered list of {guid, dev, content, size} for the partitions of `disk`, keyed later by unique GUID."""
    raw = run(["diskutil", "list", "-plist"], capture_output=True).stdout
    disks = diskutil.parse_disks(raw)
    d = diskutil.internal_disk(disks, disk)
    out = []
    for p in d.parts:
        info = _plist(run, ["diskutil", "info", "-plist", p.device])
        guid = str(info.get("DiskUUID", "")).upper()
        if not guid:
            raise Stop("no unique GUID for %s" % p.device)
        out.append({"guid": guid, "dev": p.device, "content": p.content, "size": p.size})
    return out


def dev_of(entries, guid):
    for e in entries:
        if e["guid"] == guid.upper():
            return e["dev"]
    return None


def container_of_vgid(run, vgid):
    """(container ref, store device) of the APFS container holding volume group `vgid`, or None."""
    raw = run(["diskutil", "apfs", "list", "-plist"], capture_output=True).stdout
    for c in diskutil.parse_containers(raw):
        for v in c.volumes:
            if v.group.upper() == vgid.upper():
                return c.ref, c.store
    return None


def _fingerprint(entries, gone):
    """GUID -> (content, size) for every entry that is not one we deleted, plus the surviving order."""
    keep = [e for e in entries if e["guid"] not in gone]
    return {e["guid"]: (e["content"], e["size"]) for e in keep}, [e["guid"] for e in keep]


def _delete_guid(run, out, guid, what):
    """Resolve `guid` to a device now and free it. Returns False when a command failed."""
    dev = dev_of(read_entries(run), guid)
    if dev is None:
        out("%s: already gone" % what)
        return True
    r = run(["diskutil", "eraseVolume", "free", "free", dev])
    if r.returncode != 0:
        out("FAILED: free %s (%s)" % (what, dev))
        return False
    return True


def run_remove(run, ask, out, install, stub_only=False, legacy_vgid=None, other=None, predict=None):
    """install: the record written at install time (vgid, stub_store_guid, esp_guid, log_guid, windows_guids,
    nvram_set {name: previous value or None}). other: {"mount", "dev"} of the OS to bless (not --stub-only).
    predict: callable returning the prediction-gate verdict of the legacy group (--stub-only).
    Returns 0 ok, 2 refused, 3 stopped before a write, 4 command failed, 5 verification failed."""
    try:
        return _remove(run, ask, out, install, stub_only, legacy_vgid, other, predict)
    except Stop as e:
        out("STOPPED: %s" % e)
        return 3


def _remove(run, ask, out, install, stub_only, legacy_vgid, other, predict):
    vgid = str(install.get("vgid", "")).upper()
    store_guid = str(install.get("stub_store_guid", "")).upper()
    esp_guid = str(install.get("esp_guid", "")).upper()
    log_guid = str(install.get("log_guid", "")).upper()
    win = [str(g).upper() for g in install.get("windows_guids", [])]
    if not (vgid and store_guid and esp_guid):
        out("REFUSED: no install record (vgid, stub store GUID, ESP GUID); nothing is selected by name or size")
        return 2
    if install.get("legacy") or (legacy_vgid and vgid == legacy_vgid.upper()):
        out("REFUSED: the legacy group is not removed by this tool")
        return 2
    if stub_only and predict is None:
        out("REFUSED: --stub-only needs the prediction gate")
        return 2
    if not stub_only and not (other and other.get("mount") and other.get("dev")):
        out("REFUSED: name the OS to boot instead (bless target)")
        return 2

    before = read_entries(run)
    cont = container_of_vgid(run, vgid)
    if cont is None:
        raise Stop("no container holds volume group %s" % vgid)
    ref, store_dev = cont
    if dev_of(before, store_guid) != store_dev:
        raise Stop("the container of %s is not on the recorded partition; refusing" % vgid)
    if dev_of(before, esp_guid) is None:
        raise Stop("the recorded ESP partition is not on the disk")

    targets = [("stub container %s (%s)" % (ref, store_dev), store_guid),
               ("ESP %s" % dev_of(before, esp_guid), esp_guid)]
    if not stub_only and log_guid and dev_of(before, log_guid):
        targets.append(("log partition %s" % dev_of(before, log_guid), log_guid))
    present_win = [g for g in win if dev_of(before, g)]
    out("will remove:")
    for t, g in targets:
        out("  %s [%s]" % (t, g))
    if present_win and not stub_only:
        out("  Windows partitions only after a second confirmation: %s" % ", ".join(
            "%s [%s]" % (dev_of(before, g), g) for g in present_win))
    if ask('Type "remove" to continue: ').strip() != "remove":
        out("not confirmed, nothing changed")
        return 1
    do_win = False
    if present_win and not stub_only:
        do_win = ask('Type "remove-windows" to delete the Windows partitions too: ').strip() == "remove-windows"
        if not do_win:
            out("Windows partitions kept")

    if not stub_only:
        r = run(["bless", "--setBoot", "--mount", other["mount"]])
        if r.returncode != 0:
            raise Stop("bless failed; nothing was deleted")
        gb = run(["bless", "--getBoot"], capture_output=True)
        if gb.returncode != 0 or other["dev"] not in gb.stdout.decode("utf-8", "replace"):
            raise Stop("boot-volume is not the other OS after bless; nothing was deleted")
        for name, prev in sorted(install.get("nvram_set", {}).items()):
            argv = ["nvram", "-d", name] if prev is None else ["nvram", "%s=%s" % (name, prev)]
            if run(argv).returncode != 0:
                out("FAILED: restore %s" % name)
                return 4

    gone = {store_guid, esp_guid}
    # the container first (by the reference resolved from the VGID right now), then every partition by GUID
    cont = container_of_vgid(run, vgid)
    if cont is not None:
        if dev_of(read_entries(run), store_guid) != cont[1]:
            raise Stop("partition table changed under us; nothing more is deleted")
        if run(["diskutil", "apfs", "deleteContainer", cont[0]]).returncode != 0:
            out("FAILED: deleteContainer %s" % cont[0])
            return 4
    order = [("stub store", store_guid), ("ESP", esp_guid)]
    if not stub_only and log_guid:
        order.append(("log", log_guid))
        gone.add(log_guid)
    if do_win:
        for g in present_win:
            order.append(("Windows partition", g))
            gone.add(g)
    for what, g in order:
        if not _delete_guid(run, out, g, what):
            return 4

    if not stub_only:
        path = "%s/%s" % (ISC_PREBOOT, vgid)
        if run(["rm", "-r", path]).returncode != 0:
            out("NOTE: iSCPreboot cleanup of %s was blocked (SIP); do it from 1TR or with `bputil -z`" % vgid)

    after = read_entries(run)
    fp_b, ord_b = _fingerprint(before, gone)
    fp_a, ord_a = _fingerprint(after, gone)
    if fp_b != fp_a or any(e["guid"] in gone for e in after):
        out("VERIFY FAILED: the partition table differs from the expected remainder")
        return 5
    if ord_b != ord_a:
        out("note: table order of the remaining entries changed")
    if stub_only:
        verdict = predict()
        if verdict != "window":
            out("VERIFY FAILED: the legacy group predicts %r, not 'window'" % verdict)
            return 5
    out("removed; every remaining entry is unchanged")
    return 0


def main(argv, run=subprocess.run, ask=input, out=print, predict=None):
    ap = argparse.ArgumentParser(prog="obinstall remove")
    ap.add_argument("--state", default="obinstall-state.json")
    ap.add_argument("--stub-only", action="store_true")
    ap.add_argument("--legacy-vgid")
    ap.add_argument("--other-mount")
    ap.add_argument("--other-dev")
    a = ap.parse_args(argv)
    install = state_mod.load(a.state).get("install", {})
    other = {"mount": a.other_mount, "dev": a.other_dev} if a.other_mount and a.other_dev else None
    return run_remove(run, ask, out, install, a.stub_only, a.legacy_vgid, other, predict)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
