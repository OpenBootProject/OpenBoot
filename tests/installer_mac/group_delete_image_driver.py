#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Deletes an encrypted, LOCKED Data+System APFS volume group inside a DISK IMAGE, three ways (raw `deleteVolumeGroup`, raw
`deleteVolume` System then Data, and the installer's own remove_legacy._delete), and records what happens: the exit codes, whether
the locked volumes are accepted, whether the group's Preboot and Recovery directories are cleaned, and that the partition table, the
container and a neighbouring volume stay as they were. This is IMAGE evidence only: an image's volumes are not keyed by the Secure
Enclave like the internal SSD's. Every write is checked first to target the image (imgtools.Guard, a group id is resolved to its
volumes and every one must be in the image's container). No sudo, no NVRAM, never a reboot. Python 3.9 compatible.
Usage: group_delete_image_driver.py <repo-root>"""
import hashlib
import os
import subprocess
import sys

ROOT = sys.argv[1]
os.environ["OB_TEST_IMAGE"] = "1"
for sub in ("tools/obinstall/src", "tools/slot"):
    sys.path.insert(0, os.path.join(ROOT, sub))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from imgtools import Guard, apfs_containers, group_volumes, image, info  # noqa: E402
import remove_legacy as rl  # noqa: E402
import stub  # noqa: E402

FAILS = []
PASS = "synthetic-image-pass"
DECOY = "9D0C0DEC-0000-4000-8000-00000000AAAA"  # a Preboot directory of no volume of the group: it must survive
FACTS = []


def check(cond, msg):
    print(("ok   " if cond else "FAIL ") + msg)
    if not cond:
        FAILS.append(msg)


def fact(text):
    FACTS.append(text)
    print("FACT " + text)


def gpt_md5(disk):
    nsze = int(info(disk)["TotalSize"]) // 512
    h = subprocess.run(["dd", "if=/dev/r" + disk, "bs=512", "count=34"], capture_output=True).stdout
    t = subprocess.run(["dd", "if=/dev/r" + disk, "bs=512", "skip=%d" % (nsze - 33), "count=33"], capture_output=True).stdout
    return hashlib.md5(h).hexdigest(), hashlib.md5(t).hexdigest()


def container_of(disk):
    for c in apfs_containers():
        for st in c.get("PhysicalStores", []):
            if info(st["DeviceIdentifier"]).get("ParentWholeDisk") == disk:
                return c["ContainerReference"]
    raise AssertionError("no APFS container on %s" % disk)


def put(path, data=b"synthetic\n"):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)


class World:
    """One image: a container with `Base` (a stand-in for the neighbouring macOS), a Preboot and a Recovery volume that hold the legacy
    group's directories, and the legacy group: an encrypted Data volume and a System volume, both locked."""

    def __init__(self, disk, guard):
        self.disk, self.guard = disk, guard
        self.cont = container_of(disk)
        self.ops = stub.MacOps(guard, fsctl=lambda p, v: None)
        self.base_mp = self.volume_path("Base")
        put(os.path.join(self.base_mp, "keep.txt"), b"the neighbour must not change\n")
        self.base_md5 = hashlib.md5(open(os.path.join(self.base_mp, "keep.txt"), "rb").read()).hexdigest()
        # Data: encrypted at creation, then the Data role (a role volume cannot be created or encrypted directly: diskutil -69624/-69596)
        guard(["diskutil", "apfs", "addVolume", self.cont, "apfs", "ldata", "-passphrase", PASS], capture_output=True)
        self.data = self.find("ldata")
        guard(["diskutil", "apfs", "changeVolumeRole", self.data, "D"], capture_output=True)
        r = guard(["diskutil", "apfs", "addVolume", self.cont, "apfs", "lsys", "-role", "S", "-groupWith", self.data], capture_output=True)
        assert r.returncode == 0, r.stdout
        self.system = self.find("lsys")
        self.vgid = str(info(self.data).get("APFSVolumeGroupID", "")).upper()
        assert self.vgid and str(info(self.system).get("APFSVolumeGroupID", "")).upper() == self.vgid, "group not formed"
        pre = self.ops.add_volume(self.cont, "Preboot", "B")
        rec = self.ops.add_volume(self.cont, "Recovery", "R")
        self.dirs = {}
        for nm, vol in (("Preboot", pre), ("Recovery", rec)):
            put(os.path.join(vol.path, self.vgid, "boot", "marker"))
            put(os.path.join(vol.path, DECOY, "boot", "marker"))
            self.dirs[nm] = vol.path
        for dev in (self.system, self.data):
            r = guard(["diskutil", "apfs", "lockVolume", dev], capture_output=True)
            assert r.returncode == 0, r.stdout
        self.uuids = {role: str(info(dev).get("VolumeUUID", "")).upper() for role, dev in (("System", self.system), ("Data", self.data))}
        self.gpt = gpt_md5(disk)

    def volume_path(self, name):
        return self.ops.volume(self.find(name)).path

    def find(self, name):
        for c in apfs_containers():
            if c["ContainerReference"] == self.cont:
                for v in c["Volumes"]:
                    if v.get("Name") == name:
                        return v["DeviceIdentifier"]
        raise AssertionError("no volume %s" % name)

    def locked(self):
        return {role: bool(info(u).get("Locked")) for role, u in self.uuids.items() if info(u)}

    def group_left(self):
        return sorted(d for d, _ in group_volumes(self.vgid))

    def leftovers(self):
        return {nm: [d for d in sorted(os.listdir(p)) if d in (self.vgid, DECOY)] for nm, p in self.dirs.items()}

    def after_checks(self, label, gone):
        check(self.gpt == gpt_md5(self.disk), "%s: the raw partition table (GPT head and tail) is byte-identical" % label)
        check(bool(apfs_containers()) and self.cont in [c["ContainerReference"] for c in apfs_containers()], "%s: the container stays" % label)
        check(hashlib.md5(open(os.path.join(self.volume_path("Base"), "keep.txt"), "rb").read()).hexdigest() == self.base_md5,
              "%s: the neighbouring volume is unchanged" % label)
        if gone:
            check(self.group_left() == [], "%s: no volume has the group id any more" % label)
        else:
            check(len(self.group_left()) == 2, "%s: both volumes of the group are still there (a clean stop)" % label)
        check(all(DECOY in v for v in self.leftovers().values()), "%s: the other directory in Preboot and Recovery is untouched" % label)


