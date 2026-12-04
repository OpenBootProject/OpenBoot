# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from fakes import gptfake as F  # noqa: E402
import gptread  # noqa: E402
import partition as P  # noqa: E402

G = F.G
GB = 10 ** 9
GIB = 1 << 30
MIB = 1 << 20
BASE = {"stub_bytes": 2_500_000_000, "stub_only": True, "no_log": True}


def plan(g=None, slots=None, **o):
    g = g or F.gpt()
    opts = dict(BASE)
    opts.update(o)
    return g, P.plan(g, [F.legacy_slot(g)] if slots is None else slots, opts)


def part(pp, name):
    return next(p for p in pp.parts if p.name == name)


class Plan(unittest.TestCase):
    def test_stub_in_gap_a_esp_in_gap_b(self):
        g, pp = plan()
        s, e = part(pp, "stub"), part(pp, "esp")
        self.assertTrue(F.GAP_A[0] <= s.first and s.last <= F.GAP_A[1])
        self.assertTrue(F.LOG[1] < e.first and e.last < F.RECOVERY[0])
        self.assertEqual(pp.area, (e.first, e.last))
        self.assertGreaterEqual(s.nbytes, 2_500_000_000)
        self.assertLess(s.nbytes - 2_500_000_000, MIB)
        for p in pp.parts:
            self.assertEqual(p.first % 256, 0)
            self.assertEqual((p.last + 1) % 256, 0)

    def test_25gib_stub_refused_in_gap_a(self):
        with self.assertRaises(P.PlanRefused) as c:
            plan(stub_bytes=int(2.5 * GIB))
        self.assertIn("no-fit", str(c.exception))

    def test_no_log_when_no_gap_holds_it(self):
        _, pp = plan(no_log=False)
        self.assertIsNone(pp.log)
        self.assertTrue(any("no-log" in w for w in pp.warnings))

    def test_log_when_a_gap_holds_it(self):
        _, pp = plan(no_log=False, stub_bytes=1_000_000_000)  # gap A: 1 GB stub leaves > 256 MiB
        self.assertIsNotNone(pp.log)
        lg = part(pp, "log")
        self.assertEqual(lg.nbytes, 256 * MIB)
        self.assertTrue(F.GAP_A[0] <= lg.first and lg.last <= F.GAP_A[1])
        self.assertTrue(lg.first > part(pp, "stub").last)

    def test_sizes_in_bytes(self):
        _, pp = plan(no_log=False, stub_bytes=1_000_000_000)
        for s in pp.steps:
            if s.kind == "add":
                self.assertRegex(s.cmd[-1], r"^\d+B$")
                p = part(pp, s.target)
                self.assertEqual(int(s.cmd[-1][:-1]), p.nbytes)
        for bad in (2.5, "2.5G", "2500000000", 2, 2500, None, True):
            with self.assertRaises(P.PlanRefused, msg=repr(bad)):
                plan(stub_bytes=bad)
        with self.assertRaises(P.PlanRefused):
            plan(esp_bytes=500)  # a MB count, not bytes

    def test_gb_versus_gib_are_different_requests(self):
        _, a = plan(stub_bytes=2_000_000_000)
        _, b = plan(stub_bytes=2 * GIB)
        self.assertGreater(part(b, "stub").nbytes, part(a, "stub").nbytes)

    def test_refuse_gap_inside_existing_area(self):
        g = F.gpt()
        other = dict(F.legacy_slot(g), area_first=F.GAP_A[0], area_last=F.GAP_A[1])
        # gap A belongs to another install: the stub and the ESP both need gap B, which holds only one of them
        with self.assertRaises(P.PlanRefused):
            plan(g, [F.legacy_slot(g), other], stub_bytes=500_000_000)

    def test_refuse_when_only_candidate_is_inside_area(self):
        g = F.gpt()
        both = [dict(F.legacy_slot(g), area_first=F.GAP_A[0], area_last=F.GAP_A[1]),
                dict(F.legacy_slot(g), area_first=40_700_000, area_last=40_884_999)]
        with self.assertRaises(P.PlanRefused):
            plan(g, both)

    def test_gap_overlapping_existing_log_is_clipped(self):
        g = F.gpt()
        # an install whose log lies in the middle of gap A: only the parts outside it are usable
        s = dict(F.legacy_slot(g), log_first=40_100_000, log_last=40_100_000 + 65_535)
        with self.assertRaises(P.PlanRefused):
            plan(g, [F.legacy_slot(g), s])  # 2.5 GB stub no longer fits anywhere

    def test_the_hole_inside_the_legacy_area_is_never_a_gap(self):
        for f, l in gptread.free_gaps(F.gpt()):
            self.assertFalse(F.AREA[0] <= f <= F.AREA[1])

    def test_never_touches_head_and_tail(self):
        g = F.gpt([G.entry(G.T_APFS, G.uid(11), 6, 1_000_000)], nsze=60_000_000)
        _, pp = plan(g, [], stub_bytes=GIB, stub_only=True)
        lo, hi = gptread.usable_range(g)
        self.assertGreaterEqual(lo, 6)
        self.assertEqual(hi, g.nsze - 7)
        for p in pp.parts:
            self.assertTrue(lo <= p.first and p.last <= hi)
        # a gap that ends exactly at the end of the disk stops 7 LBAs before nsze
        self.assertTrue(all(l <= g.nsze - 7 for _, l in gptread.free_gaps(g)))

    def test_windows_area_after_resize_and_stub_in_gap_a(self):
        g = F.gpt()
        cont = g.entries[1].unique
        opts = dict(stub_bytes=2_500_000_000, stub_only=False, no_log=True, basic_bytes=40 * GB,
                    resize=dict(container_guid=cont.hex(), new_bytes=60 * GB, min_bytes=50 * GB))
        pp = P.plan(g, [F.legacy_slot(g)], opts)
        self.assertEqual(pp.steps[0].kind, "resize")
        self.assertRegex(pp.steps[0].cmd[-1], r"^\d+B$")
        a, b = pp.area
        self.assertTrue(F.CONTAINER[0] < a and b < F.AREA[0])
        self.assertTrue(F.GAP_A[0] <= part(pp, "stub").first)
        names = [p.name for p in sorted(pp.parts, key=lambda p: p.first) if p.name != "stub"]
        self.assertEqual(names, ["esp", "msr", "basic", "winre"])
        ps = sorted((p for p in pp.parts if p.name != "stub"), key=lambda p: p.first)
        for x, y in zip(ps, ps[1:]):
            self.assertEqual(x.last + 1, y.first)  # contiguous

    def test_resize_below_limits_or_growing_refused(self):
        g = F.gpt()
        cont = g.entries[1].unique.hex()
        for nb in (40 * GB, 500 * GB):
            with self.assertRaises(P.PlanRefused):
                P.plan(g, [], dict(stub_bytes=GB, basic_bytes=GB, resize=dict(container_guid=cont, new_bytes=nb,
                                                                              min_bytes=50 * GB)))
        with self.assertRaises(P.PlanRefused):  # not a container
            P.plan(g, [], dict(stub_bytes=GB, basic_bytes=GB, resize=dict(container_guid=g.entries[0].unique.hex(),
                                                                          new_bytes=GB, min_bytes=GB)))

    def test_refuse_512(self):
        with self.assertRaises(gptread.GptError):
            gptread.parse(b"", b"", 1000, lba_bytes=512)
        os.environ["OB_TEST_IMAGE"] = "1"
        try:
            with self.assertRaises(gptread.GptError):
                gptread.parse(b"", b"", 1000, lba_bytes=512)
        finally:
            del os.environ["OB_TEST_IMAGE"]

    def test_plan_roundtrips_through_json(self):
        import json
        _, pp = plan(no_log=False, stub_bytes=GB)
        again = P.PartPlan.from_dict(json.loads(json.dumps(pp.to_dict())))
        self.assertEqual(again.to_dict(), pp.to_dict())


