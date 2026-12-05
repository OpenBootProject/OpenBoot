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
    coih_words: tuple = ()  # hex words of the policy's coih lines: they pick the installed object (entry.installed_object)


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


def _hex_words(text, tag):
    out = []
    for ln in text.splitlines():
        if tag in ln:
            out += [w.upper() for w in re.split(r"[^0-9A-Za-z]+", ln) if len(w) >= 8 and re.fullmatch(r"[0-9A-Fa-f]+", w)]
    return tuple(out)


def coih_words(text):
    return _hex_words(text, "coih")


def nsih_words(text):
    """Hex words on the `(nsih)` line of `bputil -d -v` (the next-stage image hash that boot/active must name)."""
    return _hex_words(text, "nsih")


def parse_bputil(text: str) -> dict:
    # `paired` is informational only: on a real Mac17,8 the text line "OS Pairing Status : Not Paired" is printed for every group,
    # the running one included (tests/installer_mac/FACTS.md, C1), so no decision may rest on it. Step 2 decides from `bputil -j`.
    return {
        "paired": bool(re.search(r"\bPaired\b", text)) and "Not Paired" not in text,
        # a group carries a custom object only when the coih line holds a hash: a normal macOS group prints `(coih): absent`
        "coih": bool(coih_words(text)),
        "coih_words": coih_words(text),
        "permissive": "Permissive" in text,
    }


def groups(containers, bputil_texts: Dict[str, str], vgmap=None) -> List[Group]:
    """One Group per volume-group id. `vgmap` is vgroups.volume_groups(...): the System and Data volumes of a group are kept
    together under its real APFSVolumeGroupID, and the label is the System volume's name. Without it only a group id the
    list itself carries is used (old shape; macOS 27.3 has none), and a volume with no id is in no group: the group id is never
    taken from the System volume UUID."""
    vols = {v.device: (c, v) for c in containers for v in c.volumes}
    out = []
    if vgmap is None:
        for c in containers:
            by: Dict[str, list] = {}
            for v in c.volumes:
                if v.group:
                    by.setdefault(v.group.upper(), []).append(v)
            for vg, vs in by.items():
                out.append(_group(vg, c.ref, vs, bputil_texts))
        return out
    for vg, g in vgmap.items():
        vs = [vols[d][1] for d in g["systems"] + g["datas"] if d in vols]
        out.append(_group(vg, g["container"], vs, bputil_texts))
    return out


def _group(vg, ref, vs, bputil_texts):
    roles = tuple(sorted({r for v in vs for r in v.roles}))
    label = next((v.name for v in vs if "System" in v.roles), vs[0].name)
    pol = parse_bputil(bputil_texts.get(vg, ""))
    return Group(vg, ref, roles, label, pol["coih"], pol["paired"], pol["permissive"], label == LEGACY_LABEL,
                 pol["coih_words"])


def live_groups(run, containers, bputil_texts: Dict[str, str]) -> List[Group]:
    """groups() with the real group ids read from the system (vgroups); raises vgroups.VGroupError."""
    import vgroups
    return groups(containers, bputil_texts, vgroups.volume_groups(run, containers))


def find_openboot(grps: List[Group], vgid: str) -> Optional[Group]:
    for g in grps:
        if g.vgid.upper() == vgid.upper():
            return g
    return None
