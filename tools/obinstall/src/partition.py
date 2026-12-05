# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Multi-gap partition planner for installer stage 1 (everything in bytes and LBAs, nothing is run by `plan`).

The stub container and the Windows area may sit in different gaps; the area is contiguous (ESP + MSR + Basic + WinRE, or
the ESP alone with stub_only). Gaps touching an existing install's area or log are never used.

Where diskutil puts a partition is not chosen by us: `addPartition <anchor> <type> ... <n>B` carves it from the free
extent right after the anchor, and the start and length depend on the type (measured on disk images and on the
4096-byte internal disk of a Mac17,8, see tests/installer_mac/FACTS.md; `expected_range`). `plan` only uses placements that follow that rule, `check_placement`
asserts it at plan time and again on the freshly read table before every command, so a partition can only land at its
planned LBAs. `apply` resolves every device from the partition GUID right before its command, re-reads the GPT after
each command, records the GUID of what was created (durably, through the `record` callback) before the next command
and resumes an interrupted run from the stored plan.
"""
import hashlib
import re
import signal
import subprocess
import uuid
from dataclasses import dataclass, field
from typing import Callable, Dict, List, Optional, Tuple

import devmap
import gptread
from gptread import Entry, Gpt, LBA, MIB_LBAS  # LBA/MIB_LBAS: the 4096-byte defaults

G = gptread.G
ESP_T = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"
MSR_T = "E3C9E316-0B5C-4DB8-817D-F92DF00215AE"
BASIC_T = "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7"
WINRE_T = "DE94BBA4-06D1-4D40-A16A-BFD50179D6AC"
APFS_T = "7C3457EF-0000-11AA-AA11-00306543ECAC"
TYPES = {"stub": APFS_T, "esp": ESP_T, "msr": MSR_T, "basic": BASIC_T, "winre": WINRE_T, "log": BASIC_T}
# GPT names diskutil gives (measured: every partition made with addPartition has an EMPTY GPT name, also with %noformat%;
# the log is found by its GUID, never by name). The APFS volume name is a separate thing, passed to addPartition.
NAMES = {"stub": "", "esp": "", "msr": "", "basic": "", "winre": "", "log": ""}
APFS_VOLUME_NAME = "OpenBoot"
LOG_BYTES = 256 << 20
ESP_MIN_BYTES = 260 << 20  # FAT32 needs >= 65,525 clusters; 260 MiB at 4096-byte sectors gave 66,397 clusters (newfs_msdos + fsck_msdos clean, measured)
BASIC_MIN_BYTES = 1 << 20
MSR_BYTES = 16 << 20
WINRE_BYTES = 1 << 30
SIZE_RE = re.compile(r"^\d+B$")


class PlanRefused(Exception):
    pass


class ApplyError(Exception):
    pass


class ApplyInterrupted(ApplyError):
    """Ctrl-C arrived while a disk command ran; it was let finish, its result recorded, and nothing further was started."""


class PlacementError(Exception):
    pass


def tguid(s):
    return G.guid_bytes(s)


# Measured with diskutil on disk images (512-byte LBAs) and on the real 4096-byte internal disk of a Mac17,8, macOS 27.3
# (tests/installer_mac/FACTS.md, both agree):
# these types start exactly at anchor.last+1 and have exactly n/lba blocks; a Microsoft Basic Data partition has its
# start rounded up and its end rounded down to 1 MiB, inside [anchor.last+1, anchor.last+1+n).
EXACT_TYPES = frozenset(tguid(t).hex() for t in (ESP_T, MSR_T, WINRE_T, APFS_T))


def _round_up(v, m):
    return (v + m - 1) // m * m


def expected_range(type_hex, cur, sent_bytes, lba=LBA, exact_types=None):
    """(first, last) diskutil produces for `addPartition <anchor> <type> %noformat% <sent_bytes>B` when the free extent
    starts at `cur` (= anchor.last + 1); None when nothing is left after rounding."""
    exact = EXACT_TYPES if exact_types is None else exact_types
    n = sent_bytes // lba
    if type_hex in exact:
        return (cur, cur + n - 1) if n > 0 else None
    m = (1 << 20) // lba
    first = _round_up(cur, m)
    end1 = (cur + n) // m * m
    return (first, end1 - 1) if end1 > first else None


def _size(name, v, minimum=1 << 20):
    if isinstance(v, bool) or not isinstance(v, int):
        raise PlanRefused("size-units: %s must be an integer number of bytes, got %r" % (name, v))
    if v < minimum:
        raise PlanRefused("size-units: %s = %d bytes is below %d bytes; sizes are bytes (not GB or GiB counts)"
                          % (name, v, minimum))
    return v


def _lbas(nbytes, lba=LBA):
    """Bytes -> LBAs rounded up to 1 MiB."""
    m = (1 << 20) // lba
    return (nbytes + (1 << 20) - 1) // (1 << 20) * m


@dataclass(frozen=True)
class Planned:
    name: str
    type_guid: bytes
    first: int
    last: int
    lba: int = LBA

    @property
    def nbytes(self):
        return (self.last - self.first + 1) * self.lba


@dataclass(frozen=True)
class Step:
    id: str
    kind: str  # resize | add | format
    cmd: tuple  # tokens; "{dev:<guid hex>}" and "{dev:@<planned name>}" are resolved right before running
    target: str = ""  # planned name (add, format) or guid hex (resize)
    expect: Optional[Tuple[str, int, int]] = None  # (type guid hex, first, last)


@dataclass
class PartPlan:
    steps: List[Step]
    parts: List[Planned]
    stub_gap: Optional[Tuple[int, int]]
    area: Optional[Tuple[int, int]]
    log: Optional[Tuple[int, int]]
    resize: Optional[dict]
    before: Dict[str, str]  # unique hex -> raw entry hex, the table the plan was made for
    warnings: List[str] = field(default_factory=list)
    protected: List[Tuple[int, int]] = field(default_factory=list)  # other installs' areas and logs
    lba: int = LBA
    container: Optional[dict] = None  # container placement: {"ref", "store_guid", "free", "need"}; no partition is created then

    def to_dict(self):
        return {"steps": [[s.id, s.kind, list(s.cmd), s.target, list(s.expect) if s.expect else None] for s in self.steps],
                "parts": [[p.name, p.type_guid.hex(), p.first, p.last] for p in self.parts],
                "stub_gap": self.stub_gap, "area": self.area, "log": self.log, "resize": self.resize,
                "before": self.before, "warnings": self.warnings, "protected": [list(x) for x in self.protected],
                "lba": self.lba, "container": self.container}

    @staticmethod
    def from_dict(d):
        lba = d.get("lba", LBA)
        return PartPlan([Step(s[0], s[1], tuple(s[2]), s[3], tuple(s[4]) if s[4] else None) for s in d["steps"]],
                        [Planned(p[0], bytes.fromhex(p[1]), p[2], p[3], lba) for p in d["parts"]],
                        tuple(d["stub_gap"]) if d["stub_gap"] else None, tuple(d["area"]) if d["area"] else None,
                        tuple(d["log"]) if d["log"] else None, d["resize"], d["before"], list(d["warnings"]),
                        [tuple(x) for x in d.get("protected", [])], lba, d.get("container"))


def _protected(slots):
    out = []
    for s in slots:
        if s.get("area_first") is not None and s.get("area_last") is not None and s["area_first"] <= s["area_last"]:
            out.append((s["area_first"], s["area_last"]))
        if s.get("log_first") is not None and s.get("log_last") is not None and s["log_first"] <= s["log_last"]:
            out.append((s["log_first"], s["log_last"]))
    return out


def _subtract(gaps, prot):
    out = []
    for f, l in gaps:
        pieces = [(f, l)]
        for pf, pl in prot:
            nxt = []
            for a, b in pieces:
                if pl < a or pf > b:
                    nxt.append((a, b))
                    continue
                if pf > a:
                    nxt.append((a, pf - 1))
                if pl < b:
                    nxt.append((pl + 1, b))
            pieces = nxt
        out += pieces
    return out


def check_placement(table, prot, anchor_last, type_hex, sent_bytes, expect, lba, usable_hi, exact_types=None):
    """The F1 gate. `table`: [(first, last)] of every entry that exists when the command runs. `expect`: (first, last) the
    plan says. Raises PlacementError unless diskutil's measured start rule puts the partition exactly there, nothing
    that exists is in the way (a longer request would be silently shortened or fail), the anchor really is the entry
    right before it, and no other install's area or log lies between the anchor and the partition."""
    got = expected_range(type_hex, anchor_last + 1, sent_bytes, lba, exact_types)
    if got != tuple(expect[:2]):
        raise PlacementError("placement-rule: diskutil would place this partition at %s, the plan says %s"
                             % (got, tuple(expect[:2])))
    first, last = got
    if last > usable_hi:
        raise PlacementError("placement-range: the partition would end at %d, past the usable range" % last)
    if any(not (l < anchor_last + 1 or f > last) for f, l in table):
        raise PlacementError("placement-overlap: an existing entry lies in [%d, %d], where the command would write"
                             % (anchor_last + 1, last))
    for pf, pl in prot:
        if not (pl < anchor_last + 1 or pf > last):
            raise PlacementError("placement-protected: another install's area or log (%d-%d) lies in [%d, %d], "
                                 "where the command would write" % (pf, pl, anchor_last + 1, last))