class Gpt(unittest.TestCase):
    def test_roundtrip_and_validation(self):
        g = F.gpt()
        raw = gptread.encode(g)
        self.assertEqual(gptread.parse_dump(raw).entries, g.entries)
        bad = bytearray(raw)
        bad[2 * 4096 + 40] ^= 1  # array byte without CRC fix
        with self.assertRaises(gptread.GptError):
            gptread.parse_dump(bytes(bad))
        bad = bytearray(raw)
        bad[7 * 4096 + 40] ^= 1  # backup array differs
        with self.assertRaises(gptread.GptError):
            gptread.parse_dump(bytes(bad))
        with self.assertRaises(gptread.GptError):
            gptread.parse_dump(raw[:-1])

    def test_overlapping_entries_refused(self):
        ents = F.base_entries()
        ents[3] = G.entry(G.T_MSR, G.uid(2), 30_128_256, 30_160_300)  # overlaps Basic Data
        with self.assertRaises(gptread.GptError):
            gptread.parse_dump(gptread.encode(F.gpt(ents)))


def apple_names(g):
    return [e.raw for e in g.entries]


class Compare(unittest.TestCase):
    def test_compare_detects_one_byte(self):
        g = F.gpt()
        for i in range(len(g.entries)):
            e = g.entries[i]
            for off in (0, 16, 32, 40, 48, 60):
                raw = bytearray(e.raw)
                raw[off] ^= 1
                h = gptread.with_entries(g, [gptread.Entry(x.index, bytes(raw)) if x is e else x for x in g.entries])
                self.assertFalse(P.compare_apple(g, h).ok, (i, off))
        self.assertTrue(P.compare_apple(g, g).ok)

    def test_resize_only_last_changes(self):
        g = F.gpt()
        c = g.entries[1]

        def with_raw(mod):
            raw = bytearray(c.raw)
            mod(raw)
            return gptread.with_entries(g, [gptread.Entry(x.index, bytes(raw)) if x is c else x for x in g.entries])
        shrunk = with_raw(lambda r: r.__setitem__(slice(40, 48), (c.last - 1000).to_bytes(8, "little")))
        self.assertTrue(P.compare_apple(g, shrunk, c.unique, c.last - 1000).ok)
        self.assertFalse(P.compare_apple(g, shrunk, None).ok)  # not allowed -> a difference
        self.assertFalse(P.compare_apple(g, shrunk, c.unique, c.last - 1001).ok)  # off by one from the plan
        grown = with_raw(lambda r: r.__setitem__(slice(40, 48), (c.last + 1).to_bytes(8, "little")))
        self.assertFalse(P.compare_apple(g, grown, c.unique).ok)  # growing is not a resize we do
        first = with_raw(lambda r: r.__setitem__(slice(32, 40), (c.first + 1).to_bytes(8, "little")))
        self.assertFalse(P.compare_apple(g, first, c.unique).ok)
        name = with_raw(lambda r: r.__setitem__(56, r[56] ^ 1))
        self.assertFalse(P.compare_apple(g, name, c.unique).ok)

    def test_removed_and_added(self):
        g = F.gpt()
        gone = gptread.with_entries(g, list(g.entries[:-1]))
        self.assertFalse(P.compare_apple(g, gone).ok)
        more = gptread.add_entry(g, G.entry(G.T_APFS, G.uid(77), 40_100_000, 40_200_000))
        c = P.compare_apple(g, more)
        self.assertTrue(c.ok)
        self.assertEqual(c.added, [G.uid(77)])


