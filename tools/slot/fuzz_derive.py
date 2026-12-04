#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Property fuzzer for the derive model (no C driver yet): random layouts, hostile mutations, invariants.

usage: fuzz_derive.py --cases N --seed S
       fuzz_derive.py --cases N --seed S --drv <build/derive_drv>   (differential against the C: obslot_parse, gpt_read and derive_window)
Final line: fuzz_derive: N cases, 0 violations, properties ok
With --drv: fuzz_derive: N cases, 0 disagreements, properties ok
Properties: a window is inside the slot area; no live entry outside the area intersects it; every live entry
touching the area is Windows-typed and wholly inside; the Apple set equals the slot's verbatim set; an empty or
read-only slot never gives a window; the unmutated layout always gives a window.
"""
import argparse
import functools
import os
import random
import struct
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import derive  # noqa: E402
import gptmodel as G  # noqa: E402
import obslot as O  # noqa: E402

NSZE = 244140625


def layout(rng):
    """Apple entries first, a Windows area, optionally our log entry after it."""
    ents = []
    n = 6
    for i in range(rng.randint(2, 5)):
        sz = rng.randint(1000, 5_000_000)
        t = rng.choice([G.T_APFS, G.T_APFS_ISC, G.T_RECOVERY, G.T_ESP])  # an ESP outside the area, sealed with the Apple set, never changes the verdict (R6 is gone)
        ents.append(G.entry(t, G.uid(100 + i), n, n + sz - 1, 0, "apple%d" % i))
        n += sz
    af = n + rng.randint(0, 100)
    pos = af + 10
    win = []
    if rng.random() < 0.9:
        win.append(G.entry(G.T_ESP, G.uid(1), pos, pos + 127999, 0, "ESP"))
        pos += 128000
    for i, t in enumerate([G.T_MSR, G.T_BASIC, G.T_WINRE][:rng.randint(0, 3)]):
        sz = rng.randint(1000, 1_000_000)
        win.append(G.entry(t, G.uid(2 + i), pos, pos + sz - 1))
        pos += sz
    al = pos + rng.randint(0, 1_000_000)
    log = []
    slot_log = {"log_guid": G.uid(900), "log_first": 0, "log_last": 0}
    if rng.random() < 0.5:
        lf = al + 1000
        log = [G.entry(G.T_LOG, G.uid(900), lf, lf + 1023, 0, "OBLLLOG")]
        slot_log.update(log_first=lf, log_last=lf + 1023)
    elif True:
        slot_log = {"log_guid": G.uid(901), "log_first": 0, "log_last": 0}
    view = G.build(ents + win + log, NSZE)
    geo = G.Geometry(NSZE)
    slot = dict(empty=False, mode=2, vgid=b"\x31" * 16, disk_guid=b"\x77" * 16, nsze=NSZE, lba_bytes=4096,
                nguid=geo.nguid, eui64=geo.eui64, area_first=af, area_last=al, apple_entries=list(ents), **slot_log)
    if rng.random() < 0.5:  # a version 2 slot: pinned N1 digest and ESP (the parser takes both versions; the window verdict ignores them)
        slot.update(version=2, n1_size=rng.randint(1, 1 << 20), n1_sha256=bytes(rng.randrange(1, 256) for _ in range(32)),
                    esp_guid=bytes(rng.randrange(1, 256) for _ in range(16)))
    return slot, view, geo, ents + win + log


def flip(rng, b):
    if not b:
        return b
    b = bytearray(b)
    for _ in range(rng.randint(1, 3)):
        b[rng.randrange(len(b))] ^= 1 << rng.randrange(8)
    return bytes(b)


def mutate(rng, slot, view, geo):
    s = dict(slot)
    s["apple_entries"] = list(slot["apple_entries"])
    v = G.GptView(view.pri_hdr, view.pri_entries, view.bak_hdr, view.bak_entries)
    g = G.Geometry(geo.nsze, geo.lba_bytes, geo.nn, geo.nguid, geo.eui64, geo.nsid)
    k = rng.randrange(9)
    if k == 0:
        v.pri_entries = flip(rng, v.pri_entries)
    elif k == 1:
        v.bak_entries = flip(rng, v.bak_entries)
    elif k == 2:
        v.pri_hdr = flip(rng, v.pri_hdr[:96]) + v.pri_hdr[96:]
    elif k == 3:
        v.bak_hdr = flip(rng, v.bak_hdr[:96]) + v.bak_hdr[96:]
    elif k == 4 and s["apple_entries"]:
        i = rng.randrange(len(s["apple_entries"]))
        s["apple_entries"][i] = flip(rng, s["apple_entries"][i])
    elif k == 5:
        s["area_first"] += rng.choice([-1000000, -1, 1, 1000000])
    elif k == 6:
        s["area_last"] += rng.choice([-1000000, -1, 1, 1000000])
    elif k == 7:
        k7 = rng.choice(["vgid", "disk_guid", "nguid", "eui64"])
        s[k7] = bytes(rng.randrange(256) for _ in range(8 if k7 == "eui64" else 16))
    else:
        g.nsid = rng.choice([0, 2])
    return s, v, g


def gpt_free(first, last):
    """No window may touch LBA 0-5 (PMBR, headers, primary array) or nsze-5..nsze-1 (backup array, backup header)."""
    return first >= 6 and last <= NSZE - 6


def lying_case(rng, slot):
    """A disk with no entries whose two (CRC-valid, agreeing) headers lie about the usable range, and sometimes about where the backup sits, with a slot whose
    area reaches into what the lie uncovers. Honest headers give a window; every lie that uncovers a GPT structure must be refused."""
    fu = rng.choice([6, 6, 6, 0, 1, 2, 3, 4, 5, 7])
    lu = rng.choice([NSZE - 6, NSZE - 6, NSZE - 6, NSZE - 5, NSZE - 4, NSZE - 2, NSZE - 1, NSZE, NSZE + 10, 2 ** 64 - 1])
    view = G.build([], NSZE)
    pri, bak = bytearray(view.pri_hdr), bytearray(view.bak_hdr)
    for h in (pri, bak):
        struct.pack_into("<QQ", h, 40, fu, lu)
    if rng.random() < 0.3:
        struct.pack_into("<Q", bak, 32, rng.choice([0, 2, 7, NSZE - 1]))
    if rng.random() < 0.3:
        struct.pack_into("<Q", bak, 72, rng.choice([NSZE - 6, NSZE - 4, NSZE - 1, 2]))
    arr = view.pri_entries
    view = G.GptView(G.fix_crcs(bytes(pri), arr), arr, G.fix_crcs(bytes(bak), arr), arr)
    af = rng.choice([fu, fu, 6, 1000, 0, 3])
    al = rng.choice([lu, lu, NSZE - 6, 5000000, NSZE - 2])
    s = dict(slot, apple_entries=[], area_first=min(af, 2 ** 63), area_last=min(al, 2 ** 63))
    return s, view


def check_window(w, slot, view, geo, vgid):
    """Independent invariant check from the raw table (not through derive)."""
    if not gpt_free(w.first, w.last) or (w.log_first is not None and not gpt_free(w.log_first, w.log_last)):
        return "window touches the GPT structures"
    af, al = slot["area_first"], slot["area_last"]
    if not (af <= w.first and w.last <= al and w.first == af and w.last == al):
        return "window not the slot area"
    arr = view.pri_entries
    apple = []
    for i in range(128):
        e = arr[i * 128:(i + 1) * 128]
        if e[:16] == b"\0" * 16:
            continue
        t = e[:16]
        f, l = int.from_bytes(e[32:40], "little"), int.from_bytes(e[40:48], "little")
        touches = not (l < af or f > al)
        is_log = e[16:32] == slot["log_guid"]
        if touches:
            if is_log:
                return "log entry touches area"
            if not (f >= af and l <= al):
                return "straddling entry accepted"
            if t not in derive.WIN_TYPES:
                return "non-Windows type inside area"
        elif not is_log:
            apple.append(e)
    if apple != slot["apple_entries"]:
        return "Apple set differs from the slot's"
    if w.log_first is not None:
        if not (w.log_last < af or w.log_first > al):
            return "log window overlaps the area"
        for e in apple:
            f, l = int.from_bytes(e[32:40], "little"), int.from_bytes(e[40:48], "little")
            if not (l < w.log_first or f > w.log_last):
                return "log window overlaps an Apple entry"
    return None


# ---- differential against the C driver (tests/dbg_host/derive_drv.c) ----

BLK = 64


@functools.lru_cache(maxsize=256)
def sparse(b):
    """u32 total_len, u32 n, n x (u32 block, 64 bytes): the 64-byte blocks that are not zero."""
    last = len(b.rstrip(b"\0"))
    blocks = [i for i in range((last + BLK - 1) // BLK) if any(b[i * BLK:(i + 1) * BLK])]
    out = [struct.pack("<II", len(b), len(blocks))]
    for i in blocks:
        out.append(struct.pack("<I", i) + b[i * BLK:(i + 1) * BLK].ljust(BLK, b"\0"))
    return b"".join(out)


def wire(slot_bytes, view, geo, vg):
    return b"".join([struct.pack("<QIII", geo.nsze, geo.lba_bytes, geo.nn, geo.nsid), geo.nguid, geo.eui64, vg,
                     sparse(slot_bytes if slot_bytes is not None else bytes(O.REGION_SIZE)), sparse(view.pri_hdr),
                     sparse(view.pri_entries), sparse(view.bak_hdr), sparse(view.bak_entries)])


def expect(slot_bytes, view, geo, vg):
    """The Python model's line for a case: parse the slot, derive from the dict."""
    ps = O.parse(slot_bytes if slot_bytes is not None else bytes(O.REGION_SIZE))
    if isinstance(ps, str):
        return "refused " + ps
    r = derive.derive(ps, view, geo, vg)
    if isinstance(r, str):
        return "refused " + r
    return "window %d %d log %s %s esp %s" % (r.first, r.last, r.log_first if r.log_first is not None else "none",
                                               r.log_last if r.log_last is not None else "none",
                                               r.esp_guid.hex() if r.esp_guid else "none")


