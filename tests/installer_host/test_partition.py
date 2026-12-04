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
        # measured diskutil rule: an APFS or ESP partition starts exactly after the entry before it (no rounding)
        self.assertEqual(s.first, F.GAP_A[0])
        self.assertEqual(e.first, F.LOG[1] + 1)
        for p in pp.parts:
            self.assertEqual(p.nbytes % MIB, 0)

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

    def test_the_hole_inside_the_legacy_area_is_never_used(self):
        g, pp = plan(no_log=False, stub_bytes=500_000_000)
        for p in pp.parts:
            self.assertFalse(F.AREA[0] <= p.first <= F.AREA[1] or F.AREA[0] <= p.last <= F.AREA[1])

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
            # contiguous, except the < 1 MiB that diskutil skips to start a Basic Data partition on a MiB boundary
            self.assertTrue(0 <= y.first - (x.last + 1) < 256, (x, y))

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

    def test_later_entries_shift_index_and_are_still_the_same_entries(self):
        # MediaKit measured: an add in the middle moves every later entry up one array slot (bytes untouched)
        g = F.gpt()
        d = F.FakeDisk(g)
        _, pp = plan(g)
        final = self.run_plan(d, pp)
        old = {e.unique: e.index for e in g.entries}
        new = {e.unique: e.index for e in final.entries}
        moved = [u for u in old if old[u] != new[u]]
        self.assertTrue(moved)  # the log and Recovery entries after gap A
        self.assertTrue(all(new[u] > old[u] for u in moved))
        c = P.compare_apple(g, final)
        self.assertTrue(c.ok, c.problems)
        self.assertFalse(c.order_changed)  # the relative order of the old entries is unchanged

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


