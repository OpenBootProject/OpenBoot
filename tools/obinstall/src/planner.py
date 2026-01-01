# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Plan of installer stage 1 and 2. Pure: reads parsed system data, returns Actions, runs nothing."""
from dataclasses import dataclass, field
from typing import List, Optional, Tuple

import diskutil
import osenum
from sysinfo import Refused, SysInfo, check_device

ESP_TYPE = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"
LBA = 4096
GPT_FIRST_BYTE = 24 * 1024  # entries start after the protective MBR, header and array (6 LBAs)
NEW_LABEL = "OpenBoot"
FORBIDDEN_VERBS = ("resizeContainer", "eraseDisk", "eraseVolume", "deleteContainer", "splitPartition",
                   "mergePartitions", "resizeVolume", "apfs deleteVolume")


@dataclass(frozen=True)
class Action:
    cmd: tuple
    stage: int
    writes: bool
    why: str = ""


@dataclass
class Plan:
    mode: str  # "new" | "update"
    actions: List[Action] = field(default_factory=list)
    new_gpt_preview: List[Tuple[str, int, int]] = field(default_factory=list)
    area_first: Optional[int] = None
    area_last: Optional[int] = None
    warnings: List[str] = field(default_factory=list)
    manual_step2: bool = False


def _align_up(v, a):
    return (v + a - 1) // a * a


def _align_down(v, a):
    return v // a * a


def plan(si: SysInfo, disk_plist: bytes, apfs_plist: bytes, grps: List[osenum.Group], choice: dict,
         device: dict, state: Optional[dict] = None) -> Plan:
    check_device(si, device)
    if not choice.get("backup_ack"):
        raise Refused("a verified backup must be acknowledged before anything is changed")
    state = state or {}
    containers = diskutil.parse_containers(apfs_plist)
    p = Plan(mode="new")
    if si.filevault:
        p.warnings.append("FileVault is on: the recovery steps need the console user's password")
    if any(c.snapshots for c in containers):
        p.warnings.append("APFS snapshots exist (Time Machine local snapshots); they are not touched")

    vgid = choice.get("vgid")
    if vgid:
        g = osenum.find_openboot(grps, vgid)
        if g is None:
            raise Refused("no volume group with VGID %s" % vgid)
        return _update_plan(p, g)

    # new install: refuse when an OpenBoot group already exists or the label is ambiguous
    if any(g.coih or g.label == NEW_LABEL for g in grps):
        raise Refused("an OpenBoot volume group already exists; give its VGID to update it, nothing is created")

    disks = diskutil.parse_disks(disk_plist)
    d0 = diskutil.internal_disk(disks)
    stub = int(choice.get("stub_size", 2_500_000_000))
    esp = int(choice.get("esp_size", 500_000_000))
    win_min = int(choice.get("windows_min", 64_000_000_000))

    resumed = bool(state.get("partitioned"))
    if resumed:
        if state.get("stub_disk") not in {x.device for x in d0.parts}:
            raise Refused("state says partitioning ran but the disk does not show it: not partitioning again")
        p.warnings.append("resuming after partitioning: partition steps skipped")
    else:
        need = _align_up(stub, diskutil.MIB) + _align_up(esp, diskutil.MIB) + win_min
        if diskutil.free_tail(d0) < need:
            raise Refused("not enough free space at the end of the disk (resizing existing partitions is not offered)")
        used = sum(x.size for x in d0.parts)
        s_first = _align_up(GPT_FIRST_BYTE + used, diskutil.MIB)
        s_last = s_first + _align_up(stub, diskutil.MIB) - 1
        e_first = s_last + 1
        e_last = e_first + _align_up(esp, diskutil.MIB) - 1
        w_first = e_last + 1
        w_last = _align_down(d0.size - diskutil.GPT_RESERVE, diskutil.MIB) - 1
        p.new_gpt_preview = [("stub", s_first // LBA, (s_last + 1) // LBA - 1),
                             ("esp", e_first // LBA, (e_last + 1) // LBA - 1),
                             ("windows-area", w_first // LBA, (w_last + 1) // LBA - 1)]
        p.area_first = w_first // LBA
        p.area_last = (w_last + 1) // LBA - 1
        anchor = d0.parts[-1].device if d0.parts else d0.device
        p.actions.append(Action(("diskutil", "addPartition", anchor, "apfs", NEW_LABEL, "%dB" % stub), 1, True,
                                "stub container in the free tail"))
        p.actions.append(Action(("diskutil", "addPartition", "{stub}", "%" + ESP_TYPE + "%", "%noformat%",
                                 "%dB" % esp), 1, True, "ESP"))
        p.actions.append(Action(("newfs_msdos", "-F", "32", "-v", "OPENBOOT", "/dev/{esp}"), 1, True, "format ESP"))
    p.actions += [
        Action(("ob:build-stub", "{stub}"), 1, True, "stub volumes and boot object"),
        Action(("ob:fill-slot",), 1, True, "seal per-install data into the measured slot"),
        Action(("ob:write-step2",), 1, True, "step 2 script with the object md5"),
        Action(("bputil", "-nc", "-v", "{vgid}"), 2, True, "step 2 in 1TR: permissive policy for the new group"),
        Action(("kmutil", "configure-boot", "-c", "{object}", "-v", "{volume}"), 2, True, "step 2 in 1TR"),
    ]
    return p


def _update_plan(p: Plan, g: osenum.Group) -> Plan:
    p.mode = "update"
    p.actions.append(Action(("ob:update-object", g.vgid), 1, True, "replace the boot object on the stub volume"))
    p.actions.append(Action(("ob:write-step2",), 1, True, "step 2 script with the object md5"))
    if g.legacy:
        p.manual_step2 = True
        p.warnings.append("legacy group: update is a manual step 2 in 1TR")
    else:
        if not g.permissive:
            p.actions.append(Action(("bputil", "-nc", "-v", g.vgid), 2, True, "step 2 in 1TR"))
        p.actions.append(Action(("kmutil", "configure-boot", "-c", "{object}", "-v", "{volume}"), 2, True, "step 2 in 1TR"))
    return p
