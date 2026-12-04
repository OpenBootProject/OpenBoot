# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Volume groups and their boot policy. The OpenBoot group is found by VGID only, never by label or size."""
import re
import subprocess
from types import SimpleNamespace
from dataclasses import dataclass
from typing import Dict, List, Optional

LEGACY_LABEL = "m1n1boot"


@dataclass(frozen=True)
class Group:
    vgid: str
    container: str
    roles: tuple
    label: str
    coih: bool
    paired: bool
    permissive: bool
    legacy: bool


BPUTIL_TIMEOUT = 30  # seconds: a failure bound, not a wait (the call is local and read-only)


def bputil_d(run, vgid, timeout=BPUTIL_TIMEOUT):
    """`bputil -d -v <vgid>` (read-only policy dump) as a CompletedProcess-like (returncode, stdout).

    macOS 27.3: without `-v` bputil asks "Pick a macOS installation" on a Mac with several groups and ends only on EOF; with `-v`
    it does not prompt. The call is still made with stdin closed and a bound, so a prompt can never hang the installer.
    A timeout is a failure (returncode 124, no output)."""
    if not vgid or vgid.startswith("-"):
        raise ValueError("not a volume group id: %r" % (vgid,))
    try:
        return run(["bputil", "-d", "-v", vgid], capture_output=True, stdin=subprocess.DEVNULL, timeout=timeout)
    except subprocess.TimeoutExpired:
        return SimpleNamespace(returncode=124, stdout=b"")


def parse_bputil(text: str) -> dict:
    return {
        "paired": bool(re.search(r"\bPaired\b", text)) and "Not Paired" not in text,
        "coih": any("coih" in ln for ln in text.splitlines()),
        "permissive": "Permissive" in text,
    }


def groups(containers, bputil_texts: Dict[str, str]) -> List[Group]:
    """One Group per volume-group id. VGID = APFSVolumeGroupID of the volumes, else the System volume UUID
    (to be confirmed against the Phase 0 capture)."""
    out = []
    for c in containers:
        by: Dict[str, list] = {}
        for v in c.volumes:
            vg = (v.group or (v.uuid if "System" in v.roles else "")).upper()
            if vg:
                by.setdefault(vg, []).append(v)
        for vg, vols in by.items():
            roles = tuple(sorted({r for v in vols for r in v.roles}))
            label = next((v.name for v in vols if "System" in v.roles), vols[0].name)
            pol = parse_bputil(bputil_texts.get(vg, ""))
            out.append(Group(vg, c.ref, roles, label, pol["coih"], pol["paired"], pol["permissive"],
                             label == LEGACY_LABEL))
    return out


def find_openboot(grps: List[Group], vgid: str) -> Optional[Group]:
    for g in grps:
        if g.vgid.upper() == vgid.upper():
            return g
    return None