class Placement(unittest.TestCase):
    """F1: the plan is only valid if diskutil's measured start rule puts each partition exactly at its LBAs."""

    def test_free_area_tail_is_never_written_into(self):
        # the legacy install's WinRE is gone: the tail of its area is free but still belongs to it
        ents = [e for e in F.base_entries() if e[16:32] != G.uid(4)]
        g = F.gpt(ents)
        for stub in (500_000_000, 100_000_000):
            try:
                _, pp = plan(g, [F.legacy_slot(F.gpt())], stub_bytes=stub)
            except P.PlanRefused:
                continue
            for p in pp.parts:
                self.assertFalse(F.AREA[0] <= p.first <= F.AREA[1] or F.AREA[0] <= p.last <= F.AREA[1], p)
            d = F.FakeDisk(g)
            P.apply(pp, d.read_gpt, d)
            for e in d.g.entries:
                if e.unique.hex() not in pp.before:
                    self.assertFalse(F.AREA[0] <= e.first <= F.AREA[1], e)

    def test_gap_not_reachable_from_an_anchor_is_refused(self):
        ents = [e for e in F.base_entries() if e[16:32] != G.uid(4)]
        g = F.gpt(ents)
        with self.assertRaises(P.PlanRefused):  # gap A starts after the free area tail, not after an entry
            P.plan(g, [F.legacy_slot(F.gpt())], dict(BASE, stub_bytes=2_500_000_000, esp_bytes=300_000_000,
                                                      stub_only=True, no_log=True))

    def test_check_placement_rejects(self):
        t = G.T_ESP.hex()
        ok = P.check_placement([(0, 99)], [], 99, t, 256 * 4096, (100, 355), 4096, 10_000)
        self.assertIsNone(ok)
        with self.assertRaises(P.PlacementError):  # the plan is not where the rule puts it
            P.check_placement([(0, 99)], [], 99, t, 256 * 4096, (356, 611), 4096, 10_000)
        with self.assertRaises(P.PlacementError):  # something exists inside the extent it would write
            P.check_placement([(0, 99), (200, 300)], [], 99, t, 256 * 4096, (100, 355), 4096, 10_000)
        with self.assertRaises(P.PlacementError):  # another install's area between the anchor and the plan
            P.check_placement([(0, 99)], [(100, 150)], 99, t, 256 * 4096, (100, 355), 4096, 10_000)
        with self.assertRaises(P.PlacementError):  # past the usable range
            P.check_placement([(0, 99)], [], 99, t, 256 * 4096, (100, 355), 4096, 300)

    def test_basic_data_is_rounded_inward_exact_types_are_not(self):
        lba = 4096
        # anchor ends at LBA 999: free extent starts at 1000 (not MiB aligned: 1 MiB = 256 LBAs)
        self.assertEqual(P.expected_range(G.T_ESP.hex(), 1000, 300 * 256 * 4096, lba), (1000, 1000 + 300 * 256 - 1))
        self.assertEqual(P.expected_range(G.T_APFS.hex(), 1000, 4096 * 512, lba), (1000, 1511))
        self.assertEqual(P.expected_range(G.T_BASIC.hex(), 1000, (1280 - 1000 + 256) * 4096, lba), (1024, 1535))
        self.assertIsNone(P.expected_range(G.T_BASIC.hex(), 1000, 100 * 4096, lba))

    def test_measured_4096_byte_placements_on_the_real_disk(self):
        # Mac17,8 internal disk (4096-byte LBAs, macOS 27.3): the anchor ends at LBA 242083327 (not MiB aligned)
        lba = 4096
        mib = 1 << 20
        cur = 242083328
        self.assertEqual(P.expected_range(G.T_ESP.hex(), cur, 10 * mib + 8192, lba), (242083328, 242085889))
        cur = 242085890  # right after that ESP: still unaligned
        self.assertEqual(P.expected_range(G.T_BASIC.hex(), cur, 20 * mib + 12288, lba), (242086144, 242091007))
        cur = 242091008
        self.assertEqual(P.expected_range(G.T_MSR.hex(), cur, 16 * mib + 4096, lba), (242091008, 242095104))
        self.assertEqual(P.expected_range(G.T_ESP.hex(), 242083328, 260 * mib, lba), (242083328, 242149887))
        self.assertEqual(P.expected_range(G.T_APFS.hex(), 242083328, 1 << 30, lba), (242083328, 242345471))

    def test_esp_below_260_mib_is_refused(self):
        # 260 MiB at 4096 bytes: 66397 FAT32 clusters measured (>= 65525); smaller is refused at plan time
        self.assertEqual(P.ESP_MIN_BYTES, 260 * MIB)
        with self.assertRaises(P.PlanRefused):
            plan(F.gpt(), stub_only=True, esp_bytes=259 * MIB)

    def test_fake_disk_follows_the_measured_4096_rules_for_non_mib_sizes(self):
        g = F.gpt()
        d = F.FakeDisk(g)
        anchor = max(g.entries, key=lambda e: e.last if e.last < F.GAP_A[0] else -1)
        dev = d._dev(anchor)
        r = d(["diskutil", "addPartition", dev, "%C12A7328-F81F-11D2-BA4B-00A0C93EC93B%",
               "%noformat%", "%dB" % (10 * MIB + 8192)])
        self.assertEqual(r.returncode, 0)
        new = [e for e in d.g.entries if e.unique not in {x.unique for x in g.entries}][0]
        self.assertEqual((new.first, new.last), (F.GAP_A[0], F.GAP_A[0] + 2562 - 1))

    def test_every_planned_partition_follows_the_rule_from_its_anchor(self):
        g = F.gpt()
        cont = g.entries[1].unique
        pp = P.plan(g, [F.legacy_slot(g)], dict(stub_bytes=2_500_000_000, basic_bytes=40 * GB, no_log=False,
                                                resize=dict(container_guid=cont.hex(), new_bytes=60 * GB, min_bytes=50 * GB)))
        d = F.FakeDisk(g)
        final = P.apply(pp, d.read_gpt, d)
        for p in pp.parts:
            self.assertIsNotNone(P._find(final, p.type_guid.hex(), p.first, p.last), p)

    def test_different_start_rules_are_caught_by_the_recheck_not_silently_accepted(self):
        for rule in ("all-aligned", "all-exact", "gap128", "align-up-256"):
            g = F.gpt()
            d = F.FakeDisk(g, rule=rule)
            _, pp = plan(g)
            try:
                P.apply(pp, d.read_gpt, d)
            except P.ApplyError:
                # the offending write landed in free space; nothing was started after it
                self.assertEqual(sum(1 for a in d.log if a[:2] == ("diskutil", "addPartition")), d.writes, rule)
                continue
            for p in pp.parts:  # a rule that coincides with the measured one for these sizes: everything is where planned
                self.assertIsNotNone(P._find(d.g, p.type_guid.hex(), p.first, p.last), (rule, p))
        # the rules that really differ for this layout are among them
        d = F.FakeDisk(F.gpt(), rule="gap128")
        with self.assertRaises(P.ApplyError):
            P.apply(plan(F.gpt())[1], d.read_gpt, d)
        self.assertEqual(d.writes, 1)

    def test_oversized_request_shortened_by_diskutil_is_caught(self):
        g = F.gpt()
        d = F.FakeDisk(g)
        _, pp = plan(g)
        s = next(x for x in pp.steps if x.id == "add-stub")
        bad = P.Step(s.id, s.kind, s.cmd[:-1] + ("%dB" % (int(s.cmd[-1][:-1]) + 100 * 4096 * 256),), s.target, s.expect)
        pp.steps[pp.steps.index(s)] = bad
        with self.assertRaises(P.ApplyError):  # pre-command check: the rule gives another range than the plan
            P.apply(pp, d.read_gpt, d)
        self.assertEqual(d.writes, 0)


