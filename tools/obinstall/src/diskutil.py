# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Parsers for `diskutil list -plist` and `diskutil apfs list -plist` (pure)."""
import plistlib
from dataclasses import dataclass, field
from typing import List, Optional

MIB = 1 << 20


@dataclass(frozen=True)
class Part:
    device: str
    content: str
    size: int
    name: str = ""


@dataclass(frozen=True)
class Disk:
    device: str
    size: int
    parts: tuple


@dataclass(frozen=True)
class Volume:
    device: str
    uuid: str
    name: str
    roles: tuple
    group: str


@dataclass(frozen=True)
class Container:
    ref: str
    store: str
    ceiling: int
    free: int
    volumes: tuple
    snapshots: bool = False


def parse_disks(raw: bytes) -> List[Disk]:
    d = plistlib.loads(raw)
    out = []
    for disk in d.get("AllDisksAndPartitions", []):
        parts = tuple(Part(p["DeviceIdentifier"], p.get("Content", ""), int(p["Size"]), p.get("VolumeName", ""))
                      for p in disk.get("Partitions", []))
        out.append(Disk(disk["DeviceIdentifier"], int(disk["Size"]), parts))
    return out


def internal_disk(disks: List[Disk], dev: str = "disk0") -> Disk:
    for d in disks:
        if d.device == dev:
            return d
    raise KeyError(dev)


def parse_containers(raw: bytes) -> List[Container]:
    d = plistlib.loads(raw)
    out = []
    for c in d.get("Containers", []):
        vols = tuple(Volume(v["DeviceIdentifier"], v.get("APFSVolumeUUID") or v.get("VolumeUUID", ""), v.get("Name", ""),
                            tuple(v.get("Roles", [])), v.get("APFSVolumeGroupID", ""))
                     for v in c.get("Volumes", []))
        snaps = any(v.get("Snapshots") for v in c.get("Volumes", []))
        out.append(Container(c["ContainerReference"], c.get("DesignatedPhysicalStore", ""),
                             int(c.get("CapacityCeiling", 0)), int(c.get("CapacityFree", 0)), vols, snaps))
    return out
