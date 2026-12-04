# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Boot proof from a gate output directory (`--boot-proof`): the s8 gate of live-adopt.sh judged the stub's first boot with
gatelines.py --gate g4c1; verify / remove-legacy accept that result instead of the disk log. Synthetic directories only."""
import os
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(HERE)), "tools", "obinstall", "src"))

import boot_proof  # noqa: E402
import verify  # noqa: E402

ID8 = "a1b2c3d4"
GATELINES = ("PASS obslot   obslot: id=%s vgid=ok mode=2 src=measured\nPASS window   window=0x1000-0x2000\n"
             "PASS mtfw     mtfw: load ok src=slot\nPASS wlan     wlan: fw ok src=esp pin=slot\ngate g4c1: PASS\n" % ID8)
REPORT = "PASS profile-line\nPASS keyset-line\nPASS gatelines\nGATE live-adopt-s8: PASS\n"


def mk(tmp, gatelines=GATELINES, report=REPORT):
    if gatelines is not None:
        with open(os.path.join(tmp, "gatelines.txt"), "w") as f:
            f.write(gatelines)
    if report is not None:
        with open(os.path.join(tmp, "report.txt"), "w") as f:
            f.write(report)
    return tmp


class Proof(unittest.TestCase):
    def setUp(self):
        self.t = tempfile.TemporaryDirectory()
        self.addCleanup(self.t.cleanup)

    def test_pass(self):
        ok, why = boot_proof.check(mk(self.t.name), ID8)
        self.assertTrue(ok, why)

    def test_other_id_refused(self):
        ok, why = boot_proof.check(mk(self.t.name), "00000000")
        self.assertFalse(ok)
        self.assertIn("00000000", why)

    def test_gatelines_fail_refused(self):
        ok, _ = boot_proof.check(mk(self.t.name, GATELINES.replace("gate g4c1: PASS", "gate g4c1: FAIL (wlan)")), ID8)
        self.assertFalse(ok)

    def test_report_fail_refused(self):
        ok, _ = boot_proof.check(mk(self.t.name, report=REPORT + "FAIL keyset-line (x)\n"), ID8)
        self.assertFalse(ok)

    def test_report_not_s8_refused(self):
        ok, _ = boot_proof.check(mk(self.t.name, report="GATE live-adopt-rollback: PASS\n"), ID8)
        self.assertFalse(ok)

    def test_g4c1_gate_name_missing_refused(self):
        ok, _ = boot_proof.check(mk(self.t.name, "PASS obslot obslot: id=%s vgid=ok\n" % ID8), ID8)
        self.assertFalse(ok)

    def test_missing_files_and_dir(self):
        self.assertFalse(boot_proof.check(mk(self.t.name, gatelines=None), ID8)[0])
        self.assertFalse(boot_proof.check(os.path.join(self.t.name, "nope"), ID8)[0])


class VerifyWithProof(unittest.TestCase):
    SEAL = {"install_id8": ID8, "vgid": "11111111-2222-3333-4444-555555555555", "object_md5": "0" * 32, "mode": 2,
            "window_line": "window=0x1000-0x2000", "keyset_line": "sb: keyset pk=aa kek=bb db=cc", "nvram_skipped": True}

    def setUp(self):
        self.t = tempfile.TemporaryDirectory()
        self.addCleanup(self.t.cleanup)

    def run_v(self, proof, read_log=None):
        import subprocess
        from types import SimpleNamespace

        def run(argv, **kw):
            return SimpleNamespace(returncode=1, stdout=b"", stderr=b"")
        out = []
        rc, ch = verify.run_verify(self.SEAL, run, read_log, lambda v, w: "0" * 32, lambda: (True, False), out.append, boot_proof=proof)
        return rc, {c.name: c for c in ch}

    def test_proof_replaces_log_checks(self):
        def boom():
            raise AssertionError("the disk log must not be read when a boot proof is given")
        rc, ch = self.run_v(mk(self.t.name), boom)
        self.assertEqual(ch["boot-proof"].status, "pass")
        self.assertFalse([n for n in ch if n.startswith("log-")])

    def test_bad_proof_fails(self):
        rc, ch = self.run_v(mk(self.t.name, GATELINES.replace(ID8, "ffffffff")))
        self.assertEqual(ch["boot-proof"].status, "fail")
        self.assertEqual(rc, 1)

    def test_log_wlan_not_a_disk_log_check(self):
        rc, ch = self.run_v(None, lambda: "obslot: id=%s vgid=ok mode=2 src=measured\nwindow=0x1000-0x2000\n"
                            "mtfw: load ok src=slot\nsb: keyset pk=aa kek=bb db=cc\n" % ID8)
        self.assertNotIn("log-wlan", ch)
        self.assertEqual(ch["log-keyset"].status, "pass")


if __name__ == "__main__":
    unittest.main()