class Recording(unittest.TestCase):
    """F3/F5/F7/F15: what was created is known and durable before anything else runs."""

    def test_each_created_partition_recorded_before_the_next_command(self):
        g = F.gpt()
        d = F.FakeDisk(g)
        _, pp = plan(g)
        order = []
        orig = d.__call__

        def spy(argv, **kw):
            argv = tuple(argv)
            if argv[0] in ("newfs_msdos",) or argv[:2] == ("diskutil", "addPartition"):
                order.append(("cmd", argv[1] if argv[0] == "diskutil" else "newfs"))
            return orig(argv, **kw)
        rec = {}
        P.apply(pp, d.read_gpt, spy, record=lambda n, raw: (order.append(("rec", n)), rec.__setitem__(n, raw)))
        self.assertEqual([x for x in order if x[0] == "rec"], [("rec", "stub"), ("rec", "esp")])
        # the stub is recorded before the ESP command, the ESP before the format
        self.assertLess(order.index(("rec", "stub")), order.index(("cmd", "addPartition"), 1))
        self.assertLess(order.index(("rec", "esp")), order.index(("cmd", "newfs")))
        for p in pp.parts:
            e = P._find(d.g, p.type_guid.hex(), p.first, p.last)
            self.assertEqual(rec[p.name], e.raw.hex())

    def test_command_that_wrote_but_reports_failure_is_still_recorded(self):
        g = F.gpt()
        d = F.FakeDisk(g, fail_after_write=True)
        _, pp = plan(g)
        rec = {}
        with self.assertRaises(P.ApplyError):
            P.apply(pp, d.read_gpt, d, record=lambda n, raw: rec.__setitem__(n, raw))
        self.assertEqual(list(rec), ["stub"])
        self.assertEqual(d.writes, 1)

    def test_crash_between_command_and_record_is_adopted_on_resume(self):
        g = F.gpt()
        d = F.FakeDisk(g)
        _, pp = plan(g)

        def boom(n, raw):
            raise KeyboardInterrupt("killed while recording")
        with self.assertRaises(KeyboardInterrupt):
            P.apply(pp, d.read_gpt, d, record=boom)
        rec = {}
        P.apply(pp, d.read_gpt, d, record=lambda n, raw: rec.__setitem__(n, raw))
        self.assertEqual(sorted(rec), ["esp", "stub"])  # the stub was found at its planned LBAs and recorded now
        self.assertEqual(d.writes, 3)

    def test_extra_entry_created_by_diskutil_stops_the_run(self):
        g = F.gpt()
        extra = G.entry(G.T_BASIC, G.uid(4242), 40_620_000, 40_620_100)
        d = F.FakeDisk(g, extra_entry=extra)
        _, pp = plan(g)
        rec = {}
        with self.assertRaises(P.ApplyError) as c:
            P.apply(pp, d.read_gpt, d, record=lambda n, raw: rec.__setitem__(n, raw))
        self.assertIn("unknown new partition", str(c.exception))
        self.assertEqual(d.writes, 1)  # nothing further was started

    def test_foreign_new_entry_on_resume_is_refused_before_any_command(self):
        g = F.gpt()
        _, pp = plan(g)
        g2 = gptread.add_entry(g, G.entry(G.T_BASIC, G.uid(5001), 40_620_000, 40_620_100))
        d = F.FakeDisk(g2)
        with self.assertRaises(P.ApplyError):
            P.apply(pp, d.read_gpt, d)
        self.assertEqual(d.writes, 0)

    def test_sigint_during_a_command_lets_it_finish_and_records(self):
        import os
        import signal
        g = F.gpt()
        d = F.FakeDisk(g)
        _, pp = plan(g)
        orig = d.__call__
        sent = []

        def run(argv, **kw):
            argv = tuple(argv)
            r = orig(argv, **kw)
            if argv[:2] == ("diskutil", "addPartition") and not sent:
                sent.append(1)
                self.assertTrue(kw.get("start_new_session"))
                os.kill(os.getpid(), signal.SIGINT)
            return r
        rec = {}
        with self.assertRaises(P.ApplyInterrupted):
            P.apply(pp, d.read_gpt, run, record=lambda n, raw: rec.__setitem__(n, raw))
        self.assertEqual(list(rec), ["stub"])
        self.assertEqual(d.writes, 1)

    def test_format_step_remembered_through_on_step(self):
        g = F.gpt()
        d = F.FakeDisk(g)
        _, pp = plan(g)
        steps = []
        P.apply(pp, d.read_gpt, d, on_step=steps.append)
        self.assertIn("format-esp", steps)
        d.log.clear()
        P.apply(pp, d.read_gpt, d, done={"format-esp"})
        self.assertFalse([a for a in d.log if a[0] == "newfs_msdos"])