def scenario_raw_group():
    print("== A: locked group, raw `diskutil apfs deleteVolumeGroup <VGID>`")
    with image(["APFS", "Base", "R"], size="8g") as (disk, w):
        guard = Guard(disk)
        wd = World(disk, guard)
        check(wd.locked() == {"System": True, "Data": True}, "A: both volumes are locked (FileVault: Yes (Locked)): %s" % wd.locked())
        r = guard(["diskutil", "apfs", "deleteVolumeGroup", wd.vgid], capture_output=True)
        text = (r.stdout + r.stderr).decode("utf-8", "replace")
        fact("image: deleteVolumeGroup on a locked, encrypted Data+System group: rc %d, %s" % (
            r.returncode, "volumes deleted without unlocking" if r.returncode == 0 else "refused: " + text.strip().splitlines()[-1][:160]))
        gone = r.returncode == 0
        wd.after_checks("A", gone)
        left = wd.leftovers()
        fact("image: after deleteVolumeGroup the group's Preboot directory is %s, its Recovery directory is %s"
             % ("removed" if wd.vgid not in left["Preboot"] else "still there", "removed" if wd.vgid not in left["Recovery"] else "still there"))
        for line in ("Erasing any xART session", "Removing any Preboot and Recovery Directories", "Removing directory on Preboot Volume for Container"):
            if line in text:
                fact("image: deleteVolumeGroup prints '%s'" % line)
        return gone, left


def scenario_raw_volumes():
    print("== B: locked group, raw `deleteVolume` of the System volume, then the Data volume (the fallback)")
    with image(["APFS", "Base", "R"], size="8g") as (disk, w):
        guard = Guard(disk)
        wd = World(disk, guard)
        rcs = []
        for role in ("System", "Data"):
            dev = wd.find({"System": "lsys", "Data": "ldata"}[role])
            r = guard(["diskutil", "apfs", "deleteVolume", dev], capture_output=True)
            rcs.append(r.returncode)
            if r.returncode != 0:
                fact("image: deleteVolume of the locked %s volume refused: %s" % (role, (r.stdout + r.stderr).decode().strip().splitlines()[-1][:160]))
                break
        fact("image: deleteVolume System then Data on locked volumes: rc %s" % rcs)
        wd.after_checks("B", wd.group_left() == [])
        left = wd.leftovers()
        fact("image: after deleteVolume the group's Preboot directory is %s, its Recovery directory is %s"
             % ("removed" if wd.vgid not in left["Preboot"] else "still there", "removed" if wd.vgid not in left["Recovery"] else "still there"))


def scenario_installer_path(raw_gone):
    print("== C: the installer's own remove_legacy._delete on a locked group (no --unlock)")
    with image(["APFS", "Base", "R"], size="8g") as (disk, w):
        guard = Guard(disk)
        wd = World(disk, guard)
        rows = rl._volume_rows(guard, wd.vgid, {"system": wd.system, "data": wd.data})
        check([r["locked"] for r in rows] == [True, True], "C: the installer sees both volumes as locked: %s" % [(r["role"], r["locked"]) for r in rows])
        out = []
        rc = rl._delete(guard, out.append, rows, wd.vgid, disk, False, guard)
        for o in out:
            print("   |", o)
        fact("image: remove_legacy._delete on the locked group returned %d (%s)" % (rc, {0: "deleted", 3: "clean stop, group stays", 4: "failed"}.get(rc, "?")))
        check(rc == (0 if raw_gone else 3), "C: same outcome as the raw command (raw %s)" % ("deleted" if raw_gone else "refused"))
        if rc == 3:
            check(any("refuses to delete the locked volumes" in o for o in out), "C: the clean stop says why and that the group stays")
        wd.after_checks("C", rc == 0)
        check([a for a in guard.writes if a[:3] in (["diskutil", "apfs", "deleteContainer"],) or a[:2] == ["diskutil", "eraseVolume"]] == [],
              "C: no deleteContainer or eraseVolume was run")


raw_gone, _ = scenario_raw_group()
scenario_raw_volumes()
scenario_installer_path(raw_gone)
print("RESULT: %s" % ("PASS" if not FAILS else "FAIL (%d)" % len(FAILS)))
sys.exit(1 if FAILS else 0)