def _layout(gap, seq, lba):
    """Place `seq` [(name, type_hex, nbytes)] one after the other from the start of `gap` by diskutil's rule.
    Returns [(name, first, last, sent_bytes)] or None when they do not fit."""
    cur, end = gap
    m = (1 << 20) // lba
    out = []
    for name, th, nbytes in seq:
        nl = _lbas(nbytes, lba)
        first = cur if th in EXACT_TYPES else _round_up(cur, m)
        last = first + nl - 1
        if last > end:
            return None
        sent = (nl if th in EXACT_TYPES else last + 1 - cur) * lba
        if expected_range(th, cur, sent, lba) != (first, last):  # internal consistency of the rule helpers
            return None
        out.append((name, first, last, sent))
        cur = last + 1
    return out


def _alloc(gaps, groups, lba):
    """groups: ordered [(key, seq)] to place, each wholly inside one gap (best fit: the smallest gap that holds it).
    Returns {key: layout} or None."""
    g = list(gaps)
    res = {}
    for key, seq in groups:
        fits = []
        for gap in g:
            lay = _layout(gap, seq, lba)
            if lay:
                fits.append((gap, lay))
        if not fits:
            return None
        gap, lay = min(fits, key=lambda x: (x[0][1] - x[0][0], x[0][0]))
        g = [x for x in g if x != gap]
        if lay[-1][2] + 1 <= gap[1]:
            g.append((lay[-1][2] + 1, gap[1]))
        res[key] = (lay, gap)
    return res


