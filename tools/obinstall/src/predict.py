# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Prediction gate: run the independent derive model (tools/slot/derive.py) on a GPT for every install's slot.

`run` is called on the simulated post-partition table before any write and again on the real re-read table after it.
Allowed verdicts are `window` and `apple-entries` (the Apple set differs but the live-Apple derive, which skips only the
Apple-set rule R3, passes every other rule). Anything else refuses.
"""
from dataclasses import dataclass
from typing import List, Optional

import gptread
import partition

derive = None  # imported lazily so tests can patch the module


def _derive():
    global derive
    if derive is None:
        import derive as d  # noqa: F401 (tools/slot is on sys.path through gptread)
        derive = d
    return derive


ALLOWED = ("window", "apple-entries")
APPLE_SET_REASONS = ("apple-entries", "apple-count")


class PredictRefused(Exception):
    def __init__(self, verdicts, phase):
        self.verdicts = verdicts
        self.phase = phase
        bad = ["%s: %s" % (v.install, v.verdict) for v in verdicts if not v.allowed]
        super().__init__("prediction (%s) refused: %s" % (phase, ", ".join(bad)))


@dataclass(frozen=True)
class Verdict:
    install: str
    verdict: str
    allowed: bool


def verdict_for(slot: dict, gpt: gptread.Gpt) -> str:
    d = _derive()
    geo = d.Geometry(gpt.nsze, 4096, 1, slot["nguid"], slot["eui64"], 1)
    view = gptread.to_view(gpt)
    r = d.derive(slot, view, geo, slot["vgid"])
    if not isinstance(r, str):
        return "window"
    if r in APPLE_SET_REASONS:
        live = d.derive(slot, view, geo, slot["vgid"], skip_r3=True)
        return "apple-entries" if not isinstance(live, str) else live
    return r


STRICT = ("window",)  # container placement: nothing may change in the table, so even `apple-entries` refuses


def run(post_gpt: gptread.Gpt, slots: List[tuple], phase: str = "before-write", allowed=ALLOWED) -> List[Verdict]:
    """slots: [(install name, slot dict)] for every existing install and the new one. Raises PredictRefused."""
    out = []
    for name, slot in slots:
        v = verdict_for(slot, post_gpt)
        out.append(Verdict(name, v, v in allowed))
    if not all(v.allowed for v in out):
        raise PredictRefused(out, phase)
    return out


def new_slot(gpt: gptread.Gpt, pp: partition.PartPlan, vgid: bytes, nguid: bytes, eui64: bytes) -> dict:
    """The slot the new install will be sealed with, for a table that has the plan's entries (simulated or real).
    The Apple set is every entry outside the area and the log, in array order."""
    af, al = pp.area
    log = pp.log
    lg_guid = b"\0" * 16
    lf = ll = 0
    if log:
        lf, ll = log
        for e in gpt.entries:
            if (e.first, e.last) == (lf, ll):
                lg_guid = e.unique
    apple = [e.raw for e in sorted(gpt.entries, key=lambda e: e.index)
             if (e.last < af or e.first > al) and (e.first, e.last) != (lf, ll)]
    return dict(empty=False, mode=2 if log else 1, vgid=vgid, disk_guid=gpt.disk_guid, nsze=gpt.nsze, lba_bytes=4096,
                nguid=nguid, eui64=eui64, area_first=af, area_last=al, apple_entries=apple, log_guid=lg_guid,
                log_first=lf, log_last=ll)


class PredictChanged(Exception):
    pass


def recheck(pre: List[Verdict], real_gpt: gptread.Gpt, slots: List[tuple], allowed=ALLOWED) -> List[Verdict]:
    """After writing: the same gate on the real re-read table; a different result stops the run (caller prints the rollback)."""
    post = run(real_gpt, slots, "after-write", allowed)
    if [(v.install, v.verdict) for v in pre] != [(v.install, v.verdict) for v in post]:
        raise PredictChanged("verdicts after the write differ from the prediction: %s -> %s; roll back with "
                             "`obinstall remove --stub-only`" % ([v.verdict for v in pre], [v.verdict for v in post]))
    return post
