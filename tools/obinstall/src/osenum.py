# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Volume groups and their boot policy. The OpenBoot group is found by VGID only, never by label or size."""
import re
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