# Container placement (the stub group is added inside the running macOS's APFS container, the GPT never changes). The budget is the
# plain-copy figure of the L0 measurement (the clone path needs about 1.3 GB, a plain copy 3.6-4.0 GB); the reserve keeps the running
# macOS able to update; below LOW_AFTER bytes free after the install a warning is printed.
CONTAINER_BUDGET_BYTES = 4_000_000_000
CONTAINER_RESERVE_BYTES = 15 << 30
CONTAINER_LOW_AFTER_BYTES = 30_000_000_000
_STORE_RE = re.compile(r"^disk[0-9]+s([0-9]+)$")
_REF_RE = re.compile(r"^disk[0-9]+$")


def _plan_container(gpt: Gpt, slots, opts: dict) -> PartPlan:
    """No partition command at all: the plan carries the adopted area and log, the container the stub volumes go into, and the table
    it was made for (`before`). The container is the running group's; its physical store must be an APFS entry outside every
    install's area and log."""
    adopt = opts.get("adopt")
    if not adopt or not adopt.get("area"):
        raise PlanRefused("container placement needs an adopted install (its area and log): nothing else is supported")
    if opts.get("resize"):
        raise PlanRefused("container placement: a resize is not combined with it")
    prot = _protected(slots)
    for what, rng in (("area", adopt.get("area")), ("log", adopt.get("log"))):
        if rng is not None and tuple(rng) not in prot:
            raise PlanRefused("adopt: the %s %s is not that of an existing install's slot" % (what, tuple(rng)))
    c = opts.get("container")
    if not isinstance(c, dict) or not isinstance(c.get("ref"), str) or not _REF_RE.match(c["ref"]):
        raise PlanRefused("container placement: the running macOS's container is unknown")
    m = _STORE_RE.match(str(c.get("store", "")))
    if not m:
        raise PlanRefused("container placement: the container's physical store %r is not a partition of a disk" % (c.get("store"),))
    free = c.get("free")
    if not isinstance(free, int) or isinstance(free, bool) or free < 0:
        raise PlanRefused("container placement: the container's free space is unknown")
    order = sorted(gpt.entries, key=lambda e: e.first)  # diskutil numbers the partitions by position
    n = int(m.group(1))
    if not 1 <= n <= len(order):
        raise PlanRefused("container placement: %s is not an entry of this table" % c["store"])
    store = order[n - 1]
    if store.type_guid != tguid(APFS_T):
        raise PlanRefused("container placement: %s is not an APFS partition of this table" % c["store"])
    for pf, pl in prot:
        if not (store.last < pf or store.first > pl):
            raise PlanRefused("container placement: the container's store lies inside an install's area or log; refusing")
    budget = int(opts.get("container_budget", CONTAINER_BUDGET_BYTES))
    need = budget + CONTAINER_RESERVE_BYTES
    if free < need:
        raise PlanRefused("no-space: the container %s has %d bytes free; the stub needs %d (%d for the group plus a %d reserve for macOS updates)"
                          % (c["ref"], free, need, budget, CONTAINER_RESERVE_BYTES))
    warnings = []
    if free - budget < CONTAINER_LOW_AFTER_BYTES:
        warnings.append("low free space: about %d bytes would be left in %s after the install (macOS updates want %d)"
                        % (free - budget, c["ref"], CONTAINER_LOW_AFTER_BYTES))
    warnings.append("container placement: no partition is created or changed; the stub group is added inside %s" % c["ref"])
    before = {e.unique.hex(): e.raw.hex() for e in gpt.entries}
    guid = str(uuid.UUID(bytes_le=bytes(store.unique))).upper()
    return PartPlan([], [], None, tuple(adopt["area"]), tuple(adopt["log"]) if adopt.get("log") else None, None, before, warnings, prot,
                    gpt.lba, {"ref": c["ref"], "store_guid": guid, "free": free, "need": need})


