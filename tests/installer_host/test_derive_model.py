# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import os
import struct
import subprocess
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tools", "slot"))

import derive  # noqa: E402
import gptmodel as G  # noqa: E402

NSZE = 244140625
VG = b"\x31" * 16
DISK = b"\x77" * 16

AF, AL = 100_000_000, 240_000_000


def apple():
    return [G.entry(G.T_APFS_ISC, G.uid(10), 6, 128005, 0, "iSC"),
            G.entry(G.T_APFS, G.uid(11), 128006, 98_000_000, 0, "Container"),
            G.entry(G.T_RECOVERY, G.uid(12), 98_000_001, 98_600_000, 0, "Recovery")]


def windows():
    return [G.entry(G.T_ESP, G.uid(1), 100_000_010, 100_127_999, 0, "EFI"),
            G.entry(G.T_MSR, G.uid(2), 100_128_000, 100_160_000),
            G.entry(G.T_BASIC, G.uid(3), 100_160_001, 200_000_000),
            G.entry(G.T_WINRE, G.uid(4), 200_000_001, 200_300_000)]


LOGE = G.entry(G.T_LOG, G.uid(900), 241_000_000, 241_001_023, 0, "OBLLLOG")


def mk(ents=None, ap=None, **over):
    ap = apple() if ap is None else ap
    ents = ap + windows() if ents is None else ents
    view = G.build(ents, NSZE, DISK)
    geo = G.Geometry(NSZE)
    slot = dict(empty=False, mode=1, vgid=VG, disk_guid=DISK, nsze=NSZE, lba_bytes=4096, nguid=geo.nguid,
                eui64=geo.eui64, area_first=AF, area_last=AL, apple_entries=ap, log_guid=G.uid(900),
                log_first=241_000_000, log_last=241_001_023)
    slot.update(over)
    return slot, view, geo


