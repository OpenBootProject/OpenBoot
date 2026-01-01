# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import hashlib
import os
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
MKKIT = os.path.join(ROOT, "tools", "install", "mkkit.py")
VG = "11111111-2222-3333-4444-555555555555"
UUID = re.compile(r"[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}")


def run(*a):
    return subprocess.run([sys.executable, "-I", MKKIT, *a], capture_output=True, text=True)


class T(unittest.TestCase):
    def setUp(self):
        self.d = tempfile.TemporaryDirectory()
        self.addCleanup(self.d.cleanup)
        self.obj = self.mk("obj", b"\x01")
        self.rb = self.mk("rb", b"\x02")
        self.out = os.path.join(self.d.name, "out")

    def mk(self, name, fill, size=50331648):
        p = os.path.join(self.d.name, name)
        with open(p, "wb") as f:
            f.write(fill * 4096 + b"\0" * (size - 4096))
        return p

    def gen(self, *extra):
        return run("--object", self.obj, "--vgid", VG, "--volume", "/Volumes/OpenBoot", "--out", self.out, *extra)

    def test_no_rollback(self):
        r = self.gen()
        self.assertEqual(r.returncode, 2)
        self.assertIn("rollback object required", r.stderr)

    def test_sums_and_scripts(self):
        r = self.gen("--rollback", "abc123=" + self.rb)
        self.assertEqual(r.returncode, 0, r.stderr)
        k = os.path.join(self.out, "obinstall")
        for line in open(os.path.join(k, "MD5SUMS")):
            h, n = line.rstrip("\n").split("  ")
            self.assertEqual(hashlib.md5(open(os.path.join(k, n), "rb").read()).hexdigest(), h, n)
        for line in open(os.path.join(k, "SHA256SUMS")):
            h, n = line.rstrip("\n").split("  ")
            self.assertEqual(hashlib.sha256(open(os.path.join(k, n), "rb").read()).hexdigest(), h, n)
        for n in ("install-kc.sh", "install.sh", "rollback.sh", "rollback-abc123.sh"):
            self.assertTrue(os.access(os.path.join(k, n), os.X_OK), n)
        kc = open(os.path.join(k, "install-kc.sh")).read()
        self.assertIn(VG, kc)
        self.assertIn("/Volumes/OpenBoot", kc)
        self.assertEqual({u.upper() for u in UUID.findall(kc)}, {VG})
        self.assertNotIn("@OB_", kc)
        self.assertNotIn("m1n1boot", kc)
        self.assertTrue(os.path.isfile(os.path.join(self.out, "OWNER-1TR.md")))
        self.assertIn(VG, open(os.path.join(self.out, "OWNER-1TR.md")).read())
        rb = open(os.path.join(k, "rollback.sh")).read()
        self.assertIn("rollback-abc123/", rb)

    def test_default_tag_is_md5_prefix(self):
        r = self.gen("--rollback", self.rb)
        self.assertEqual(r.returncode, 0, r.stderr)
        md5 = hashlib.md5(open(self.rb, "rb").read()).hexdigest()
        self.assertTrue(os.path.isfile(os.path.join(self.out, "obinstall", "rollback-%s.sh" % md5[:9])))

    def test_bad_size(self):
        small = self.mk("small", b"\x03", 4096)
        r = run("--object", small, "--rollback", self.rb, "--vgid", VG, "--volume", "/Volumes/OpenBoot", "--out", self.out)
        self.assertEqual(r.returncode, 3)
        self.assertIn("50331648", r.stderr)

    def test_bad_vgid_and_volume(self):
        r = run("--object", self.obj, "--rollback", self.rb, "--vgid", "nope", "--volume", "/Volumes/X", "--out", self.out)
        self.assertEqual(r.returncode, 2)
        r = run("--object", self.obj, "--rollback", self.rb, "--vgid", VG, "--volume", "/Volumes/a b", "--out", self.out)
        self.assertEqual(r.returncode, 2)


if __name__ == "__main__":
    unittest.main()
