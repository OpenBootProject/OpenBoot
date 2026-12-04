# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Shared helpers of the disk-image drivers in this directory: hdiutil sparse images attached as virtual disks, and a runner that
lets reads through and refuses any write whose target is not on the test image. Python 3.9 compatible (stock macOS)."""
import contextlib
import os
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile

def sh(*a):
    r = subprocess.run(list(a), capture_output=True)
    return r.returncode, r.stdout, r.stderr


def info(tok):
    rc, o, _ = sh("diskutil", "info", "-plist", tok)
    return plistlib.loads(o) if rc == 0 and o else {}


def is_image_disk(whole):
    d = info(whole)
    return d.get("VirtualOrPhysical") == "Virtual" and d.get("BusProtocol") == "Disk Image"


def on_image(tok, disk):
    """True when `tok` (slice, container reference, disk, /dev/ or /dev/r form) belongs to the test image `disk`."""
    t = re.sub(r"^/dev/r?", "", str(tok))
    d = info(t)
    if not d:
        return False
    if is_image_disk(disk) is False:
        return False
    stores = d.get("APFSPhysicalStores") or []
    if not stores and d.get("ParentWholeDisk") and d["ParentWholeDisk"] != d.get("DeviceIdentifier"):
        stores = info(d["ParentWholeDisk"]).get("APFSPhysicalStores") or []  # an APFS volume: its container's stores
    if stores:  # a synthesized container: its physical stores must be slices of the image
        return all(info(x["APFSPhysicalStore"]).get("ParentWholeDisk") == disk for x in stores)
    return d.get("ParentWholeDisk", d.get("DeviceIdentifier")) == disk


def mount_of(path):
    """The mount point that holds `path` (diskutil answers for mount points, not for files)."""
    p = os.path.realpath(path)
    while not os.path.ismount(p):
        p = os.path.dirname(p)
    return p


APFS_VOLUME_VERBS = ("deleteVolume", "encryptVolume", "lockVolume", "unlockVolume", "decryptVolume")


def apfs_containers():
    rc, o, _ = sh("diskutil", "apfs", "list", "-plist")
    return plistlib.loads(o).get("Containers", []) if rc == 0 and o else []


def group_volumes(vgid):
    """[(DeviceIdentifier, container reference)] of every volume whose APFSVolumeGroupID is `vgid`, on any disk."""
    out = []
    for c in apfs_containers():
        for v in c.get("Volumes", []):
            if info(v["DeviceIdentifier"]).get("APFSVolumeGroupID", "").upper() == vgid.upper():
                out.append((v["DeviceIdentifier"], c["ContainerReference"]))
    return out


def vg_on_image(vgid, disk):
    """True only when the group has volumes and every one of them is in a container of the test image `disk`."""
    vols = group_volumes(vgid)
    return bool(vols) and all(on_image(cref, disk) for _, cref in vols)


class Guard:
    """Runner for the code under test: lets reads through, refuses any write whose target is not on the image."""

    def __init__(self, disk):
        self.disk = disk
        self.writes = []

    def __call__(self, argv, **kw):
        a = list(argv)
        tok = None
        if a[:2] == ["diskutil", "addPartition"]:
            tok = a[2]
        elif a[:3] == ["diskutil", "apfs", "resizeContainer"] and a[4:5] == ["limits"]:
            tok = None  # read only
        elif a[:3] == ["diskutil", "apfs", "resizeContainer"] or a[:3] == ["diskutil", "apfs", "deleteContainer"]:
            tok = a[3]
        elif a[:3] in (["diskutil", "apfs", "addVolume"], ["diskutil", "apfs", "changeVolumeRole"]) or \
                a[:2] == ["diskutil", "apfs"] and a[2] in APFS_VOLUME_VERBS:
            tok = a[3]
        elif a[:3] == ["diskutil", "apfs", "deleteVolumeGroup"]:
            if not vg_on_image(a[3], self.disk):  # a group id, not a device: every volume of the group must be on the image
                sys.exit("REFUSED: volume group %s is not wholly on the test disk image %s" % (a[3], self.disk))
            self.writes.append(a)
        elif a[:2] == ["diskutil", "rename"]:
            tok = a[2]
        elif a[:2] == ["diskutil", "mount"]:
            tok = a[-1]
        elif a[:2] == ["diskutil", "unmount"]:
            tok = a[2]
        elif a[0] == "chflags":
            # `schg` needs root; the test runs as a normal user, so the user flag stands in for it, on a path of the image only
            if not on_image(mount_of(a[-1]), self.disk):
                sys.exit("REFUSED: chflags target %s is not on the test disk image" % a[-1])
            self.writes.append(a)
            return subprocess.run(["chflags", "uchg" if a[1] == "schg" else a[1], a[-1]], **kw)
        elif a[:2] == ["diskutil", "eraseVolume"]:
            tok = a[4]
        elif a[0] == "newfs_msdos":
            tok = a[-1]
        elif a[:2] == ["bless", "--getBoot"]:
            pass  # read only
        elif a[0] in ("bless", "nvram", "rm", "bputil", "kmutil"):
            sys.exit("REFUSED: the image driver never runs %s" % a[0])
        elif a[0] == "diskutil" and a[1] not in ("info", "list", "apfs") or a[:2] == ["diskutil", "apfs"] and a[2] not in ("list", "resizeContainer", "deleteVolumeGroup"):
            sys.exit("REFUSED: unexpected diskutil verb %s" % a[1])
        if tok is not None:
            if not on_image(tok, self.disk):
                sys.exit("REFUSED: %s is not on the test disk image %s" % (tok, self.disk))
            self.writes.append(a)
        return subprocess.run(a, **kw)


@contextlib.contextmanager
def image(layout, size="8g"):
    w = tempfile.mkdtemp(prefix="obpart.")
    disk = None
    try:
        img = os.path.join(w, "t.sparseimage")
        rc, o, e = sh("hdiutil", "create", "-size", size, "-layout", "NONE", "-type", "SPARSE", img)
        assert rc == 0, e
        rc, o, e = sh("hdiutil", "attach", "-nomount", "-noverify", img)
        assert rc == 0, e
        disk = o.decode().split()[0].replace("/dev/", "")
        d = info(disk)
        assert d.get("VirtualOrPhysical") == "Virtual" and d.get("BusProtocol") == "Disk Image", "not an image"
        assert d.get("DeviceBlockSize") == 512
        rc, o, e = sh("diskutil", "partitionDisk", "/dev/" + disk, "GPT", *layout)
        assert rc == 0, e
        yield disk, w
    finally:
        if disk and info(disk).get("BusProtocol") == "Disk Image":
            sh("hdiutil", "detach", "/dev/" + disk, "-force")
        shutil.rmtree(w, ignore_errors=True)


def table(disk):
    import accept  # tools/obinstall/src is on sys.path of the driver
    g = accept.read_gpt(subprocess.run, disk)
    return g, {e.unique.hex(): e.raw.hex() for e in g.entries}




CHIP_ID, BOARD_ID = 0x6050, 0x0C


def make_bundle(path):
    """A synthetic stub bundle (the members stub.build reads): one build identity, a BaseSystem, bootcaches, versions."""
    import json
    manifest = {"BuildIdentities": [{
        "ApChipID": hex(CHIP_ID), "ApBoardID": hex(BOARD_ID), "Info": {"Variant": "Customer Upgrade Install (IPSW)"},
        "Manifest": {"OS": {"Info": {"Path": "rootfs.dmg"}}, "BaseSystem": {"Info": {"Path": "BaseSystem/arm64eBaseSystem.dmg"}}}}]}
    files = {
        "BuildManifest.plist": plistlib.dumps(manifest),
        "SystemVersion.plist": plistlib.dumps({"ProductName": "macOS", "ProductUserVisibleVersion": "26.3", "ProductVersion": "26.3",
                                               "ProductBuildVersion": "TB1"}),
        "RestoreVersion.plist": plistlib.dumps({"RestoreLongVersion": "26.3.0.1"}),
        "usr/standalone/bootcaches.plist": plistlib.dumps({"bless2": {"RestoreBundlePath": "restore",
                                                                       "BootObjectsPath": "usr/standalone/firmware"}}),
        "rootfs.dmg": b"R" * 5000,
        "BaseSystem/arm64eBaseSystem.dmg": b"base system " * 300,
    }
    for rel, data in files.items():
        p = os.path.join(path, *rel.split("/"))
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "wb") as f:
            f.write(data)
    with open(os.path.join(path, "stub-bundle.json"), "w") as f:
        json.dump({"build": "TB1", "version": "26.3", "members": {k: "x" for k in files}}, f)
    return path


def guarded_fsctl(disk):
    """The VolBootable call of MacOps, allowed only on a path of the test image."""
    import ctypes
    import stub  # tools/obinstall/src is on sys.path of the driver

    def call(path, val):
        if not on_image(mount_of(path), disk):
            sys.exit("REFUSED: fsctl target %s is not on the test disk image" % path)
        lib = ctypes.CDLL("libSystem.B.dylib", use_errno=True)
        fn = lib.fsctl
        fn.restype = ctypes.c_int
        fn.argtypes = (ctypes.c_char_p, ctypes.c_ulong, ctypes.POINTER(ctypes.c_int), ctypes.c_uint)
        v = ctypes.c_int(val)
        if fn(os.fsencode(path), stub.MacOps.APFSIOC_VOL_BOOTABLE, ctypes.byref(v), 0) == -1:
            if ctypes.get_errno() == 1 and os.geteuid() != 0:  # EPERM: the flag needs root; this test runs as a normal user
                print("SKIP VolBootable fsctl: needs root (EPERM as uid %d); the call itself is made on a path of the image" % os.geteuid())
                return None
            raise stub.StubError("VolBootable fsctl failed, errno %d" % ctypes.get_errno())
        back = ctypes.c_int(0)
        fn(os.fsencode(path), stub.MacOps.APFSIOC_VOL_BOOTABLE, ctypes.byref(back), 0)
        return back.value
    return call
