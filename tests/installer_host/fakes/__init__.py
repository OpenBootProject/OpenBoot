# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Synthetic system data and a logging fake runner. No real disk or tool is ever touched."""
import plistlib
from types import SimpleNamespace

GB = 1_000_000_000
VG_MAC = "AAAAAAAA-0000-0000-0000-000000000001"
VG_OB = "BBBBBBBB-0000-0000-0000-000000000002"
VG_LEG = "CCCCCCCC-0000-0000-0000-000000000003"
VG_MAC2 = "DDDDDDDD-0000-0000-0000-000000000004"


def disk_plist(parts, size=1000 * GB):
    return plistlib.dumps({"AllDisksAndPartitions": [{
        "DeviceIdentifier": "disk0", "Size": size,
        "Partitions": [{"DeviceIdentifier": d, "Content": c, "Size": s} for d, c, s in parts]}]})


def volume(dev, name, roles, group, uuid=None, snaps=False):
    v = {"DeviceIdentifier": dev, "Name": name, "Roles": roles, "APFSVolumeGroupID": group,
         "APFSVolumeUUID": uuid or group}
    if snaps:
        v["Snapshots"] = [{"SnapshotName": "com.apple.TimeMachine.x"}]
    return v


def apfs_plist(containers):
    return plistlib.dumps({"Containers": [
        {"ContainerReference": ref, "DesignatedPhysicalStore": "disk0s2", "CapacityCeiling": 500 * GB,
         "CapacityFree": 100 * GB, "Volumes": vols} for ref, vols in containers]})


MAC = [("disk3", [volume("disk3s1", "Macintosh HD", ["System"], VG_MAC)])]
BASE_PARTS = [("disk0s1", "Apple_APFS_ISC", 500_000_000), ("disk0s2", "Apple_APFS", 400 * GB),
              ("disk0s3", "Apple_APFS_Recovery", 5_000_000_000)]


class Runner:
    """argv -> stdout bytes (exact match); everything is logged; unknown argv returns rc 1."""
    def __init__(self, table=None):
        self.table = dict(table or {})
        self.log = []

    def __call__(self, argv, capture_output=False, **kw):
        self.log.append(tuple(argv))
        key = tuple(argv)
        if key in self.table:
            return SimpleNamespace(returncode=0, stdout=self.table[key])
        return SimpleNamespace(returncode=0 if kw.get("check") is None and not capture_output else 1, stdout=b"")
