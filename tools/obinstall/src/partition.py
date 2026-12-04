# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Multi-gap partition planner for installer stage 1 (everything in bytes and LBAs, nothing is run by `plan`).

The stub container and the Windows area may sit in different gaps; the area is contiguous (ESP + MSR + Basic + WinRE, or
the ESP alone with stub_only). Gaps touching an existing install's area or log are never used. `apply` runs a plan with
every device resolved from the partition GUID right before its command, re-reads the GPT after each command and checks
the planned first/last LBA; it resumes an interrupted run from the stored plan.
"""
import hashlib
import re
import subprocess
from dataclasses import dataclass, field
from typing import Callable, Dict, List, Optional, Tuple

import devmap
import gptread
from gptread import Entry, Gpt, LBA, MIB_LBAS

G = gptread.G
ESP_T = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"
MSR_T = "E3C9E316-0B5C-4DB8-817D-F92DF00215AE"
BASIC_T = "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7"
WINRE_T = "DE94BBA4-06D1-4D40-A16A-BFD50179D6AC"
APFS_T = "7C3457EF-0000-11AA-AA11-00306543ECAC"
TYPES = {"stub": APFS_T, "esp": ESP_T, "msr": MSR_T, "basic": BASIC_T, "winre": WINRE_T, "log": BASIC_T}
NAMES = {"stub": "OpenBoot", "esp": "EFI", "msr": "", "basic": "", "winre": "", "log": "OBLLLOG"}
LOG_BYTES = 256 << 20
MSR_BYTES = 16 << 20
WINRE_BYTES = 1 << 30
SIZE_RE = re.compile(r"^\d+B$")


class PlanRefused(Exception):
    pass


class ApplyError(Exception):
    pass


def tguid(s):
    return G.guid_bytes(s)


def _size(name, v, minimum=MIB_LBAS * LBA):
    if isinstance(v, bool) or not isinstance(v, int):
        raise PlanRefused("size-units: %s must be an integer number of bytes, got %r" % (name, v))
    if v < minimum:
        raise PlanRefused("size-units: %s = %d bytes is below 1 MiB; sizes are bytes (not GB or GiB counts)" % (name, v))
    return v


def _lbas(nbytes):
    """Bytes -> LBAs rounded up to 1 MiB."""
    return (nbytes + (1 << 20) - 1) // (1 << 20) * MIB_LBAS


@dataclass(frozen=True)
class Planned:
    name: str
    type_guid: bytes
    first: int
    last: int

    @property
    def nbytes(self):
        return (self.last - self.first + 1) * LBA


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

    def to_dict(self):
        return {"steps": [[s.id, s.kind, list(s.cmd), s.target, list(s.expect) if s.expect else None] for s in self.steps],
                "parts": [[p.name, p.type_guid.hex(), p.first, p.last] for p in self.parts],
                "stub_gap": self.stub_gap, "area": self.area, "log": self.log, "resize": self.resize,
                "before": self.before, "warnings": self.warnings}

    @staticmethod
    def from_dict(d):
        return PartPlan([Step(s[0], s[1], tuple(s[2]), s[3], tuple(s[4]) if s[4] else None) for s in d["steps"]],
                        [Planned(p[0], bytes.fromhex(p[1]), p[2], p[3]) for p in d["parts"]],
                        tuple(d["stub_gap"]) if d["stub_gap"] else None, tuple(d["area"]) if d["area"] else None,
                        tuple(d["log"]) if d["log"] else None, d["resize"], d["before"], list(d["warnings"]))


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
        for a, b in pieces:
            aa = (a + MIB_LBAS - 1) // MIB_LBAS * MIB_LBAS
            bb = (b + 1) // MIB_LBAS * MIB_LBAS - 1
            if bb >= aa:
                out.append((aa, bb))
    return out


def _take(gaps, n):
    """Best fit: the smallest gap with n LBAs (lowest first on a tie). Returns (start, remaining gaps) or None."""
    fits = [g for g in gaps if g[1] - g[0] + 1 >= n]
    if not fits:
        return None
    g = min(fits, key=lambda g: (g[1] - g[0], g[0]))
    rest = [x for x in gaps if x != g]
    if g[0] + n <= g[1]:
        rest.append((g[0] + n, g[1]))
    return g[0], g, sorted(rest)


def _alloc(gaps, stub_n, area_ns, want_log):
    """area_ns: list of (name, nlbas) placed contiguously. Returns (stub_first, stub_gap, area_first, log_first, why)."""
    area_total = sum(n for _, n in area_ns)
    for order in ("area", "stub"):
        g = list(gaps)
        res = {}
        ok = True
        for what in (("area", "stub") if order == "area" else ("stub", "area")):
            n = area_total if what == "area" else stub_n
            if what == "area" and not area_ns:
                continue
            t = _take(g, n)
            if t is None:
                ok = False
                break
            res[what] = t[0]
            if what == "stub":
                res["stub_gap"] = t[1]
            g = t[2]
        if not ok:
            continue
        log = None
        if want_log:
            t = _take(g, LOG_BYTES // LBA)
            if t:
                log = t[0]
        return res.get("stub"), res.get("stub_gap"), res.get("area"), log
    return None


def plan(gpt: Gpt, slots_of_existing_installs: List[dict], opts: dict) -> PartPlan:
    stub_b = _size("stub_bytes", opts["stub_bytes"])
    stub_only = bool(opts.get("stub_only"))
    esp_b = _size("esp_bytes", opts.get("esp_bytes", 500_000_000))
    area_ns = [("esp", _lbas(esp_b))]
    if not stub_only:
        area_ns += [("msr", _lbas(_size("msr_bytes", opts.get("msr_bytes", MSR_BYTES)))),
                    ("basic", _lbas(_size("basic_bytes", opts["basic_bytes"]))),
                    ("winre", _lbas(_size("winre_bytes", opts.get("winre_bytes", WINRE_BYTES))))]
    stub_n = _lbas(stub_b)
    if gpt.nsze * LBA < 1 << 30:
        raise PlanRefused("geometry: disk implausibly small")
    ents = {e.unique.hex(): e for e in gpt.entries}
    before = {k: e.raw.hex() for k, e in ents.items()}

    # virtual table: optional resize of one user-chosen container
    virt = list(gpt.entries)
    steps: List[Step] = []
    rz = None
    prot = _protected(slots_of_existing_installs)
    r = opts.get("resize")
    if r:
        guid = bytes.fromhex(r["container_guid"])
        e = ents.get(guid.hex())
        if e is None or e.type_guid != tguid(APFS_T):
            raise PlanRefused("resize: the chosen entry is not an APFS container of this disk")
        new_b = _size("resize.new_bytes", r["new_bytes"])
        min_b = _size("resize.min_bytes", r["min_bytes"])
        new_n = _lbas(new_b)
        if new_b < min_b:
            raise PlanRefused("resize: %d bytes is below the container's -limits minimum %d" % (new_b, min_b))
        if new_n * LBA <= 0 or e.first + new_n - 1 >= e.last:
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
                                               "%dB" % (new_n * LBA)), guid.hex(),
                          (e.type_guid.hex(), e.first, new_last)))
    vgpt = gptread.with_entries(gpt, virt)
    gaps = _subtract(gptread.free_gaps(vgpt), prot)
    if not gaps:
        raise PlanRefused("no-space: no free gap outside the existing installs' areas and logs")
    want_log = not opts.get("no_log")
    al = _alloc(gaps, stub_n, area_ns, want_log)
    if al is None:
        sizes = ", ".join("%d MiB" % ((g[1] - g[0] + 1) // MIB_LBAS) for g in gaps)
        raise PlanRefused("no-fit: stub %d MiB and area %d MiB do not fit the free gaps (%s)"
                          % (stub_n // MIB_LBAS, sum(n for _, n in area_ns) // MIB_LBAS, sizes or "none"))
    stub_first, stub_gap, area_first, log_first = al
    warnings = []
    parts = [Planned("stub", tguid(APFS_T), stub_first, stub_first + stub_n - 1)]
    cur = area_first
    for name, n in area_ns:
        parts.append(Planned(name, tguid(TYPES[name]), cur, cur + n - 1))
        cur += n
    area = (area_first, cur - 1)
    log = None
    if log_first is not None:
        log = (log_first, log_first + LOG_BYTES // LBA - 1)
        parts.append(Planned("log", tguid(TYPES["log"]), *log))
    elif want_log:
        warnings.append("no-log: no gap holds a 256 MiB log after the rest; installing without it")
    lo, hi = gptread.usable_range(gpt)
    taken = [(e.first, e.last) for e in virt]
    for p in parts:
        if p.first < lo or p.last > hi or p.first % MIB_LBAS or (p.last + 1) % MIB_LBAS:
            raise PlanRefused("geometry: planned %s is outside the usable range or unaligned" % p.name)
        if any(not (p.last < f or p.first > l) for f, l in taken + prot):
            raise PlanRefused("geometry: planned %s overlaps an existing entry" % p.name)
        taken.append((p.first, p.last))
    # add steps in LBA order, each anchored on the entry right before it
    known = [(e.last, ("guid", e.unique.hex())) for e in virt]
    for p in sorted(parts, key=lambda p: p.first):
        prev = max((k for k in known if k[0] < p.first), default=None)
        if prev is None:
            raise PlanRefused("geometry: nothing precedes planned %s to anchor on" % p.name)
        anchor = "{dev:%s}" % prev[1][1] if prev[1][0] == "guid" else "{dev:@%s}" % prev[1][1]
        size = "%dB" % p.nbytes
        if p.name == "stub":
            cmd = ("diskutil", "addPartition", anchor, "APFS", NAMES["stub"], size)
        else:
            cmd = ("diskutil", "addPartition", anchor, "%" + TYPES[p.name] + "%", "%noformat%", size)
        steps.append(Step("add-" + p.name, "add", cmd, p.name, (p.type_guid.hex(), p.first, p.last)))
        if p.name == "esp":
            steps.append(Step("format-esp", "format", ("newfs_msdos", "-F", "32", "-v", "EFI", "/dev/r{dev:@esp}"), "esp"))
        known.append((p.last, ("planned", p.name)))
    for s in steps:
        for t in s.cmd:
            if re.match(r"^\d+[A-Za-z]+$", t) and not SIZE_RE.match(t):
                raise PlanRefused("size-units: %r is not a byte count" % t)
    return PartPlan(steps, parts, stub_gap, area, log, rz, before, warnings)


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


def apply(pp: PartPlan, read_gpt: Callable[[], Gpt], run=subprocess.run, resolve=None,
          done: Optional[set] = None, on_step: Optional[Callable[[str], None]] = None) -> Gpt:
    """Run the plan. Safe to call again after an interruption with the same stored plan: steps already visible in the GPT
    are skipped, anything else in the way stops the run. Returns the final GPT."""
    resolve = resolve or (lambda guid: devmap.resolve(guid, run))
    done = done if done is not None else set()
    start = read_gpt()
    # the stored 'before' table is the baseline for the "nothing else changed" check
    base = {bytes.fromhex(k): bytes.fromhex(v) for k, v in pp.before.items()}
    rz_guid = bytes.fromhex(pp.resize["container_guid"]) if pp.resize else None

    def check(g, final_step_ok=True):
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

    g = start
    check(g)
    for s in pp.steps:
        if s.kind == "resize":
            e = g.by_unique(rz_guid)
            if e.last == pp.resize["new_last"]:
                continue
        elif s.kind == "add":
            if _find(g, *s.expect):
                continue
            if _overlaps(g, s.expect[1], s.expect[2]):
                raise ApplyError("something else occupies the LBAs planned for %s" % s.target)
        elif s.kind == "format":
            if s.id in done:
                continue

        def sub(tok):
            m = re.search(r"\{dev:(@?)([0-9a-f]+|[a-z]+)\}", tok)
            if not m:
                return tok
            if m.group(1):
                p = next(x for x in pp.parts if x.name == m.group(2))
                e = _find(g, p.type_guid.hex(), p.first, p.last)
                if e is None:
                    raise ApplyError("planned %s is not in the GPT yet" % p.name)
                guid = e.unique
            else:
                guid = bytes.fromhex(m.group(2))
                if g.by_unique(guid) is None:
                    raise ApplyError("anchor %s is not in the GPT" % guid.hex())
            return tok.replace(m.group(0), resolve(guid))

        argv = [sub(t) for t in s.cmd]
        r = run(argv, capture_output=True)
        if r.returncode != 0:
            raise ApplyError("%s failed (rc %s)" % (s.id, r.returncode))
        if s.kind == "format":
            done.add(s.id)
        else:
            g = read_gpt()
            check(g)
            if s.kind == "resize":
                if g.by_unique(rz_guid).last != pp.resize["new_last"]:
                    raise ApplyError("resize ended at %d, planned %d" % (g.by_unique(rz_guid).last, pp.resize["new_last"]))
            elif not _find(g, *s.expect):
                raise ApplyError("%s: the new entry is not at the planned LBAs %d-%d" % (s.id, s.expect[1], s.expect[2]))
        if on_step:
            on_step(s.id)
        g = read_gpt() if s.kind == "format" else g
    final = read_gpt()
    check(final)
    return final
