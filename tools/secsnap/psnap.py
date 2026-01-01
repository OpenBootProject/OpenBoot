#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""psnap.py - the host side of SECS6 P-SNAP (SECS6-DESIGN.md sections 1.2 and 3).  No M5, no device: it reads files.

  psnap.py A.bin B.bin [C.bin]   snapshots taken with `agxlog -S` (header 'PSNP' v1, core/agx_umag.h): per buffer identical or the changed qword ranges; for the UMA table a per-slot word diff; for
                                 the UMAL page list the ring analysis against the CANONICAL state computed from the header (no stored golden); then one verdict line.
  psnap.py --lines x.txt         the per-job lines of `agxlog -x` ("agx: psnap: ..." two lines per event): a transition table per (path, ctx), the changes not bracketed by a job, the guard column.
  both together                  the verdict is the stricter of the two.
  --ring N                       ring entries for the lines mode (default 0x10000 = AGX_KSM_UMA_RING_ENTRIES; the snapshots carry their own)

Verdicts (SECS6-DESIGN section 3):
  STATIC           UMA, UMAL and the block list equal the canonical initial state in every snapshot (and no line moves)
  RING             only word 1 of the slots and ring entries change, every guard rule holds, the idle state equals the one before it   -> UmaGuard mode 1, then 2
  NOTDRAINED       some state has (tail - head) mod R != pages: pages are outstanding between jobs                                    -> UmaPerCtx trial, guard stays at mode 1
  IDLE-WRITER      the structures change with no job of ours in flight (C != B, or two idle lines differ), or words 0 / 2..7 change   -> no repair, residual into SECDEF
  PREDICATE-WRONG  a rule fails on a state with no tamper (rule number and index named)                                               -> fix the rule first