class T(unittest.TestCase):
    def d(self, slot, view, geo, vg=VG):
        return derive.derive(slot, view, geo, vg)

    def test_owner_like_layout(self):
        w = self.d(*mk())
        self.assertIsInstance(w, derive.Window)
        self.assertEqual((w.first, w.last), (AF, AL))
        self.assertEqual(w.esp_guid, G.uid(1))
        self.assertIsNone(w.log_first)

    def test_log_window(self):
        ents = apple() + windows() + [LOGE]
        w = self.d(*mk(ents))
        self.assertEqual((w.log_first, w.log_last), (241_000_000, 241_001_023))

    def test_fresh_area_only_esp_and_empty_area(self):
        w = self.d(*mk(apple() + windows()[:1]))
        self.assertEqual(w.esp_guid, G.uid(1))
        w = self.d(*mk(apple()))
        self.assertIsNone(w.esp_guid)

    def test_setup_result_new_guids(self):
        new = [G.entry(t, G.uid(500 + i), f, l) for i, (t, f, l) in enumerate(
            [(G.T_ESP, 100_000_010, 100_127_999), (G.T_MSR, 100_128_000, 100_160_000),
             (G.T_BASIC, 100_160_001, 199_000_000), (G.T_WINRE, 199_000_001, 199_300_000)])]
        self.assertIsInstance(self.d(*mk(apple() + new)), derive.Window)

    def refused(self, why, *a, **k):
        r = self.d(*a, **k)
        self.assertEqual(r, why)

    # R0
    def test_empty_and_readonly(self):
        s, v, g = mk()
        self.refused("slot-empty", None, v, g)
        self.refused("slot-empty", dict(s, empty=True), v, g)
        self.refused("slot-readonly", dict(s, mode=0), v, g)
        self.refused("slot-readonly", dict(s, mode=3), v, g)

    # R1
    def test_binding(self):
        s, v, g = mk()
        self.refused("slot-vgid", s, v, g, b"\x32" * 16)
        self.refused("disk-guid", dict(s, disk_guid=b"\x78" * 16), v, g)
        self.refused("slot-geometry", dict(s, nsze=NSZE + 1), v, g)
        self.refused("slot-geometry", dict(s, nguid=b"\x12" * 16), v, g)
        self.refused("slot-geometry", dict(s, eui64=b"\x23" * 8), v, g)
        self.assertIsInstance(self.d(s, v, G.Geometry(NSZE, nn=3)), derive.Window)   # the controller reports more namespaces: no condition
        self.refused("ns-id", s, v, G.Geometry(NSZE, nsid=0))
        self.refused("ns-id", s, v, G.Geometry(NSZE, nsid=2))
        self.refused("lba-size", dict(s, lba_bytes=512), v, G.Geometry(NSZE, lba_bytes=512))

    # R2'
    def test_gpt_canonical(self):
        s, v, g = mk()
        arr = v.pri_entries

        def view(pri=None, bak=None, pa=None, ba=None):
            return G.GptView(pri or v.pri_hdr, pa or arr, bak or v.bak_hdr, ba or arr)

        alen = 4

        def hdr(my, alt, fu, lu, elba, **kw):
            return G.header(my, alt, fu, lu, DISK, elba, arr, **kw)
        fu, lu = 6, NSZE - 2 - alen
        self.refused("gpt-geometry", s, view(pri=hdr(1, NSZE - 2, fu, lu, 2)), g)          # alt_lba wrong
        self.refused("gpt-geometry", s, view(bak=hdr(NSZE - 2, 1, fu, lu, NSZE - 1 - alen - 1)), g)  # backup not at nsze-1
        self.refused("gpt-geometry", s, view(pri=hdr(1, NSZE - 1, fu, lu, 3)), g)          # entries not at LBA 2
        self.refused("gpt-rev", s, view(pri=hdr(1, NSZE - 1, fu, lu, 2, rev=0x00020000)), g)
        self.refused("gpt-hdrsize", s, view(pri=hdr(1, NSZE - 1, fu, lu, 2, hsize=96)), g)
        bad = bytearray(v.pri_hdr); bad[30] ^= 1
        self.refused("gpt-crc", s, view(pri=bytes(bad)), g)                                  # header CRC
        flipped = bytearray(arr); flipped[200] ^= 1
        self.refused("gpt-crc", s, view(pa=bytes(flipped)), g)                               # array CRC
        # primary and backup arrays differ, both CRCs good
        pri2 = G.fix_crcs(v.pri_hdr, bytes(flipped))
        self.refused("gpt-mismatch", s, view(pri=pri2, pa=bytes(flipped)), g)
        # 256 entries in the header
        h256 = hdr(1, NSZE - 1, fu, lu, 2, count=256)
        self.refused("gpt-geometry", s, view(pri=h256), g)
        # usable range wrong (first usable inside the array)
        h = hdr(1, NSZE - 1, 3, lu, 2)
        hb = hdr(NSZE - 1, 1, 3, lu, NSZE - 1 - alen)
        self.refused("gpt-geometry", s, view(pri=h, bak=hb), g)

    # R3
    def test_apple_set(self):
        ap = apple()
        s, _, g = mk()
        resized = list(ap); resized[2] = G.entry(G.T_RECOVERY, G.uid(12), 98_000_001, 98_600_001, 0, "Recovery")
        v = G.build(resized + windows(), NSZE, DISK)
        self.refused("apple-entries", s, v, g)                       # resized by one
        renamed = list(ap); renamed[0] = G.entry(G.T_APFS_ISC, G.uid(10), 6, 128005, 0, "iSc")
        self.refused("apple-entries", s, G.build(renamed + windows(), NSZE, DISK), g)
        self.refused("apple-count", s, G.build(ap[:2] + windows(), NSZE, DISK), g)  # deleted
        extra = ap + [G.entry(G.T_APFS, G.uid(13), 98_700_000, 98_800_000)]
        self.refused("apple-count", s, G.build(extra + windows(), NSZE, DISK), g)    # added
        swapped = [ap[1], ap[0], ap[2]]
        self.refused("apple-entries", s, G.build(swapped + windows(), NSZE, DISK), g)  # order is verbatim
        self.refused("apple-count", dict(s, apple_entries=ap * 6), v, g)

    # R4
    def test_area(self):
        s, v, g = mk()
        self.refused("usable", dict(s, area_first=AL + 1), v, g)
        self.refused("usable", dict(s, area_first=0), v, g)
        self.refused("usable", dict(s, area_first=3), v, g)                      # covers LBA 3..5
        self.refused("usable", dict(s, area_last=NSZE + 10), v, g)                # beyond nsze
        self.refused("usable", dict(s, area_last=NSZE - 3), v, g)                 # into the backup array
        bad = apple() + [G.entry(G.T_BASIC, G.uid(77), 150, 100)]
        self.refused("usable", s, G.build(bad + windows(), NSZE, DISK), g)      # first > last
        past = apple() + [G.entry(G.T_BASIC, G.uid(77), NSZE - 3, NSZE - 2)]
        self.refused("usable", s, G.build(past + windows(), NSZE, DISK), g)     # past last_usable

    # R5
    def test_inside_area(self):
        s, _, g = mk()
        strad = windows() + [G.entry(G.T_BASIC, G.uid(77), AL - 10, AL + 10)]
        self.refused("straddle", s, G.build(apple() + strad, NSZE, DISK), g)
        strad2 = windows() + [G.entry(G.T_BASIC, G.uid(77), AF - 10, AF + 10)]
        self.refused("straddle", s, G.build(apple() + strad2, NSZE, DISK), g)
        apfs_in = windows() + [G.entry(G.T_APFS, G.uid(77), 220_000_000, 220_000_100)]
        self.refused("type", s, G.build(apple() + apfs_in, NSZE, DISK), g)
        overlap = apple() + [G.entry(G.T_BASIC, G.uid(77), 99_000_000, 100_000_500)] + windows()  # Basic outside, overlapping
        self.refused("straddle", s, G.build(overlap, NSZE, DISK), g)
        dup = windows() + [G.entry(G.T_BASIC, G.uid(1), 220_000_000, 220_000_100)]
        self.refused("dup-guid", s, G.build(apple() + dup, NSZE, DISK), g)
        zero = windows() + [G.entry(G.T_BASIC, b"\0" * 16, 220_000_000, 220_000_100)]
        self.refused("dup-guid", s, G.build(apple() + zero, NSZE, DISK), g)

    # R6
    def test_esp(self):
        s, _, g = mk()
        two = windows() + [G.entry(G.T_ESP, G.uid(77), 220_000_000, 220_000_100)]
        self.refused("esp-dup", s, G.build(apple() + two, NSZE, DISK), g)
        # R6 is gone: an ESP outside the area is an Apple-set entry (R3), and esp_out is only the ESP inside the area
        out_ap = apple() + [G.entry(G.T_ESP, G.uid(78), 98_700_000, 98_800_000)]
        s2, v2, g2 = mk(out_ap + windows(), ap=out_ap)
        w = self.d(s2, v2, g2)
        self.assertIsInstance(w, derive.Window)
        self.assertEqual(w.esp_guid, G.uid(1))                    # outside_esp_never_in_window
        s3, v3, g3 = mk(out_ap + windows()[1:], ap=out_ap)         # no ESP inside, one outside: nothing for INTERNAL
        self.assertIsNone(self.d(s3, v3, g3).esp_guid)
        old, _, g4 = mk()                                          # new_outside_esp_is_an_apple_set_difference (apple-count: the accept path offers it)
        self.refused("apple-count", old, G.build(out_ap + windows(), NSZE, DISK), g4)

    # log
    def test_log(self):
        s, _, g = mk()
        dup = apple() + windows() + [LOGE, G.entry(G.T_BASIC, G.uid(900), 241_100_000, 241_100_010)]
        self.refused("log-dup", s, G.build(dup, NSZE, DISK), g)
        inside = apple() + windows() + [G.entry(G.T_LOG, G.uid(900), 220_000_000, 220_001_023)]
        self.refused("log-inside", dict(s, log_first=220_000_000, log_last=220_001_023), G.build(inside, NSZE, DISK), g)
        over = apple() + windows() + [G.entry(G.T_LOG, G.uid(900), 98_500_000, 98_501_023)]  # on Recovery
        self.refused("log-overlap", dict(s, log_first=98_500_000, log_last=98_501_023), G.build(over, NSZE, DISK), g)
        moved = apple() + windows() + [LOGE]
        self.refused("log-overlap", dict(s, log_first=241_000_001), G.build(moved, NSZE, DISK), g)

    def test_live_apple_digest_skips_r3(self):
        s, _, g = mk()
        resized = apple(); resized[2] = G.entry(G.T_RECOVERY, G.uid(12), 98_000_001, 98_600_001, 0, "Recovery")
        v = G.build(resized + windows(), NSZE, DISK)
        r = derive.derive(s, v, g, VG, skip_r3=True)
        self.assertIsInstance(r[0], derive.Window)
        import hashlib
        self.assertEqual(r[1], hashlib.sha256(b"".join(resized)).digest())

    def test_fuzzer_smoke(self):
        r = subprocess.run([sys.executable, "-I", os.path.join(ROOT, "tools", "slot", "fuzz_derive.py"),
                            "--cases", "300", "--seed", "7"], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout)
        self.assertIn("0 violations, properties ok", r.stdout.splitlines()[-1])

    def test_fuzzer_invariant_detects_bad_window(self):
        import fuzz_derive as F
        import random
        slot, view, geo, _ = F.layout(random.Random(3))
        w = derive.derive(slot, view, geo, b"\x31" * 16)
        self.assertIsNone(F.check_window(w, slot, view, geo, b"\x31" * 16))
        bad = dict(slot, apple_entries=slot["apple_entries"][:-1])
        self.assertIsNotNone(F.check_window(w, bad, view, geo, b"\x31" * 16))


if __name__ == "__main__":
    unittest.main()