def adopt_variants(rng, slot):
    """What `seal adopt` produces from `slot`: the same area/log/Apple set under a new VGID, v1->v2, v2->v1, with a new install id.
    Yields (label, packed slot, vgid the firmware would derive for)."""
    new_vg = bytes(rng.randrange(1, 256) for _ in range(16))
    v1 = dict(slot, version=1, n1_size=0, n1_sha256=bytes(32), esp_guid=bytes(16), vgid=new_vg)
    v2 = dict(slot, version=2, vgid=new_vg, n1_size=slot.get("n1_size") or rng.randint(1, 1 << 20),
              n1_sha256=slot.get("n1_sha256") if slot.get("n1_size") else bytes(rng.randrange(1, 256) for _ in range(32)),
              esp_guid=slot.get("esp_guid") if slot.get("n1_size") else bytes(rng.randrange(1, 256) for _ in range(16)))
    for name, sl in (("v1", v1), ("v2", v2)):
        yield "adopt %s new vgid" % name, sl, new_vg
        yield "adopt %s old vgid" % name, sl, slot["vgid"]


def pack_slot(slot):
    try:
        return O.pack(dict(slot, install_id=b"\x01" * 16))
    except (ValueError, struct.error):
        return None


def slot_bytes_mutation(rng, b):
    b = bytearray(b)
    k = rng.randrange(4)
    size = struct.unpack_from("<I", b, 12)[0]
    if k == 0:
        for _ in range(rng.randint(1, 3)):
            b[rng.randrange(0, 2400)] ^= 1 << rng.randrange(8)
    elif k == 1:
        b[rng.randrange(2320, 0x4000)] = rng.randrange(1, 256)
    elif k == 2:
        struct.pack_into("<I", b, rng.choice([8, 12, 16, 92, 104, 108, 128, 2228]), rng.choice([0, 1, 2, 3, 16, 17, 0x4000, 0x4020, 0x40001, 0xFFFFFFFF]))
    else:
        b[rng.randrange(size, O.REGION_SIZE)] = 1 if size < O.REGION_SIZE else 0
    r = bytes(b)
    if rng.random() < 0.6 and 0x4020 <= size <= O.REGION_SIZE and struct.unpack_from("<I", r, 12)[0] <= O.REGION_SIZE:
        try:
            r = O.reseal(r, struct.unpack_from("<I", r, 12)[0] if 0x4020 <= struct.unpack_from("<I", r, 12)[0] else size)
        except ValueError:
            pass
    return r