Exit code 0 when a verdict was reached, 2 on a usage / file error."""
import re
import struct
import sys

HDR = struct.Struct("<IIII QQ IIII IIII QQQ IIIII 20s")  # 128 bytes, core/agx_umag.h struct agx_psnap_hdr
BUF = struct.Struct("<IIQQQQ")                          # struct agx_psnap_buf, 40 bytes
MAGIC = 0x504E5350
ADDR_MASK = 0xfffffffff000
assert HDR.size == 128 and BUF.size == 40

SEV = ["STATIC", "RING", "NOTDRAINED", "IDLE-WRITER", "PREDICATE-WRONG"]  # increasing severity


class Snap:
    def __init__(self, path):
        data = open(path, "rb").read()
        if len(data) < HDR.size:
            raise ValueError("%s: shorter than the header" % path)
        f = HDR.unpack_from(data, 0)
        (self.magic, self.ver, self.hdr_bytes, self.total, self.ticks, self.tick_hz, self.seq, self.jobs, self.faults, self.last_ctx,
         self.pages, self.ring, self.blocks, self.nbuf, self.umab, self.reg14000, self.reg14010,
         self.id_uma, self.id_umal, self.id_pbd, self.id_ctx, self.id_hwm, _) = f
        if self.magic != MAGIC or self.ver != 1:
            raise ValueError("%s: not a PSNP v1 file" % path)
        if self.total != len(data):
            raise ValueError("%s: header says %d bytes, file has %d" % (path, self.total, len(data)))
        self.path = path
        self.buf = {}
        for i in range(self.nbuf):
            bid, taken, gpu, fwva, nbytes, off = BUF.unpack_from(data, HDR.size + i * BUF.size)
            self.buf[bid] = dict(id=bid, taken=taken, gpu=gpu, fwva=fwva, bytes=nbytes, data=data[off:off + taken])
        for need, nm in ((self.id_uma, "UMA"), (self.id_umal, "UMAL")):
            if need not in self.buf:
                raise ValueError("%s: no %s buffer in the file" % (path, nm))

    def qwords(self, bid):
        d = self.buf[bid]["data"]
        return list(struct.unpack("<%dQ" % (len(d) // 8), d[: len(d) // 8 * 8]))

    # ---- the canonical state (what agx_ksm_alloc built: agx_uma_state_filled + agx_uma_state_ring + agx_uma_desc_load) ----
    def geom(self):
        umal = self.buf[self.id_umal]
        list_bytes = umal["taken"] - 0x4000
        block_bytes = self.pages // self.blocks * 4096
        return dict(list_gpu=umal["gpu"], list_bytes=list_bytes, blk_gpu=umal["gpu"] + list_bytes, block_bytes=block_bytes, blk_qw=0x4000 // 8)

    def canon_slot(self, head=0):
        g = self.geom()
        return [g["list_gpu"] >> 7, ((head + self.pages) % self.ring) << 32 | head, self.ring << 32 | self.pages, 0,
                (g["block_bytes"] >> 12) << 44 | g["blk_gpu"] >> 6, self.blocks, 0, self.blocks << 0]

    def canon(self, j):
        return (self.umab + (j << 12)) & ADDR_MASK

    def parts(self):
        """(table, ring, blocklist) as qword lists"""
        g = self.geom()
        um = self.qwords(self.id_umal)
        n = g["list_bytes"] // 8
        return self.qwords(self.id_uma), um[:n], um[n:n + g["blk_qw"]]

    def rules(self):
        """the guard predicate of SECS6-DESIGN 2.2: (rule, at, value) of the first failure, or None"""
        tab, ring, blk = self.parts()
        P, R = self.pages, self.ring
        gold = self.canon_slot() + self.canon_slot()
        heads = []
        for s in range(2):
            for w in range(8):
                if w != 1 and tab[s * 8 + w] != gold[s * 8 + w]:
                    return (1, s * 8 + w, tab[s * 8 + w])
        for i in range(16, len(tab)):
            if tab[i]:
                return (1, i, tab[i])
        # SECNEXT (same rule as core/agx_umag.h; R10 captures P203-SEC run-sec + P204-SEC S1, 961 events with h1 0 t1 8000): slot 1's word 1 must stay at its init value (head 0, tail P % R)
        if tab[9] != (P % R) << 32:
            return (1, 9, tab[9])
        for s in range(2):
            w1 = tab[s * 8 + 1]
            h, t = w1 & 0xffffffff, w1 >> 32
            if h >= R or t >= R or (t + R - h) % R != P % R:
                return (2, s * 8 + 1, w1)
            heads.append(h)
        for n, v in enumerate(blk):
            want = (self.umab + n * self.geom()["block_bytes"]) & ADDR_MASK if n < self.blocks else 0
            if v != want:
                return (3, n, v)
        base = self.umab & ADDR_MASK
        for i, v in enumerate(ring):
            if v and (v & 0xfff or v < base or ((v - base) >> 12) >= P):
                return (4, i, v)
        # SECS6B / SECNEXT: slot 1 is held at its init word above, so only slot 0's window exists
        heads = heads[:1]
        for h in sorted(set(heads)):
            seen = set()
            for i in range(P):
                at = (h + i) % R
                v = ring[at]
                j = (v - base) >> 12 if v >= base else -1
                if v == 0 or j < 0 or j >= P or j in seen:
                    return (5, at, v)
                seen.add(j)
        return None

    def is_initial(self):
        tab, ring, blk = self.parts()
        gold = self.canon_slot() + self.canon_slot()
        if tab[:16] != gold or any(tab[16:]):
            return False
        want = [self.canon(j) for j in range(self.pages)] + [0] * (self.ring - self.pages)
        return ring == want and self.rules() is None


def ranges(a, b):
    """changed index ranges between two equal-length qword lists"""
    out, i, n = [], 0, min(len(a), len(b))
    while i < n:
        if a[i] != b[i]:
            j = i
            while j + 1 < n and a[j + 1] != b[j + 1]:
                j += 1
            out.append((i, j))
            i = j + 1
        else:
            i += 1
    return out


def diff_snaps(x, y, name):
    """prints the differences x -> y; returns (const_words_changed, ring_changed, other_changed)"""
    const_changed = ring_changed = other = False
    print("  %s:" % name)
    tx, rx, bx = x.parts()
    ty, ry, by = y.parts()
    if tx == ty:
        print("    UMA     identical")
    else:
        for s in range(len(tx) // 8):
            for w in range(8):
                i = s * 8 + w
                if tx[i] != ty[i]:
                    print("    UMA     slot %d word %d: %016x -> %016x%s" % (s, w, tx[i], ty[i], "" if w == 1 and s < 2 else "   (not head/tail)"))
                    if not (w == 1 and s < 2):
                        const_changed = True
    if rx == ry:
        print("    UMAL    ring identical")
    else:
        r = ranges(rx, ry)
        ring_changed = True
        print("    UMAL    ring: %d changed range(s): %s%s" % (len(r), ", ".join("[%d..%d]" % t for t in r[:6]), " ..." if len(r) > 6 else ""))
    if bx != by:
        print("    UMAL    block list changed: %s" % ranges(bx, by)[:4])
        const_changed = True
    for bid, nm in ((x.id_pbd, "PBD"), (x.id_ctx, "CTX"), (x.id_hwm, "HWM")):
        if bid in x.buf and bid in y.buf:
            if x.buf[bid]["data"] == y.buf[bid]["data"]:
                print("    %-7s identical" % nm)
            else:
                r = ranges(x.qwords(bid), y.qwords(bid))
                print("    %-7s changed (%d range(s), first %s)   [reported, not acted on]" % (nm, len(r), r[0] if r else None))
    return const_changed, ring_changed, other


def snapshots(paths):
    snaps = [Snap(p) for p in paths]
    verdict = "STATIC"
    for k, s in enumerate(snaps):
        tag = "ABC"[k] if k < 3 else str(k)
        tab, ring, blk = s.parts()
        r = s.rules()
        w1 = [tab[1], tab[9]]
        print("snapshot %s: %s  pages 0x%x ring 0x%x blocks %d umab 0x%x jobs %d faults %d reg14000 0x%x reg14010 0x%x" % (tag, s.path, s.pages, s.ring, s.blocks, s.umab, s.jobs, s.faults, s.reg14000, s.reg14010))
        print("  slot0 word1 0x%016x (head 0x%x tail 0x%x)  slot1 word1 0x%016x  canonical-initial: %s  guard rules: %s" % (
            w1[0], w1[0] & 0xffffffff, w1[0] >> 32, w1[1], s.is_initial(), "all hold" if r is None else "rule %d fails at %d value 0x%x" % r))
        if r is not None and k > 0 and snaps[k - 1].rules() == r:
            print("  -> the same failure as the previous snapshot (carried, judged there)")
        elif r is not None:
            if r[0] == 2:
                verdict = max(verdict, "NOTDRAINED", key=SEV.index)
                print("  -> (tail - head) mod R != pages: pages are outstanding in this state")
            elif r[0] == 1 and k > 0 and (snaps[k - 1].rules() or (0,))[0] != 1:
                verdict = max(verdict, "IDLE-WRITER", key=SEV.index)  # a word that must never change changed between two snapshots: somebody wrote it
                print("  -> a descriptor word / slot the rules hold constant changed since the previous snapshot")
            else:
                verdict = max(verdict, "PREDICATE-WRONG", key=SEV.index)
        elif not s.is_initial():
            verdict = max(verdict, "RING", key=SEV.index)
    for a, b in zip(snaps, snaps[1:]):
        const_changed, ring_changed, _ = diff_snaps(a, b, "%s -> %s" % (a.path, b.path))
        if const_changed:
            verdict = max(verdict, "IDLE-WRITER", key=SEV.index)
            print("  -> words 0 / 2..7, a later slot or the block list changed: a writer other than the ring traffic")
    if len(snaps) >= 3:
        # B and C are 60 s apart with no submission of ours in between: any change is an idle writer
        b, c = snaps[1], snaps[2]
        if b.parts() != c.parts():
            verdict = max(verdict, "IDLE-WRITER", key=SEV.index)
            print("  -> C differs from B with no job in between: IDLE-WRITER")
    return verdict


LINE_A = re.compile(r"agx: psnap: n (\d+) when (\w+) path (\w) ctx (\d+) job (\d+) faults (\d+) \| u0 ((?:[0-9a-f]{16} ?){8}) \| g (\d) bad (\d+) at (-?\d+) v ([0-9a-f]{16})")
LINE_B = re.compile(r"agx: psnap: n (\d+) \| u1 ((?:[0-9a-f]{16} ?){8}) \| h0 ([0-9a-f]+) t0 ([0-9a-f]+) h1 ([0-9a-f]+) t1 ([0-9a-f]+) \| ring ([0-9a-f]+) blk ([0-9a-f]+) tab ([0-9a-f]+) pbd ([0-9a-f]+) cx ([0-9a-f]+) hwm ([0-9a-f]+)")


def parse_lines(path):
    ev, pend = [], {}
    for ln in open(path, errors="replace"):
        m = LINE_A.search(ln)
        if m:
            pend[int(m.group(1))] = m
            continue
        m = LINE_B.search(ln)
        if m and int(m.group(1)) in pend:
            a = pend.pop(int(m.group(1)))
            u0 = tuple(int(x, 16) for x in a.group(7).split())
            u1 = tuple(int(x, 16) for x in m.group(2).split())
            ev.append(dict(n=int(a.group(1)), when=a.group(2), path=a.group(3), ctx=int(a.group(4)), job=int(a.group(5)), faults=int(a.group(6)), u0=u0, u1=u1,
                           g=int(a.group(8)), bad=int(a.group(9)), at=int(a.group(10)), v=int(a.group(11), 16),
                           h0=int(m.group(3), 16), t0=int(m.group(4), 16), h1=int(m.group(5), 16), t1=int(m.group(6), 16),
                           dig=tuple(int(m.group(i), 16) for i in range(7, 13))))
    return ev


def lines(path, ring):
    ev = parse_lines(path)
    if not ev:
        raise ValueError("%s: no psnap lines" % path)
    verdict = "STATIC"
    print("%d psnap events in %s" % (len(ev), path))
    gbad = [e for e in ev if e["g"] == 0]
    for e in gbad[:5]:
        print("  g=0 line n %d (%s %s ctx %d job %d): rule %d at %d value 0x%x" % (e["n"], e["when"], e["path"], e["ctx"], e["job"], e["bad"], e["at"], e["v"]))
    pages = None
    notdrained = False
    for e in ev:
        for h, t in ((e["h0"], e["t0"]), (e["h1"], e["t1"])):
            d = (t + ring - h) % ring
            if pages is None:
                pages = d
            elif d != pages:
                notdrained = True
    # words 0 and 2..7 never change (guard rule 1) and the first event is the reference
    w0 = ev[0]["u0"]
    constchg = any(any(e["u0"][i] != w0[i] for i in (0, 2, 3, 4, 5, 6, 7)) or any(e["u1"][i] != ev[0]["u1"][i] for i in (0, 2, 3, 4, 5, 6, 7)) for e in ev)
    # transition table: per (path, ctx), how the head moved inside a job (before -> after) and after it (after -> the next before)
    tab, last_after = {}, None
    open_job = {}
    for e in ev:
        key = (e["path"], e["ctx"])
        row = tab.setdefault(key, dict(jobs=0, in_job=set(), post=set(), digs=set()))
        if e["when"] == "before":
            if last_after is not None:
                tab.setdefault(last_after[0], dict(jobs=0, in_job=set(), post=set(), digs=set()))["post"].add((e["h0"] - last_after[1]) % ring)
            open_job[key] = e
        elif e["when"] == "after":
            b = open_job.pop(key, None)
            row["jobs"] += 1
            if b is not None:
                row["in_job"].add((e["h0"] - b["h0"]) % ring)
            last_after = (key, e["h0"])
    print("  %-6s %-5s %5s  %-26s %s" % ("path", "ctx", "jobs", "head moved inside a job", "head moved after it (before the next job)"))
    for (p, c), r in sorted(tab.items()):
        print("  %-6s %-5d %5d  %-26s %s" % (p, c, r["jobs"], ",".join("0x%x" % x for x in sorted(r["in_job"])[:6]) or "-", ",".join("0x%x" % x for x in sorted(r["post"])[:6]) or "-"))
    # an idle line that differs from the previous idle line with no job line between them
    idle_changes, prev, jobs_since = 0, None, False
    for e in ev:
        if e["when"] != "idle":
            jobs_since = True
            continue
        if prev is not None and not jobs_since and (e["u0"], e["u1"], e["dig"][:3]) != (prev["u0"], prev["u1"], prev["dig"][:3]):
            idle_changes += 1
        prev, jobs_since = e, False
    print("  idle lines that changed with no job between: %d" % idle_changes)
    if gbad:
        verdict = "PREDICATE-WRONG"
    elif notdrained:
        verdict = "NOTDRAINED"
    elif constchg or idle_changes:
        verdict = "IDLE-WRITER"
    elif any(e["u0"][1] != w0[1] or e["dig"][0] != ev[0]["dig"][0] for e in ev):
        verdict = "RING"
    return verdict


def main(argv):
    ring, snaps, lf, i = 0x10000, [], None, 1
    while i < len(argv):
        if argv[i] == "--lines" and i + 1 < len(argv):
            lf = argv[i + 1]
            i += 2
        elif argv[i] == "--ring" and i + 1 < len(argv):
            ring = int(argv[i + 1], 0)
            i += 2
        elif argv[i].startswith("-"):
            print(__doc__)
            return 2
        else:
            snaps.append(argv[i])
            i += 1
    if not snaps and lf is None:
        print(__doc__)
        return 2
    try:
        v = "STATIC"
        if snaps:
            v = max(v, snapshots(snaps), key=SEV.index)
        if lf is not None:
            v = max(v, lines(lf, ring), key=SEV.index)
    except (ValueError, OSError, struct.error) as e:
        print("psnap.py: %s" % e, file=sys.stderr)
        return 2
    print("VERDICT: %s" % v)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
