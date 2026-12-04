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