def sem_mutate(rng, ents, slot):
    """Semantic edits of the entry list (CRCs stay valid): types, ranges, GUIDs, deletions, additions. The slot's Apple set is then either
    recomputed the way a correct install would have written it (50%) or left stale."""
    ents = [bytearray(e) for e in ents]
    types = [G.T_ESP, G.T_MSR, G.T_BASIC, G.T_WINRE, G.T_APFS, G.T_RECOVERY]
    af, al = slot["area_first"], slot["area_last"]
    for _ in range(rng.randint(1, 2)):
        k = rng.randrange(8)
        if k == 0 and ents:
            ents[rng.randrange(len(ents))][0:16] = rng.choice(types)
        elif k == 1 and ents:
            e = ents[rng.randrange(len(ents))]
            f, l = struct.unpack_from("<QQ", e, 32)
            f2, l2 = rng.choice([(f - 1, l), (f, l + 1), (f + 1, l), (f, l - 1), (l + 1, l), (af - 5, af + 5), (al - 5, al + 5), (f, NSZE)])
            struct.pack_into("<QQ", e, 32, max(f2, 0), max(l2, 0))
        elif k == 2 and len(ents) > 1:
            a, b = rng.sample(range(len(ents)), 2)
            ents[a][16:32] = ents[b][16:32]
        elif k == 3 and ents:
            del ents[rng.randrange(len(ents))]
        elif k == 4:
            f = rng.choice([af - 10, af + 10, al - 10, al + 1, 7, NSZE - 20])
            ents.insert(rng.randrange(len(ents) + 1), bytearray(G.entry(rng.choice(types), G.uid(5000 + rng.randrange(50)), max(f, 0), max(f, 0) + rng.randint(0, 40))))
        elif k == 5 and ents:
            ents[rng.randrange(len(ents))][16:32] = bytes(16)
        elif k == 6 and ents:
            ents[rng.randrange(len(ents))][16:32] = slot["log_guid"]
        # k == 7: no edit (the view is then rebuilt only)
    ents = [bytes(e) for e in ents]
    s2 = dict(slot)
    if rng.random() < 0.5:
        lg = slot["log_guid"]
        s2["apple_entries"] = [e for e in ents
                               if e[:16] != bytes(16) and (struct.unpack_from("<Q", e, 40)[0] < af or struct.unpack_from("<Q", e, 32)[0] > al)
                               and e[16:32] != lg]
        for e in ents:
            if e[16:32] == lg and e[:16] != bytes(16):
                s2["log_first"], s2["log_last"] = struct.unpack_from("<QQ", e, 32)
    view = G.build(ents, NSZE)
    if rng.random() < 0.1:   # primary and backup both valid but different
        other = G.build(ents[:-1] if len(ents) > 1 else [], NSZE)
        view = G.GptView(view.pri_hdr, view.pri_entries, other.bak_hdr, other.bak_entries)
    return s2, view


