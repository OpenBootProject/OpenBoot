# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Partition unique GUID -> current device node. diskutil renumbers `disk0sN`, so a device name is never kept:
every disk command resolves its target here immediately before it runs."""
import plistlib
import re
import subprocess
import uuid

DEV_RE = re.compile(r"^disk\d+s\d+$")


class DevmapError(Exception):
    pass


def guid_text(g) -> str:
    if isinstance(g, (bytes, bytearray)):
        return str(uuid.UUID(bytes_le=bytes(g))).upper()
    return str(uuid.UUID(g)).upper()


def resolve(guid, run=subprocess.run, whole="disk0", size=None) -> str:
    """Fresh `diskutil info -plist <GUID>` per call. Refuses when diskutil does not report that GUID for a slice of `whole`
    (the key must be present), or, when `size` (bytes) is given, when the slice size differs from it."""
    want = guid_text(guid)
    r = run(["diskutil", "info", "-plist", want], capture_output=True)
    if r.returncode != 0 or not r.stdout:
        raise DevmapError("diskutil does not know partition %s" % want)
    d = plistlib.loads(r.stdout)
    got = {str(d.get(k, "")).upper() for k in ("DiskUUID", "PartitionUUID")}
    if want not in got:
        raise DevmapError("diskutil answered for another partition than %s" % want)
    dev = d.get("DeviceIdentifier", "")
    if not DEV_RE.match(dev):
        raise DevmapError("%s is not a partition slice" % dev)
    if d.get("ParentWholeDisk") != whole:
        raise DevmapError("%s is not on %s (ParentWholeDisk=%r)" % (dev, whole, d.get("ParentWholeDisk")))
    if size is not None and d.get("TotalSize") != size:
        raise DevmapError("%s has %r bytes, the partition table says %d" % (dev, d.get("TotalSize"), size))
    return dev


VOL_DEV_RE = re.compile(r"^disk\d+s\d+(s\d+)?$")


def physical_stores(d) -> list:
    """Physical store slices of an APFS volume's `diskutil info -plist` answer: a list of {"APFSPhysicalStore": "disk0s2"}
    (macOS 27.3), or bare strings; [] when the key is absent."""
    out = []
    for s in d.get("APFSPhysicalStores", []) or []:
        out.append(str(s.get("APFSPhysicalStore", "")) if isinstance(s, dict) else str(s))
    return out


def resolve_volume(uuid_text, run=subprocess.run, whole="disk0") -> str:
    """Fresh `diskutil info -plist <volume UUID>` for an APFS volume (macOS 27.3 key: `VolumeUUID`, also `DiskUUID`; there is no
    `APFSVolumeUUID`; the Data volume's UUID equals its APFSVolumeGroupID, so a group id finds the Data volume). The volume lives on a
    synthesized container disk (`ParentWholeDisk` is `disk3`, never `disk0`), so it is related to the physical disk through
    `APFSPhysicalStores`: every store must be a slice of `whole`. Returns the volume's device identifier; refuses on any doubt."""
    want = guid_text(uuid_text)
    r = run(["diskutil", "info", "-plist", want], capture_output=True)
    if r.returncode != 0 or not r.stdout:
        raise DevmapError("diskutil does not know volume %s" % want)
    d = plistlib.loads(r.stdout)
    got = {str(d.get(k, "")).upper() for k in ("VolumeUUID", "DiskUUID")}
    if want not in got:
        raise DevmapError("diskutil answered for another volume than %s" % want)
    dev = d.get("DeviceIdentifier", "")
    if not VOL_DEV_RE.match(dev):
        raise DevmapError("%s is not a volume device" % dev)
    stores = physical_stores(d)
    if not stores:
        raise DevmapError("%s reports no APFS physical store; cannot place it on %s" % (dev, whole))
    if any(not re.match(r"^%ss\d+$" % re.escape(whole), s) for s in stores):
        raise DevmapError("%s is not on %s (physical stores %r)" % (dev, whole, stores))
    return dev
