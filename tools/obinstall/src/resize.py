# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The container shrink request of stage 1 (`--shrink-to`): which APFS container, how large afterwards, in exact bytes.

`diskutil apfs resizeContainer <store> limits -plist` gives CurrentSize, MinimumSizePreferred and MaximumSize (measured on an image,
tests/installer_mac/FACTS.md). The request is for the container of the RUNNING macOS group only, never below MinimumSizePreferred
(Asahi's rule too), and always a strict shrink. The result is the `resize` entry of partition.plan's options; partition.plan turns
the size into 1 MiB-rounded LBAs, checks it against every existing install's area and log and emits the one `resizeContainer` step,
stage1 persists the plan before the step runs and re-reads the table after it. Nothing here writes.
"""
import plistlib
import re
import uuid

from sysinfo import Refused

SIZE_RE = re.compile(r"^(\d+(?:\.\d+)?)\s*(GiB|GB|MiB|MB|B)$", re.I)
UNITS = {"b": 1, "mb": 10 ** 6, "gb": 10 ** 9, "mib": 1 << 20, "gib": 1 << 30}


def parse_size(spec, minimum):
    """`min`, `<n>B`, `<n>MB|MiB|GB|GiB` (decimal or binary units, as typed) -> bytes."""
    s = (spec or "").strip()
    if s.lower() == "min":
        return int(minimum)
    m = SIZE_RE.match(s)
    if not m:
        raise Refused("--shrink-to %r: give a size such as 300GB, 280GiB, 322122547200B or min" % spec)
    return int(float(m.group(1)) * UNITS[m.group(2).lower()])


def _plist(run, argv, what):
    r = run(argv, capture_output=True)
    if r.returncode != 0 or not r.stdout:
        raise Refused("%s failed" % what)
    return plistlib.loads(r.stdout)


def request(run, containers, running_vgid, spec, groups, floor_key="MinimumSizePreferred"):
    """-> {"container_guid", "new_bytes", "min_bytes", "cur_bytes", "store", "ref"} for the running macOS's container."""
    g = next((x for x in groups if x.vgid.upper() == (running_vgid or "").upper()), None)
    if g is None:
        raise Refused("--shrink-to: the running macOS volume group is unknown, nothing to shrink")
    c = next((x for x in containers if x.ref == g.container), None)
    if c is None or not c.store:
        raise Refused("--shrink-to: the container of the running macOS has no physical store")
    lim = _plist(run, ["diskutil", "apfs", "resizeContainer", c.store, "limits", "-plist"], "diskutil resizeContainer limits")
    for k in ("CurrentSize", floor_key):
        if not isinstance(lim.get(k), int):
            raise Refused("diskutil's limits for %s have no %s" % (c.store, k))
    info = _plist(run, ["diskutil", "info", "-plist", c.store], "diskutil info %s" % c.store)
    try:
        guid = uuid.UUID(info["DiskUUID"]).bytes_le.hex()
    except (KeyError, ValueError):
        raise Refused("diskutil does not report the partition GUID of %s" % c.store)
    cur, minp = lim["CurrentSize"], lim[floor_key]  # an image's empty container reports Preferred == Current; the test passes NoGuard
    new = parse_size(spec, minp)
    if new < minp:
        raise Refused("--shrink-to %s is below the smallest size diskutil allows (%d bytes)" % (spec, minp))
    if new >= cur:
        raise Refused("--shrink-to %s does not shrink the container (now %d bytes)" % (spec, cur))
    return {"container_guid": guid, "new_bytes": new, "min_bytes": minp, "cur_bytes": cur, "store": c.store, "ref": c.ref}


def describe(rz, pp_resize):
    """One screen line for the preview; pp_resize is PartPlan.resize (old_last, new_last) once planned."""
    return ("shrink the macOS container %s (%s) from %d to %d bytes (the planned size is rounded up to 1 MiB)"
            % (rz["ref"], rz["store"], rz["cur_bytes"], rz["new_bytes"]))
