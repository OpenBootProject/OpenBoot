# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import os
import sys
import contextlib
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from fakes import gptfake as F  # noqa: E402
import derive  # noqa: E402
import gptread  # noqa: E402
import partition as P  # noqa: E402
import predict as PR  # noqa: E402

G = F.G
VG_NEW = b"\x42" * 16
OPTS = {"stub_bytes": 2_500_000_000, "stub_only": True, "no_log": True}


def drop_r6():
    """R6 (esp-outside) is gone from derive (Task 4.1 / 3.6): nothing to switch off. Kept as a no-op so the call sites read the same."""
    return contextlib.nullcontext()


def setup():
    g = F.gpt()
    pp = P.plan(g, [F.legacy_slot(g)], OPTS)
    return g, pp, P.simulate(g, pp)


def slots_for(g, pp, post):
    return [("legacy", F.legacy_slot(g)), ("new", PR.new_slot(post, pp, VG_NEW, F.NGUID, F.EUI))]


class Predict(unittest.TestCase):
    def test_predict_legacy_apple_entries_new_window(self):
        g, pp, post = setup()
        with drop_r6():
            v = PR.run(post, slots_for(g, pp, post))
        self.assertEqual([(x.install, x.verdict) for x in v], [("legacy", "apple-entries"), ("new", "window")])

    def test_predict_refuses_on_geometry_verdict(self):
        g, pp, post = setup()
        # a new entry that straddles the end of the legacy area: not an acceptable Apple-set difference
        bad = gptread.add_entry(post, G.entry(G.T_APFS, G.uid(9001), F.AREA[1] - 100, F.AREA[1] + 100))
        # (the table is not a valid disk, only the verdict logic is asked)
        with drop_r6(), self.assertRaises(PR.PredictRefused) as c:
            PR.run(bad, slots_for(g, pp, post))
        self.assertTrue(any(v.verdict == "straddle" and not v.allowed for v in c.exception.verdicts))
        self.assertIn("before-write", str(c.exception))

    def test_predict_refuses_a_new_entry_inside_an_area(self):
        g, pp, post = setup()
        # replace the legacy WinRE by an APFS entry of the same range: a non-Windows type inside the area
        ents = [e.raw for e in post.entries if e.first != 39_500_001] + [G.entry(G.T_APFS, G.uid(9003), 39_500_001, 39_999_999)]
        tampered = F.gpt(ents)
        with drop_r6(), self.assertRaises(PR.PredictRefused) as c:
            PR.run(tampered, slots_for(g, pp, post)[:1])
        self.assertEqual(c.exception.verdicts[0].verdict, "type")

    def test_apple_entry_resized_by_one_is_refused(self):
        g, pp, post = setup()
        e = post.entries[1]  # the macOS container, outside every area: its raw bytes are in the legacy slot
        raw = bytearray(e.raw)
        raw[40:48] = (e.last - 1).to_bytes(8, "little")
        bad = gptread.with_entries(post, [gptread.Entry(x.index, bytes(raw)) if x is e else x for x in post.entries])
        with drop_r6():
            v = PR.verdict_for(F.legacy_slot(g), bad)
        self.assertEqual(v, "apple-entries")  # same count, bytes differ ...
        self.assertFalse(P.compare_apple(post, bad).ok)  # ... and the byte compare catches it before anything else
        # the gate for a table where it is *not* allowed: the new slot sealed against the right bytes sees a mismatch
        s = PR.new_slot(post, pp, VG_NEW, F.NGUID, F.EUI)
        with drop_r6():
            self.assertEqual(PR.verdict_for(s, bad), "apple-entries")

    def test_predict_repeated_after_write(self):
        g, pp, post = setup()
        d = F.FakeDisk(g)
        with drop_r6():
            pre = PR.run(post, slots_for(g, pp, post))
            real = P.apply(pp, d.read_gpt, d)
            again = PR.recheck(pre, real, slots_for(g, pp, real))
        self.assertEqual([v.verdict for v in again], [v.verdict for v in pre])

    def test_after_write_difference_stops_and_prints_rollback(self):
        g, pp, post = setup()

        def tamper(d):
            if d.writes == 2:  # after the ESP: someone adds a Windows-looking entry inside the legacy area
                d.g = gptread.add_entry(d.g, G.entry(G.T_APFS, G.uid(9100), 30_160_256, 30_160_258))
        d = F.FakeDisk(g, tamper=tamper)
        with drop_r6():
            pre = PR.run(post, slots_for(g, pp, post))
            with self.assertRaises(P.ApplyError):  # apply itself now refuses the unplanned new entry
                P.apply(pp, d.read_gpt, d)
            real = d.read_gpt()  # the prediction gate on that table is a stop as well
            with self.assertRaises((PR.PredictRefused, PR.PredictChanged)) as c:
                PR.recheck(pre, real, slots_for(g, pp, real))
        self.assertIn("after-write", str(c.exception)) if isinstance(c.exception, PR.PredictRefused) else \
            self.assertIn("remove --stub-only", str(c.exception))

    def test_changed_but_allowed_verdict_is_still_a_stop(self):
        g, pp, post = setup()
        with drop_r6():
            pre = PR.run(post, slots_for(g, pp, post))
        flipped = [PR.Verdict("legacy", "window", True), pre[1]]
        with drop_r6(), self.assertRaises(PR.PredictChanged) as c:
            PR.recheck(flipped, post, slots_for(g, pp, post))
        self.assertIn("remove --stub-only", str(c.exception))

    def test_several_installs_each_get_a_verdict(self):
        g, pp, post = setup()
        other = dict(F.legacy_slot(g), vgid=b"\x55" * 16)
        with drop_r6():
            v = PR.run(post, slots_for(g, pp, post) + [("other", other)])
        self.assertEqual(len(v), 3)

    def test_install_with_wrong_disk_is_refused(self):
        g, pp, post = setup()
        other = dict(F.legacy_slot(g), disk_guid=b"\x01" * 16)
        with drop_r6(), self.assertRaises(PR.PredictRefused):
            PR.run(post, slots_for(g, pp, post) + [("alien", other)])


if __name__ == "__main__":
    unittest.main()