class Lba512(unittest.TestCase):
    def setUp(self):
        os.environ["OB_TEST_IMAGE"] = "1"

    def tearDown(self):
        del os.environ["OB_TEST_IMAGE"]

    def test_image_table_roundtrips_and_plans_in_512_blocks(self):
        mib = 2048
        ents = [G.entry(G.T_APFS, G.uid(1), 40, 3_339_327)]
        g = gptread.Gpt(16_777_216, b"\x5a" * 16, tuple(gptread.Entry(i, e) for i, e in enumerate(ents)), 512)
        raw = gptread.encode(g)
        self.assertEqual(gptread.parse_dump(raw, 512).entries, g.entries)
        pp = P.plan(g, [], dict(stub_bytes=GIB, esp_bytes=300 * MIB, stub_only=True, no_log=True))
        s = part(pp, "esp")
        self.assertEqual(s.first, 3_339_328)  # right after the entry, as diskutil does for an ESP
        self.assertEqual(s.nbytes % MIB, 0)
        self.assertEqual(pp.lba, 512)

    def test_512_refused_without_the_switch(self):
        del os.environ["OB_TEST_IMAGE"]
        try:
            with self.assertRaises(gptread.GptError):
                gptread.parse_dump(b"\0" * 512 * 70, 512)
        finally:
            os.environ["OB_TEST_IMAGE"] = "1"


if __name__ == "__main__":
    unittest.main()
