# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""APFS volume-group ids, from the only place macOS 27.3 serves them.

`diskutil apfs list -plist` carries no APFSVolumeGroupID on macOS 27.3. `diskutil info -plist <dev>` does, for the System and Data
role volumes (never for Preboot, Recovery, VM). So the group of a volume is read with one bounded `diskutil info` per System/Data
volume. A volume the call cannot answer for (it hangs, fails or has no key) stops the caller: a group is never guessed from
the System volume UUID. The `Group` key found in an old-shaped list (tests, older systems) is used only when `info` has none.
"""
import plistlib
import subprocess

INFO_TIMEOUT = 20  # seconds: a failure bound (FACTS S5: `diskutil info` of a locked volume in another container can hang)
GROUP_ROLES = ("System", "Data")


class VGroupError(Exception):
    pass


def _info_group(run, dev, timeout):
    """APFSVolumeGroupID (upper case) of `dev` from `diskutil info -plist`, or "" when the call answers without one."""
    try:
        r = run(["diskutil", "info", "-plist", dev], capture_output=True, stdin=subprocess.DEVNULL, timeout=timeout)
    except subprocess.TimeoutExpired:
        raise VGroupError("diskutil info %s did not answer within %d s (a locked volume?); volume groups not established" % (dev, timeout))
    if r.returncode != 0 or not r.stdout:
        return ""
    try:
        d = plistlib.loads(r.stdout)
    except (ValueError, plistlib.InvalidFileException):
        return ""
    return str(d.get("APFSVolumeGroupID") or "").upper() if isinstance(d, dict) else ""


def volume_groups(run, containers, timeout=INFO_TIMEOUT):
    """{VGID: {'system': dev|None, 'data': dev|None, 'systems': [dev], 'datas': [dev], 'container': ref, 'others': [dev]}}.

    `containers` are diskutil.Container objects. Only System and Data volumes are asked about. 'system'/'data' are set only when
    the group has exactly one such volume (the lists show duplicates). 'others' are the volumes of the group's container that are
    in no group (Preboot, Recovery, VM, Update): shared role volumes, never part of the group. Raises VGroupError."""
    out = {}
    for c in containers:
        for v in c.volumes:
            if not set(v.roles) & set(GROUP_ROLES):
                continue
            grp = _info_group(run, v.device, timeout) or (v.group or "").upper()
            if not grp:
                raise VGroupError("no volume group id for %s (%s): diskutil info gave none" % (v.device, v.name))
            g = out.setdefault(grp, {"system": None, "data": None, "systems": [], "datas": [], "container": c.ref, "others": []})
            if "System" in v.roles:
                g["systems"].append(v.device)
            if "Data" in v.roles:
                g["datas"].append(v.device)
    for g in out.values():
        g["system"] = g["systems"][0] if len(g["systems"]) == 1 else None
        g["data"] = g["datas"][0] if len(g["datas"]) == 1 else None
        for c in containers:
            if c.ref == g["container"]:
                g["others"] = [v.device for v in c.volumes if not set(v.roles) & set(GROUP_ROLES)]
    return out


def group_of_volume(vgmap, dev):
    """The group id whose System or Data volume is `dev`, or ""."""
    for vg, g in vgmap.items():
        if dev in g["systems"] or dev in g["datas"]:
            return vg
    return ""
