# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""step2gen: staging, update (keeps the rollback), rollback swap, dry runs, refusals. Synthetic objects, temporary directories."""
import hashlib
import os
import re
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(HERE)), "tools", "obinstall", "src"))
import step2gen as g  # noqa: E402

VG = "11111111-2222-3333-4444-555555555555"
N = g.KC_SIZE


def mkobj(path, tag, pkg=True, slot=True):
    b = bytearray(N)
    b[:len(tag)] = tag
    if pkg:
        b[g.PKG_OFF:g.PKG_OFF + 8] = b"OBFDPKG1"
    if slot:
        b[g.PKG_OFF + 16384:g.PKG_OFF + 16392] = b"OBSLOT01"
    with open(path, "wb") as f:
        f.write(b)
    return hashlib.md5(b).hexdigest()


class T(unittest.TestCase):
    def setUp(self):
        self.t = tempfile.TemporaryDirectory()
        self.addCleanup(self.t.cleanup)
        d = self.t.name
        self.m = {n: mkobj(os.path.join(d, n), n.encode()) for n in ("a", "b", "c")}
        self.sys = os.path.join(d, "sys")
        os.makedirs(self.sys)
        self.out = []

    def p(self, n):
        return os.path.join(self.t.name, n)

    def stage(self, rb=None):
        return g.stage_objects(self.sys, self.p("a"), VG, "26.3 (stub)", "26.3", self.p(rb) if rb else None, out=self.out.append)

    def script(self):
        return open(os.path.join(self.sys, g.APP, "Contents/Resources/step2.sh")).read()

    def md5_at(self, rel):
        return hashlib.md5(open(os.path.join(self.sys, "OpenBoot", rel), "rb").read()).hexdigest()

    def test_stage_first_install_has_no_rollback(self):
        r = self.stage()
        self.assertEqual(r, {"object": self.m["a"], "rollback": None})
        s = self.script()
        self.assertIn("OBJ_MD5=" + self.m["a"], s)
        self.assertIn("RB_MD5=\n", s)
        self.assertFalse(os.path.exists(os.path.join(self.sys, "OpenBoot", "rollback")))
        self.assertIsNone(re.search(r"@OB_[A-Z0-9_]+@", s))

    def test_stage_bakes_sha256_and_rollback(self):
        self.stage("b")
        s = self.script()
        sha = hashlib.sha256(open(self.p("a"), "rb").read()).hexdigest()
        self.assertIn("OBJ_SHA256=" + sha, s)
        self.assertIn("RB_MD5=" + self.m["b"], s)
        common = open(os.path.join(self.sys, g.APP, "Contents/Resources/ob-common.sh")).read()
        self.assertIn('OB_KNOWN="%s=%s"' % (self.m["b"], self.m["b"][:9]), common)
        self.assertIn("OB_NEW_MD5=" + self.m["a"], common)

    def test_app_file_modes(self):
        self.stage()
        for rel in ("Contents/Resources/step2.sh", "Contents/MacOS/launch.sh", "Contents/Resources/ob-common.sh"):
            self.assertTrue(os.access(os.path.join(self.sys, g.APP, rel), os.X_OK), rel)
        self.assertFalse(os.access(os.path.join(self.sys, g.APP, "Contents/Info.plist"), os.X_OK))

    def test_update_keeps_rollback(self):
        self.stage("b")
        r = g.update(self.sys, self.p("c"), VG, "26.3 (stub)", "26.3", expect_current_md5=self.m["a"], out=self.out.append)
        self.assertEqual(r, {"object": self.m["c"], "rollback": self.m["a"]})
        self.assertEqual(self.md5_at("openboot-nobx-kc.macho"), self.m["c"])
        self.assertEqual(self.md5_at("rollback/openboot-nobx-kc.macho"), self.m["a"])
        self.assertIn("RB_MD5=" + self.m["a"], self.script())
        self.assertFalse(any(f.endswith(".part") for _, _, fs in os.walk(self.sys) for f in fs))

    def test_update_refuses_unrecorded_current(self):
        self.stage()
        with self.assertRaisesRegex(g.Step2Error, "not the recorded one"):
            g.update(self.sys, self.p("c"), VG, "x", "y", expect_current_md5=self.m["b"], out=self.out.append)
        self.assertEqual(self.md5_at("openboot-nobx-kc.macho"), self.m["a"])

    def test_update_refuses_same_and_bad_objects(self):
        self.stage()
        with self.assertRaisesRegex(g.Step2Error, "already staged"):
            g.update(self.sys, self.p("a"), VG, "x", "y", out=self.out.append)
        mkobj(self.p("noslot"), b"n", slot=False)
        with self.assertRaisesRegex(g.Step2Error, "OBSLOT01"):
            g.update(self.sys, self.p("noslot"), VG, "x", "y", out=self.out.append)
        mkobj(self.p("nopkg"), b"p", pkg=False)
        with self.assertRaisesRegex(g.Step2Error, "OBFDPKG1"):
            g.update(self.sys, self.p("nopkg"), VG, "x", "y", out=self.out.append)
        with open(self.p("short"), "wb") as f:
            f.write(b"x" * 100)
        with self.assertRaisesRegex(g.Step2Error, "size"):
            g.stage_objects(self.sys, self.p("short"), VG, "x", "y", out=self.out.append)
        self.assertEqual(self.md5_at("openboot-nobx-kc.macho"), self.m["a"])

    def test_rollback_swaps_and_is_reversible(self):
        self.stage("b")
        g.rollback(self.sys, VG, "26.3 (stub)", "26.3", out=self.out.append)
        self.assertEqual(self.md5_at("openboot-nobx-kc.macho"), self.m["b"])
        self.assertEqual(self.md5_at("rollback/openboot-nobx-kc.macho"), self.m["a"])
        self.assertIn("OBJ_MD5=" + self.m["b"], self.script())
        g.rollback(self.sys, VG, "26.3 (stub)", "26.3", out=self.out.append)
        self.assertEqual(self.md5_at("openboot-nobx-kc.macho"), self.m["a"])

    def test_rollback_without_rollback_object_refused(self):
        self.stage()
        with self.assertRaisesRegex(g.Step2Error, "no rollback"):
            g.rollback(self.sys, VG, "x", "y", out=self.out.append)

    def test_dryrun_prints_only(self):
        r = g.stage_objects(self.sys, self.p("a"), VG, "26.3 (stub)", "26.3", dry=True, out=self.out.append)
        self.assertEqual(r["object"], self.m["a"])
        self.assertEqual(os.listdir(self.sys), [])
        self.stage("b")
        before = sorted(os.walk(self.sys))
        g.update(self.sys, self.p("c"), VG, "26.3 (stub)", "26.3", dry=True, out=self.out.append)
        g.rollback(self.sys, VG, "26.3 (stub)", "26.3", dry=True, out=self.out.append)
        self.assertEqual(sorted(os.walk(self.sys)), before)
        self.assertEqual(self.md5_at("openboot-nobx-kc.macho"), self.m["a"])
        self.assertTrue(any("dry run" in l for l in self.out))

    def test_bad_ids_refused(self):
        with self.assertRaisesRegex(g.Step2Error, "UUID"):
            g.finish_app_files("not-a-uuid", "0" * 32, "0" * 64, None, "a", "b")
        with self.assertRaisesRegex(g.Step2Error, "version"):
            g.finish_app_files(VG, "0" * 32, "0" * 64, None, "a'; rm -rf /; '", "b")
        with self.assertRaisesRegex(g.Step2Error, "digest"):
            g.finish_app_files(VG, "XYZ", "0" * 64, None, "a", "b")
        with self.assertRaisesRegex(g.Step2Error, "rollback"):
            g.finish_app_files(VG, "0" * 32, "0" * 64, ("../x", "0" * 32, "0" * 64), "a", "b")

    def test_main_cli(self):
        rc = g.main(["stage", "--sys", self.sys, "--vgid", VG, "--stub-version", "26.3 (stub)", "--restored-version", "26.3",
                     "--object", self.p("a"), "--dry-run"], out=self.out.append)
        self.assertEqual(rc, 0)
        rc = g.main(["rollback", "--sys", self.sys, "--vgid", VG, "--stub-version", "a", "--restored-version", "b"], out=self.out.append)
        self.assertEqual(rc, 2)


    def test_policy_and_test_bake(self):
        self.stage()
        s = self.script()
        self.assertIn("POLICY='-n'\n", s)
        self.assertIn("OB_TESTMODE=0\n", s)
        g.stage_objects(self.sys, self.p("a"), VG, "26.3 (stub)", "26.3", None, out=self.out.append, adopt=True, test=True)
        s = self.script()
        self.assertIn("POLICY='-n -k'\n", s)
        self.assertIn("OB_TESTMODE=1\n", s)

    def test_update_and_rollback_keep_the_bake(self):
        g.stage_objects(self.sys, self.p("a"), VG, "26.3 (stub)", "26.3", None, out=self.out.append, adopt=True)
        g.update(self.sys, self.p("b"), VG, "26.3 (stub)", "26.3", out=self.out.append)
        self.assertIn("POLICY='-n -k'\n", self.script())
        g.rollback(self.sys, VG, "26.3 (stub)", "26.3", out=self.out.append)
        self.assertIn("POLICY='-n -k'\n", self.script())
        self.assertIn("OB_TESTMODE=0\n", self.script())

if __name__ == "__main__":
    unittest.main()