class Apply(unittest.TestCase):
    def run_plan(self, d, pp, **kw):
        return P.apply(pp, d.read_gpt, d, **kw)

    def test_device_renumbering(self):
        g = F.gpt()
        d = F.FakeDisk(g)
        _, pp = plan(g)
        final = self.run_plan(d, pp)
        for p in pp.parts:
            self.assertIsNotNone(P._find(final, p.type_guid.hex(), p.first, p.last))
        self.assertTrue(P.compare_apple(g, final).ok)
        fmt = [a for a in d.log if a[0] == "newfs_msdos"]
        self.assertEqual(len(fmt), 1)
        self.assertEqual(d.writes, 3)  # stub, esp, format
        self.assertEqual(d.epoch, 3)  # numbering changed after every write; plan never kept a name

    def test_entry_reordering_reported(self):
        g = F.gpt()
        d = F.FakeDisk(g, reorder=True)
        _, pp = plan(g)
        final = self.run_plan(d, pp)
        c = P.compare_apple(g, final)
        self.assertTrue(c.ok)  # same entries, byte-identical
        self.assertTrue(c.order_changed)
        self.assertEqual(len(c.added), 2)

    def test_sizes_that_diskutil_would_misread_never_sent(self):
        g = F.gpt()
        d = F.FakeDisk(g)
        _, pp = plan(g)
        self.run_plan(d, pp)
        for a in d.log:
            if a[:2] == ("diskutil", "addPartition"):
                self.assertRegex(a[-1], r"^\d+B$")

    def test_misplaced_partition_stops(self):
        g = F.gpt()
        d = F.FakeDisk(g, misplace=256)
        _, pp = plan(g)
        with self.assertRaises(P.ApplyError):
            self.run_plan(d, pp)
        self.assertEqual(d.writes, 1)  # stopped after the first command

    def test_resize_off_by_one_stops(self):
        g = F.gpt()
        cont = g.entries[1].unique
        pp = P.plan(g, [F.legacy_slot(g)], dict(stub_bytes=2_500_000_000, basic_bytes=40 * GB, no_log=True,
                                                resize=dict(container_guid=cont.hex(), new_bytes=60 * GB, min_bytes=50 * GB)))
        d = F.FakeDisk(g, resize_off=1)
        with self.assertRaises(P.ApplyError):
            self.run_plan(d, pp)
        # and exact resize works end to end, only the container's last changed
        d = F.FakeDisk(g)
        final = self.run_plan(d, pp)
        self.assertTrue(P.compare_apple(g, final, cont, pp.resize["new_last"]).ok)
        self.assertEqual(len(pp.parts), 5)
        self.assertEqual(d.writes, 1 + 5 + 1)  # resize, five partitions, format

    def test_apple_entry_changed_by_a_command_stops(self):
        g = F.gpt()

        def tamper(d):
            if d.writes == 1:
                e = d.g.entries[0]
                raw = bytearray(e.raw)
                raw[60] ^= 1
                d.g = gptread.with_entries(d.g, [gptread.Entry(x.index, bytes(raw)) if x is e else x for x in d.g.entries])
        d = F.FakeDisk(g, tamper=tamper)
        _, pp = plan(g)
        with self.assertRaises(P.ApplyError):
            self.run_plan(d, pp)
        self.assertEqual(d.writes, 1)

    def test_resume_after_partition(self):
        import json
        g = F.gpt()
        d = F.FakeDisk(g, stop_at_write=1)
        _, pp = plan(g)
        stored = json.dumps(pp.to_dict())
        with self.assertRaises(KeyboardInterrupt):
            self.run_plan(d, pp)
        self.assertEqual(d.writes, 1)
        d.stop_at_write = None
        pp2 = P.PartPlan.from_dict(json.loads(stored))
        final = self.run_plan(d, pp2)
        self.assertEqual(d.writes, 3)  # stub (before the interruption), ESP, format: the stub was not added twice
        for p in pp2.parts:
            self.assertIsNotNone(P._find(final, p.type_guid.hex(), p.first, p.last))
        # a complete run is a no-op
        n = len(d.log)
        d.log.clear()
        done = {"format-esp"}
        self.run_plan(d, pp2, done=done)
        self.assertFalse([a for a in d.log if a[0] != "diskutil" or a[1] != "info"])

    def test_resume_with_foreign_entry_in_the_way_stops(self):
        g = F.gpt()
        _, pp = plan(g)
        s = part(pp, "stub")
        g2 = gptread.add_entry(g, G.entry(G.T_BASIC, G.uid(5000), s.first + 256, s.first + 1000))
        d = F.FakeDisk(g2)
        with self.assertRaises(P.ApplyError):
            self.run_plan(d, pp)
        self.assertEqual(d.writes, 0)

    def test_resume_when_an_apple_entry_changed_in_between_stops(self):
        g = F.gpt()
        _, pp = plan(g)
        e = g.entries[2]
        raw = bytearray(e.raw)
        raw[40] ^= 1
        g2 = gptread.with_entries(g, [gptread.Entry(x.index, bytes(raw)) if x is e else x for x in g.entries])
        with self.assertRaises(P.ApplyError):
            self.run_plan(F.FakeDisk(g2), pp)


if __name__ == "__main__":
    unittest.main()
