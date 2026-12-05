# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Plan of installer stage 1 and 2. Pure: reads parsed system data, returns Actions, runs nothing."""
from dataclasses import dataclass, field
from typing import List, Optional, Tuple

import diskutil
import osenum
from sysinfo import Refused, SysInfo, check_device

NEW_LABEL = "OpenBoot"
FORBIDDEN_VERBS = ("resizeContainer", "eraseDisk", "eraseVolume", "deleteContainer", "splitPartition",
                   "mergePartitions", "resizeVolume", "apfs deleteVolume")
# The one explicit exception: `obinstall remove-legacy` deletes a volume group; its fallback deletes the group's two volumes one by
# one. It never uses deleteContainer or eraseVolume (remove_legacy.py runs every command through guard_argv with only this allowance).
REMOVE_LEGACY_ALLOW = ("apfs deleteVolume",)


def guard_argv(argv, allow=()):
    """Refuse an argv that carries a forbidden verb (a whole token, or the consecutive tokens of a two-word verb) unless the verb is
    in `allow`. `deleteVolumeGroup` is its own verb, not the forbidden `deleteVolume`."""
    toks = [str(a) for a in argv]
    for verb in FORBIDDEN_VERBS:
        if verb in allow:
            continue
        w = verb.split()
        if any(toks[i:i + len(w)] == w for i in range(len(toks) - len(w) + 1)):
            raise Refused("forbidden disk verb %r in: %s" % (verb, " ".join(toks)))


def _guard_plan(p):
    for ac in p.actions:
        guard_argv(ac.cmd)
    return p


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
    partition_opts: Optional[dict] = None  # request for partition.plan (stage 1 step `ob:partition`), None when nothing is created
    warnings: List[str] = field(default_factory=list)
    manual_step2: bool = False
    adopt: Optional[dict] = None  # {"vgid", "area", "log"} of the adopted install: the stub is the only thing created


def _align_up(v, a):
    return (v + a - 1) // a * a


def _align_down(v, a):
    return v // a * a


def partition_opts(choice: dict) -> dict:
    """The request for partition.plan; preflight uses the same one to decide `no-space`."""
    o = {"stub_bytes": int(choice.get("stub_size", 2_500_000_000)),
         "esp_bytes": int(choice.get("esp_size", 500_000_000)),
         "basic_bytes": int(choice.get("windows_min", 64_000_000_000)),
         "stub_only": bool(choice.get("stub_only")), "no_log": bool(choice.get("no_log"))}
    ad = choice.get("adopt")
    if ad and ad.get("area"):  # adopt (an unusable source is refused by preflight and planner.plan before this is used): the stub alone, in a free gap; the area and the log are the adopted install's and are not created
        o["stub_only"] = True
        o["adopt"] = {"area": tuple(ad["area"]), "log": tuple(ad["log"]) if ad.get("log") else None}
    if choice.get("placement") == "container":  # the stub group goes inside the running macOS's container: no partition is made
        o["placement"] = "container"
        o["container"] = dict(choice["container"]) if isinstance(choice.get("container"), dict) else None
        if choice.get("container_budget") is not None:
            o["container_budget"] = int(choice["container_budget"])
    rz = choice.get("resize")
    if rz:  # the one shrink of the user's container (resize.request): exact bytes, partition.plan rounds to 1 MiB and checks it
        o["resize"] = {k: rz[k] for k in ("container_guid", "new_bytes", "min_bytes")}
    return o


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

    adopt = choice.get("adopt")
    vgid = choice.get("vgid")
    if adopt and vgid:
        raise Refused("--adopt makes a new install next to an existing one; it is not combined with an update")
    if vgid:
        g = osenum.find_openboot(grps, vgid)
        if g is None:
            raise Refused("no volume group with VGID %s" % vgid)
        return _guard_plan(_update_plan(p, g))

    ad_vg = ""
    if adopt:
        ad_vg = str(adopt.get("vgid", "")).upper()
        src = osenum.find_openboot(grps, ad_vg)
        if src is None:
            raise Refused("no volume group with VGID %s to adopt" % adopt.get("vgid"))
        if not src.coih:
            raise Refused("group %s has no installed OpenBoot object (its boot policy has no coih); nothing to adopt" % src.vgid)
        if not adopt.get("area") or adopt.get("mode") == 0:
            raise Refused("the install in group %s has no usable window slot (mode 0 or no area); nothing to adopt" % src.vgid)
    # new install: refuse when an OpenBoot group already exists or the label is ambiguous; the adopt group is the one exception
    if any((g.coih or g.label == NEW_LABEL) and g.vgid.upper() != ad_vg for g in grps):
        raise Refused("an OpenBoot volume group already exists; give its VGID to update it, nothing is created")

    container = choice.get("placement") == "container"
    if container and not adopt:
        raise Refused("--placement container needs --adopt: the stub takes over an installed object's window")
    if container and (choice.get("resize") or choice.get("stub_only")):
        raise Refused("--placement container creates no partition: it is not combined with --shrink-to or --stub-only")
    # Stage 1 partitioning is `partition.plan` + prediction gate + `partition.apply` (see stage1.py), never done here:
    # the layout is read from the raw GPT, not from diskutil's list.
    p.partition_opts = partition_opts(choice)
    if adopt:
        p.adopt = {"vgid": src.vgid, "area": tuple(adopt["area"]), "log": tuple(adopt["log"]) if adopt.get("log") else None}
    if container:
        p.warnings.append("adopt: the Windows area and log of group %s stay as they are; the stub is a volume group inside the running "
                          "macOS's container, no partition is created and the GPT does not change" % src.vgid)
        p.actions.append(Action(("ob:partition",), 1, True, "container placement: the table is read, predicted (must stay as it is) and recorded; no partition command"))
    elif adopt:
        p.warnings.append("adopt: the Windows area and log of group %s stay as they are; only the stub container is created" % src.vgid)
        p.actions.append(Action(("ob:partition",), 1, True, "stub container only, in a free gap: planned from the raw GPT, predicted, recorded, applied"))
    else:
        p.actions.append(Action(("ob:partition",), 1, True,
                                "stub container, ESP and Windows area: planned from the raw GPT, predicted, recorded, applied"))
    p.actions += [
        Action(("ob:build-stub", "{stub}"), 1, True, "stub volumes and boot object"),
        Action(("ob:fill-slot",), 1, True, "seal per-install data into the measured slot"),
        Action(("ob:winprep",), 1, True, "ESP content (digest-named N1, install record) and NVRAM defaults"),
        Action(("ob:write-step2",), 1, True, "step 2 script with the object md5"),
    ]
    if container:
        p.actions.append(Action(("ob:write-1tr-kit",), 1, True, "the 1TR fill kit on the stub System volume (Preboot and Recovery are filled from a 1TR)"))
    p.actions += [
        Action(("bputil", "-n", "-k", "-v", "{vgid}") if adopt else ("bputil", "-nc", "-v", "{vgid}"), 2, True,
               "step 2 in 1TR: permissive policy for the new group"),
        Action(("kmutil", "configure-boot", "-c", "{object}", "-v", "{volume}"), 2, True, "step 2 in 1TR"),
    ]
    return _guard_plan(p)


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
