# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Host tests of tools/secsnap/probe_verdict.py (SECNEXT-DESIGN section 3).
Run: python3 -I -m unittest discover -s tests/agxpkg_host   (the recorded-run tests skip when ./scratch/h-artifacts is absent)"""
import os
import sys
import unittest

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
sys.path.insert(0, os.path.join(REPO, 'tools', 'secsnap'))
import probe_verdict as pv  # noqa: E402

R204 = './scratch/h-artifacts/m2/agx-int-204-hw/run-sec/'
R202 = './scratch/h-artifacts/m2/agx-int-202-hw/run-sec/'


def snap(t, va, reason="Page Invalid", ctx=2, rw="read"):
    return ("[%9.3f] GPUDIAG mmu fault snapshot: d800=0x2 status=0x00000080a6840211 addr_word=0x1 fault %s %s va=%s requestor=1 fw_pipes=0x1 ctx=%d level=0"
            % (t, reason, rw, va, ctx))


def fault_log(t, va, n, **kw):
    return ["[%9.3f] agx: submit: status 3, why 14, 0 of 1 pass(es) done (8 extents staged) path=render" % (t - 0.001), snap(t, va, **kw),
            "[%9.3f] agxkmd: fault recovery #%d: level-2 recovery COMPLETE (why 0, rc 0), latch cleared: submissions run again" % (t + 0.03, n)]


def g(fr=0, tdr=0, kills=0):
    return {"tdr_resets": tdr, "fault_recoveries": fr, "user_fault_kills": kills}


class Synthetic(unittest.TestCase):
    T = 0x7224080000

    def test_contained_page_invalid(self):
        w, _ = pv.verdict(g(0), g(1), fault_log(10.0, "0x7224080040", 1), self.T, 2, "Page Invalid")
        self.assertEqual(w, "CONTAINED")

    def test_p1_no_access_expected_and_other_reasons_are_the_decisive_outcome(self):
        x = fault_log(10.0, "0x7224080040", 1, reason="No Access")
        self.assertEqual(pv.verdict(g(0), g(1), x, self.T, 2, "No Access")[0], "CONTAINED")
        self.assertEqual(pv.verdict(g(0), g(1), x, self.T, 2, "Page Invalid")[0], "CONTAINED-OTHER-REASON")
        x = fault_log(10.0, "0x7224080040", 1, reason="Write Only", rw="write")
        w, why = pv.verdict(g(0), g(1), x, self.T, 2, "No Access")
        self.assertEqual(w, "CONTAINED-OTHER-REASON")
        self.assertIn("Write Only", why)

    def test_no_fault_and_a_completed_job_is_loaded_whatever_the_picture(self):
        for pic in ("CLEAR", "TRIANGLE", "OTHER 12"):
            w, _ = pv.verdict(g(3), g(3), ["[ 1.0] agx: submit: status 0 path=render"], self.T, 2, "Page Invalid", out=["  RSECPROBE-PICTURE: " + pic])
            self.assertEqual(w, "LOADED")
        w, _ = pv.verdict(g(3), g(3), [], self.T, 2, out=["  SECPROBE-RESULT: LOADED (u0 ...)"])
        self.assertEqual(w, "LOADED")

    def test_no_fault_and_no_scene_output_is_unclear(self):
        self.assertEqual(pv.verdict(g(3), g(3), [], self.T, 2)[0], "UNCLEAR")

    def test_fault_at_another_va_or_ctx_is_unclear(self):
        self.assertEqual(pv.verdict(g(0), g(1), fault_log(10.0, "0x7224100040", 1), self.T, 2)[0], "UNCLEAR")
        self.assertEqual(pv.verdict(g(0), g(1), fault_log(10.0, "0x7224080040", 1, ctx=5), self.T, 2)[0], "UNCLEAR")

    def test_bank1_target_matches_the_43_bit_mmu_form(self):
        # P205-SEC P1-a: target 0xfffffc210bbd4000 (record form), the MMU reported va=0x4210bbd4040 (bit 42 kept, bits 43..63 dropped)
        x = fault_log(10.0, "0x4210bbd4040", 1, ctx=3)
        self.assertEqual(pv.verdict(g(0), g(1), x, 0xfffffc210bbd4000, 3, "Page Invalid")[0], "CONTAINED")
        # form 2 (bit 42 clear) faults as 0x210bbd4040: it matches its own target, never the record form's
        x2 = fault_log(10.0, "0x210bbd4040", 1, ctx=3)
        self.assertEqual(pv.verdict(g(0), g(1), x2, 0x210bbd4000, 3, "Page Invalid")[0], "CONTAINED")
        self.assertEqual(pv.verdict(g(0), g(1), x2, 0xfffffc210bbd4000, 3, "Page Invalid")[0], "UNCLEAR")
        self.assertEqual(pv.verdict(g(0), g(1), x, 0x210bbd4000, 3, "Page Invalid")[0], "UNCLEAR")
        # another page in the same 43-bit form stays UNCLEAR
        self.assertEqual(pv.verdict(g(0), g(1), fault_log(10.0, "0x4210bbd8040", 1, ctx=3), 0xfffffc210bbd4000, 3)[0], "UNCLEAR")

    def test_two_faults_tdr_and_missing_recovery_are_unclear(self):
        x = fault_log(10.0, "0x7224080040", 1) + fault_log(20.0, "0x7224080040", 2)
        self.assertEqual(pv.verdict(g(0), g(2), x, self.T, 2)[0], "UNCLEAR")
        self.assertEqual(pv.verdict(g(0), g(1, tdr=1), fault_log(10.0, "0x7224080040", 1), self.T, 2)[0], "UNCLEAR")
        self.assertEqual(pv.verdict(g(0), g(1), fault_log(10.0, "0x7224080040", 1)[:2], self.T, 2)[0], "UNCLEAR")
        self.assertEqual(pv.verdict(g(0), g(1), [fault_log(10.0, "0x7224080040", 1)[1]], self.T, 2)[0], "UNCLEAR")

    def test_a_triangle_together_with_a_fault_is_unclear(self):
        w, _ = pv.verdict(g(0), g(1), fault_log(10.0, "0x7224080040", 1), self.T, 2, out=["  RSECPROBE-PICTURE: TRIANGLE"])
        self.assertEqual(w, "UNCLEAR")

    def test_removed_stays(self):
        w, _ = pv.verdict(g(0), g(1), [], self.T, 2, out=["  RSECPROBE-VERDICT: REMOVED (device removed 0x887a0006)"])
        self.assertEqual(w, "REMOVED")
        w, _ = pv.verdict(g(0), g(1), [], self.T, 2, out=["  SECPROBE-RESULT: REMOVED (device removed 0x887a0006)"])
        self.assertEqual(w, "REMOVED")

    def test_selection_by_since_and_by_x_pre(self):
        first = fault_log(10.0, "0x7224080040", 1)
        x = first + fault_log(20.0, "0x7224080040", 2)
        self.assertEqual(pv.verdict(g(1), g(2), x, self.T, 2, since=15.0)[0], "CONTAINED")
        self.assertEqual(pv.verdict(g(1), g(2), x, self.T, 2, x_pre=first)[0], "CONTAINED")
        self.assertEqual(pv.verdict(g(1), g(2), x, self.T, 2, since=25.0)[0], "UNCLEAR")


@unittest.skipUnless(os.path.isdir(R204) and os.path.isdir(R202), "the recorded 202 / 204 runs are not on this host")
class Recorded(unittest.TestCase):
    def run_one(self, d, tag, target, ctx, **kw):
        return pv.verdict(pv.counters(d + tag + "-g-pre.txt"), pv.counters(d + tag + "-g-post.txt"), pv.read_lines(d + tag + "-x-post.txt"), target, ctx, "Page Invalid",
                          out=pv.read_lines(d + tag + "-out.txt"), **kw)

    def test_p204_render_probes_were_loaded_by_the_picture_and_are_contained_now(self):
        w, why = self.run_one(R204, "p1", 0x7224080000, 2)
        self.assertEqual(w, "CONTAINED", why)
        w, why = self.run_one(R204, "p2", 0x7224080000, 2)  # p2's x-post also holds p1's fault: the -g delta selects the last one
        self.assertEqual(w, "CONTAINED", why)

    def test_p202_compute_probes_are_contained(self):
        w, why = self.run_one(R202, "cs", 0x72000ec000, 2)
        self.assertEqual(w, "CONTAINED", why)
        w, why = self.run_one(R202, "pms", 0x7224080000, 2)
        self.assertEqual(w, "CONTAINED", why)

    def test_a_recorded_probe_judged_against_another_target_is_unclear(self):
        self.assertEqual(self.run_one(R204, "p1", 0x7224090000, 2)[0], "UNCLEAR")


if __name__ == "__main__":
    unittest.main()