class Drv:
    def __init__(self, path):
        self.p = subprocess.Popen([path], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        self.pending = []
        self.bad = 0
        self.seen = {}

    def add(self, label, slot_bytes, view, geo, vg):
        self.pending.append((label, expect(slot_bytes, view, geo, vg)))
        self.p.stdin.write(wire(slot_bytes, view, geo, vg))
        if len(self.pending) >= 200:
            self.flush()

    def flush(self):
        self.p.stdin.flush()
        for label, want in self.pending:
            got = self.p.stdout.readline().decode().strip()
            k = got.split()[1] if got.startswith("refused") else got.split()[0]
            self.seen[k] = self.seen.get(k, 0) + 1
            if got.startswith("window"):
                p = got.split()
                if not gpt_free(int(p[1]), int(p[2])) or (p[4] != "none" and not gpt_free(int(p[4]), int(p[5]))):
                    print("PROPERTY (C) %s: a window touches the GPT structures: %s" % (label, got))
                    self.bad += 1
            if got != want:
                print("DISAGREE %s:\n  python: %s\n  c:      %s" % (label, want, got))
                self.bad += 1
        self.pending = []

    def close(self):
        self.flush()
        self.p.stdin.close()
        rc = self.p.wait()
        if rc:
            print("derive_drv exited with %d" % rc)
            self.bad += 1


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--cases", type=int, default=2000)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--drv", help="the C driver binary: also compare every case with obslot_parse + gpt_read + derive_window")
    a = ap.parse_args(argv)
    drv = Drv(a.drv) if a.drv else None
    rng = random.Random(a.seed)
    vg = b"\x31" * 16
    bad = 0
    windows = refused = 0
    for n in range(a.cases):
        slot, view, geo, ents_all = layout(rng)
        base = derive.derive(slot, view, geo, vg)
        if not isinstance(base, derive.Window):
            print("case %d: valid layout refused: %s" % (n, base))
            bad += 1
            continue
        why = check_window(base, slot, view, geo, vg)
        if why:
            print("case %d: %s" % (n, why)); bad += 1
        if base.esp_guid not in (None, G.uid(1)):
            print("case %d: the window's ESP is not the one inside the area" % n); bad += 1
        for key, val in (("empty", True), ("mode", 0)):
            s2 = dict(slot); s2[key] = val
            if isinstance(derive.derive(s2, view, geo, vg), derive.Window):
                print("case %d: %s slot gave a window" % (n, key)); bad += 1
        if isinstance(derive.derive(None, view, geo, vg), derive.Window):
            print("case %d: no slot gave a window" % n); bad += 1
        sl, vl = lying_case(rng, slot)
        r0 = derive.derive(sl, vl, geo, vg)
        if isinstance(r0, derive.Window):
            why = check_window(r0, sl, vl, geo, vg)
            if why:
                print("case %d: lying header: %s" % (n, why)); bad += 1
        s, v, g = mutate(rng, slot, view, geo)
        arng = random.Random(a.seed * 1000003 + n)  # its own stream: the cases above stay the same as before
        for label, sl, avg in adopt_variants(arng, slot):
            r = derive.derive(sl, view, geo, avg)
            want_ok = avg == sl["vgid"]
            if want_ok != isinstance(r, derive.Window) or (not want_ok and r != "slot-vgid"):
                print("case %d: %s: unexpected verdict %r" % (n, label, r)); bad += 1
            elif want_ok:
                why = check_window(r, sl, view, geo, avg)
                if why:
                    print("case %d: %s: %s" % (n, label, why)); bad += 1
            if drv:
                pk = pack_slot(sl)
                if pk is not None:
                    drv.add("%d %s" % (n, label), pk, view, geo, avg)
        if drv:
            sb = pack_slot(slot)
            if sb is not None:
                drv.add("%d base" % n, sb, view, geo, vg)
                drv.add("%d no slot" % n, None, view, geo, vg)
                drv.add("%d mode0" % n, pack_slot(dict(slot, mode=0)), view, geo, vg)
                drv.add("%d slot bytes" % n, slot_bytes_mutation(rng, sb), view, geo, vg)
                drv.add("%d slot bytes on mutated gpt" % n, slot_bytes_mutation(rng, sb), v, g, vg)
            z = dict(log_guid=bytes(16), log_first=0, log_last=0)
            drv.add("%d mode0 clean" % n, pack_slot(dict(slot, mode=0, **z)), view, geo, vg)
            s3, v3 = sem_mutate(rng, ents_all, slot)
            drv.add("%d semantic" % n, pack_slot(s3), v3, geo, vg)
            if rng.random() < 0.5:
                drv.add("%d semantic2" % n, pack_slot(dict(s3, mode=1, **z)), v3, geo, vg)
            sl, vl = lying_case(rng, slot)
            drv.add("%d lying usable range" % n, pack_slot(sl), vl, geo, vg)
            smut = pack_slot(s)
            if smut is not None:
                drv.add("%d mutated" % n, smut, v, g, vg)
        r = derive.derive(s, v, g, vg)
        if isinstance(r, derive.Window):
            windows += 1
            why = check_window(r, s, v, g, vg)
            if why:
                print("case %d: mutated: %s" % (n, why)); bad += 1
        else:
            refused += 1
            if r not in derive.REASONS:
                print("case %d: unknown reason %r" % (n, r)); bad += 1
    print("mutated: %d windows, %d refused" % (windows, refused))
    if drv:
        drv.close()
        print("C verdicts: " + ", ".join("%s %d" % kv for kv in sorted(drv.seen.items())))
        print("fuzz_derive: %d cases, %d disagreements%s" % (a.cases, drv.bad + bad, ", properties ok" if not (drv.bad or bad) else ""))
        return 1 if (drv.bad or bad) else 0
    print("fuzz_derive: %d cases, %d violations%s" % (a.cases, bad, ", properties ok" if not bad else ""))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