def plan(gpt: Gpt, slots_of_existing_installs: List[dict], opts: dict) -> PartPlan:
    if opts.get("placement") == "container":
        return _plan_container(gpt, slots_of_existing_installs, opts)
    lba = gpt.lba
    mib = gpt.mib
    stub_b = _size("stub_bytes", opts["stub_bytes"])
    adopt = opts.get("adopt")  # {"area": (first, last), "log": (first, last) | None}: an existing install's, kept as it is
    stub_only = bool(opts.get("stub_only")) or bool(adopt)
    area_seq = []
    if not adopt:
        esp_b = _size("esp_bytes", opts.get("esp_bytes", 500_000_000), ESP_MIN_BYTES)
        area_seq = [("esp", TYPES["esp"], esp_b)]
    if not stub_only:
        area_seq += [("msr", TYPES["msr"], _size("msr_bytes", opts.get("msr_bytes", MSR_BYTES))),
                     ("basic", TYPES["basic"], _size("basic_bytes", opts["basic_bytes"], BASIC_MIN_BYTES)),
                     ("winre", TYPES["winre"], _size("winre_bytes", opts.get("winre_bytes", WINRE_BYTES)))]
    area_seq = [(n, tguid(t).hex(), b) for n, t, b in area_seq]
    if gpt.nsze * lba < 1 << 30:
        raise PlanRefused("geometry: disk implausibly small")
    ents = {e.unique.hex(): e for e in gpt.entries}
    before = {k: e.raw.hex() for k, e in ents.items()}

    # virtual table: optional resize of one user-chosen container
    virt = list(gpt.entries)
    steps: List[Step] = []
    rz = None
    prot = _protected(slots_of_existing_installs)
    if adopt:  # the adopted area and log must be exactly those of an install the caller read the slot of
        if opts.get("resize"):
            raise PlanRefused("adopt: a resize is not combined with adopting an existing install")
        if not adopt.get("area"):
            raise PlanRefused("adopt: no area to adopt")
        for what, rng in (("area", adopt.get("area")), ("log", adopt.get("log"))):
            if rng is not None and tuple(rng) not in prot:
                raise PlanRefused("adopt: the %s %s is not that of an existing install's slot" % (what, tuple(rng)))
    r = opts.get("resize")
    if r:
        guid = bytes.fromhex(r["container_guid"])
        e = ents.get(guid.hex())
        if e is None or e.type_guid != tguid(APFS_T):
            raise PlanRefused("resize: the chosen entry is not an APFS container of this disk")
        new_b = _size("resize.new_bytes", r["new_bytes"])
        min_b = _size("resize.min_bytes", r["min_bytes"])
        new_n = _lbas(new_b, lba)
        if new_b < min_b:
            raise PlanRefused("resize: %d bytes is below the container's -limits minimum %d" % (new_b, min_b))
        if new_n * lba <= 0 or e.first + new_n - 1 >= e.last:
            raise PlanRefused("resize: new size does not shrink the container")
        for pf, pl in prot:
            if not (e.last < pf or e.first > pl):
                raise PlanRefused("resize: the container is part of an existing install's area or log")
        new_last = e.first + new_n - 1
        nraw = bytearray(e.raw)
        nraw[40:48] = new_last.to_bytes(8, "little")
        virt = [Entry(x.index, bytes(nraw)) if x is e else x for x in virt]
        rz = {"container_guid": guid.hex(), "old_last": e.last, "new_last": new_last}
        steps.append(Step("resize", "resize", ("diskutil", "apfs", "resizeContainer", "{dev:%s}" % guid.hex(),
                                               "%dB" % (new_n * lba)), guid.hex(),
                          (e.type_guid.hex(), e.first, new_last)))
    vgpt = gptread.with_entries(gpt, virt)
    ends = {e.last + 1 for e in virt}
    raw_gaps = _subtract(gptread.free_gaps(vgpt), prot)
    # diskutil can only carve right after an existing entry: a gap that does not start where an entry ends is not reachable
    gaps = [g for g in raw_gaps if g[0] in ends]
    if not gaps:
        raise PlanRefused("no-space: no free gap outside the existing installs' areas and logs that starts right after an entry")
    want_log = not opts.get("no_log") and not adopt
    log_seq = [("log", tguid(TYPES["log"]).hex(), LOG_BYTES)]
    stub_seq = [("stub", tguid(APFS_T).hex(), stub_b)]
    al = None
    for with_log in ((True, False) if want_log else (False,)):
        for first_group in ("area", "stub"):
            order = [("area", area_seq), ("stub", stub_seq)] if area_seq else [("stub", stub_seq)]
            if first_group == "stub":
                order.reverse()
            al = _alloc(gaps, order + ([("log", log_seq)] if with_log else []), lba)
            if al is not None:
                break
        if al is not None:
            break
    if al is None:
        sizes = ", ".join("%d MiB" % ((g[1] - g[0] + 1) // mib) for g in gaps)
        if adopt:
            raise PlanRefused("no-fit: the stub (%d MiB) does not fit any free gap (%s); nothing else is created when adopting"
                              % (stub_b >> 20, sizes or "none"))
        raise PlanRefused("no-fit: stub %d MiB and area %d MiB do not fit the free gaps (%s)"
                          % (stub_b >> 20, sum(b for _, _, b in area_seq) >> 20, sizes or "none"))
    warnings = []
    parts = []
    sent = {}
    for key in ("stub", "area", "log"):
        if key not in al:
            continue
        for name, first, last, sb in al[key][0]:
            parts.append(Planned(name, tguid(TYPES[name]), first, last, lba))
            sent[name] = sb
    parts.sort(key=lambda p: p.first)
    stub_gap = al["stub"][1]
    if adopt:
        area = tuple(adopt["area"])
        log = tuple(adopt["log"]) if adopt.get("log") else None
    else:
        area = (al["area"][0][0][1], al["area"][0][-1][2])
        log = None
        if "log" in al:
            log = (al["log"][0][0][1], al["log"][0][0][2])
        elif want_log:
            warnings.append("no-log: no gap holds a 256 MiB log after the rest; installing without it")
    lo, hi = gptread.usable_range(gpt)
    taken = [(e.first, e.last) for e in virt]
    for p in parts:
        if p.first < lo or p.last > hi:
            raise PlanRefused("geometry: planned %s is outside the usable range" % p.name)
        if any(not (p.last < f or p.first > l) for f, l in taken + prot):
            raise PlanRefused("geometry: planned %s overlaps an existing entry" % p.name)
        taken.append((p.first, p.last))
    # add steps in LBA order, each anchored on the entry right before it; every one is checked against the start rule now
    known = [(e.last, ("guid", e.unique.hex())) for e in virt]
    table = [(e.first, e.last) for e in virt]
    for p in parts:
        prev = max((k for k in known if k[0] < p.first), default=None)
        if prev is None:
            raise PlanRefused("geometry: nothing precedes planned %s to anchor on" % p.name)
        anchor = "{dev:%s}" % prev[1][1] if prev[1][0] == "guid" else "{dev:@%s}" % prev[1][1]
        size = "%dB" % sent[p.name]
        if p.name == "stub":
            cmd = ("diskutil", "addPartition", anchor, "APFS", APFS_VOLUME_NAME, size)
        else:
            cmd = ("diskutil", "addPartition", anchor, "%" + TYPES[p.name] + "%", "%noformat%", size)
        try:
            check_placement(table, prot, prev[0], p.type_guid.hex(), sent[p.name], (p.first, p.last), lba, hi)
        except PlacementError as e:
            raise PlanRefused("geometry: %s: %s" % (p.name, e))
        steps.append(Step("add-" + p.name, "add", cmd, p.name, (p.type_guid.hex(), p.first, p.last)))
        if p.name == "esp":
            steps.append(Step("format-esp", "format", ("newfs_msdos", "-F", "32", "-v", "EFI", "/dev/r{dev:@esp}"), "esp"))
        known.append((p.last, ("planned", p.name)))
        table.append((p.first, p.last))
    for s in steps:
        for t in s.cmd:
            if re.match(r"^\d+[A-Za-z]+$", t) and not SIZE_RE.match(t):
                raise PlanRefused("size-units: %r is not a byte count" % t)
    return PartPlan(steps, parts, stub_gap, area, log, rz, before, warnings, prot, lba)


# ---- compare and simulate -------------------------------------------------------------------------------------

@dataclass
class Compare:
    ok: bool
    problems: List[str]
    added: List[bytes]
    order_changed: bool


def compare_apple(before: Gpt, after: Gpt, allowed_resize: Optional[bytes] = None,
                  expected_last: Optional[int] = None) -> Compare:
    """Every entry of `before`, keyed by unique GUID, must be byte-identical in `after`; only `allowed_resize` may change, and
    only its `last` (shrinking, to `expected_last` when given). New entries are listed; a table-order change is reported."""
    probs = []
    if (before.nsze, before.disk_guid) != (after.nsze, after.disk_guid):
        probs.append("disk geometry or disk GUID changed")
    a = {e.unique: e for e in after.entries}
    for e in before.entries:
        n = a.get(e.unique)
        if n is None:
            probs.append("entry %s (%s) removed" % (e.unique.hex(), e.name))
        elif n.raw == e.raw:
            continue
        elif e.unique == allowed_resize and n.raw[:40] == e.raw[:40] and n.raw[48:] == e.raw[48:]:
            if n.last >= e.last:
                probs.append("resized entry did not shrink")
            elif expected_last is not None and n.last != expected_last:
                probs.append("resized entry ends at %d, planned %d" % (n.last, expected_last))
        else:
            probs.append("entry %s (%s) changed" % (e.unique.hex(), e.name))
    bs = {e.unique for e in before.entries}
    added = [e.unique for e in after.entries if e.unique not in bs]
    ob = [e.unique for e in sorted(before.entries, key=lambda e: e.index) if e.unique in a]
    oa = [e.unique for e in sorted(after.entries, key=lambda e: e.index) if e.unique in bs]
    return Compare(not probs, probs, added, ob != oa)


def _synth_guid(name):
    return hashlib.sha256(b"openboot-planned-" + name.encode()).digest()[:16]


def simulate(gpt: Gpt, pp: PartPlan) -> Gpt:
    """The table the plan should produce (placeholder unique GUIDs; real ones are assigned by diskutil)."""
    g = gpt
    if pp.resize:
        rg = bytes.fromhex(pp.resize["container_guid"])
        ne = []
        for e in g.entries:
            if e.unique == rg:
                raw = bytearray(e.raw)
                raw[40:48] = pp.resize["new_last"].to_bytes(8, "little")
                e = Entry(e.index, bytes(raw))
            ne.append(e)
        g = gptread.with_entries(g, ne)
    for p in pp.parts:
        g = gptread.add_entry(g, G.entry(p.type_guid, _synth_guid(p.name), p.first, p.last, 0, NAMES[p.name]))
    return g


# ---- apply ------------------------------------------------------------------------------------------------------

def _find(g: Gpt, type_hex, first, last):
    for e in g.entries:
        if (e.type_guid.hex(), e.first, e.last) == (type_hex, first, last):
            return e
    return None


def _overlaps(g: Gpt, first, last, ignore=None):
    return [e for e in g.entries if e is not ignore and not (e.last < first or e.first > last)]


def _guarded(run, argv):
    """Run one disk command in its own session (a Ctrl-C in the terminal does not reach diskutil) and let it finish when
    SIGINT arrives meanwhile. Returns (result, interrupted)."""
    flag = []
    old = None
    try:
        old = signal.signal(signal.SIGINT, lambda *_: flag.append(1))
    except ValueError:  # not the main thread
        pass
    try:
        r = run(argv, capture_output=True, start_new_session=True)
    finally:
        if old is not None:
            signal.signal(signal.SIGINT, old)
    return r, bool(flag)


def apply(pp: PartPlan, read_gpt: Callable[[], Gpt], run=subprocess.run, resolve=None,
          done: Optional[set] = None, on_step: Optional[Callable[[str], None]] = None,
          record: Optional[Callable[[str, str], None]] = None, exact_types=None, whole: str = "disk0") -> Gpt:
    """Run the plan. Safe to call again after an interruption with the same stored plan: steps already visible in the GPT
    are skipped, anything else in the way stops the run. Returns the final GPT.

    `record(part name, raw entry hex)` must make the created partition's entry durable; it is called as soon as the entry
    is seen in the re-read table (also for one found at its planned type and LBAs from an interrupted earlier run) and
    always before the next command. A new entry that is not one of the plan's parts, or a part at the wrong LBAs, stops
    the run. `on_step(id)` is called after each finished step (durably remembers the format step)."""
    resolve = resolve or (lambda guid, size=None: devmap.resolve(guid, run, whole, size))
    done = done if done is not None else set()
    base = {bytes.fromhex(k): bytes.fromhex(v) for k, v in pp.before.items()}
    rz_guid = bytes.fromhex(pp.resize["container_guid"]) if pp.resize else None
    by_loc = {(p.type_guid.hex(), p.first, p.last): p for p in pp.parts}
    seen_raw = {}

    def check(g):
        a = {e.unique: e for e in g.entries}
        for u, raw in base.items():
            n = a.get(u)
            if n is None:
                raise ApplyError("existing entry %s disappeared" % u.hex())
            if n.raw != raw:
                if u == rz_guid and n.raw[:40] == raw[:40] and n.raw[48:] == raw[48:] and \
                        n.last in (pp.resize["new_last"], pp.resize["old_last"]):
                    continue
                raise ApplyError("existing entry %s changed" % u.hex())

    def sync(g):
        """The set of plan parts present in `g`; records each new one. Anything new that is not a plan part stops the run."""
        created = {}
        for e in g.entries:
            if e.unique in base:
                continue
            p = by_loc.get((e.type_guid.hex(), e.first, e.last))
            if p is None or p.name in created:
                raise ApplyError("unknown new partition %s (type %s, LBAs %d-%d) is not in the plan; inspect the disk or "
                                 "run `obinstall remove --stub-only`" % (e.unique.hex(), e.type_guid.hex(), e.first, e.last))
            created[p.name] = e
            if seen_raw.get(p.name) != e.raw:
                if record:
                    record(p.name, e.raw.hex())
                seen_raw[p.name] = e.raw
        return created

    g = read_gpt()
    check(g)
    created = sync(g)
    added = set(created)
    for s in pp.steps:
        if s.kind == "resize":
            e = g.by_unique(rz_guid)
            if e.last == pp.resize["new_last"]:
                continue
        elif s.kind == "add":
            if s.target in created:
                continue
            if _overlaps(g, s.expect[1], s.expect[2]):
                raise ApplyError("something else occupies the LBAs planned for %s" % s.target)
        elif s.kind == "format":
            if s.id in done:
                continue
            if s.target not in created:
                raise ApplyError("planned %s is not in the GPT yet" % s.target)

        def sub(tok):
            m = re.search(r"\{dev:(@?)([0-9a-f]+|[a-z]+)\}", tok)
            if not m:
                return tok
            if m.group(1):
                p = next(x for x in pp.parts if x.name == m.group(2))
                e = _find(g, p.type_guid.hex(), p.first, p.last)
                if e is None:
                    raise ApplyError("planned %s is not in the GPT yet" % p.name)
            else:
                e = g.by_unique(bytes.fromhex(m.group(2)))
                if e is None:
                    raise ApplyError("anchor %s is not in the GPT" % m.group(2))
            return tok.replace(m.group(0), resolve(e.unique, (e.last - e.first + 1) * g.lba))

        if s.kind == "add":
            # F1: assert the measured start rule on the table as it is right now
            m = re.search(r"\{dev:(@?)([0-9a-f]+|[a-z]+)\}", s.cmd[2])
            if m.group(1):
                pa = next(x for x in pp.parts if x.name == m.group(2))
                anchor = _find(g, pa.type_guid.hex(), pa.first, pa.last)
            else:
                anchor = g.by_unique(bytes.fromhex(m.group(2)))
            if anchor is None:
                raise ApplyError("anchor of %s is not in the GPT" % s.target)
            sent = int(s.cmd[-1][:-1])
            try:
                check_placement([(e.first, e.last) for e in g.entries], pp.protected, anchor.last, s.expect[0], sent,
                                s.expect[1:], g.lba, gptread.usable_range(g)[1], exact_types)
            except PlacementError as e:
                raise ApplyError("%s: %s" % (s.id, e))

        argv = [sub(t) for t in s.cmd]
        r, intr = _guarded(run, argv)
        if s.kind == "format":
            if r.returncode != 0:
                raise ApplyError("%s failed (rc %s)" % (s.id, r.returncode))
            done.add(s.id)
        else:
            # whatever the command did (also on failure), look at the table and record before anything else happens
            g = read_gpt()
            check(g)
            created = sync(g)
            if r.returncode != 0:
                raise ApplyError("%s failed (rc %s)" % (s.id, r.returncode))
            if s.kind == "resize":
                if g.by_unique(rz_guid).last != pp.resize["new_last"]:
                    raise ApplyError("resize ended at %d, planned %d" % (g.by_unique(rz_guid).last, pp.resize["new_last"]))
            else:
                added.add(s.target)
                if s.target not in created:
                    raise ApplyError("%s: the new entry is not at the planned LBAs %d-%d" % (s.id, s.expect[1], s.expect[2]))
                if set(created) != added:
                    raise ApplyError("%s: unexpected set of new entries %s" % (s.id, sorted(set(created) ^ added)))
        if on_step:
            on_step(s.id)
        if intr:
            raise ApplyInterrupted("interrupted after %s; the result is recorded, re-run to continue or remove --stub-only" % s.id)
        g = read_gpt() if s.kind == "format" else g
    final = read_gpt()
    check(final)
    sync(final)
    return final
