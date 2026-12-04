# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Synthetic positives and negatives for the firmware tripwire; no real firmware is involved."""
import hashlib
import io
import os
import subprocess
import sys
import tarfile
import tempfile
import unittest
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
SCAN = os.path.join(ROOT, "tools", "release", "scan_no_firmware.py")
REPRO = os.path.join(ROOT, "tools", "release", "repro.sh")

FTAB = b"\x00" * 0x20 + b"rkosftab" + b"\x00" * 64
IM4P = b"\x30\x82\x01\x00\x16\x04IM4P\x16\x04mtfw" + b"\x00" * 32
CLEAN = b"plain object text " * 100


def scan(*args):
    r = subprocess.run([sys.executable, "-I", "-B", SCAN] + list(args), capture_output=True, text=True)
    return r.returncode, r.stdout


class T(unittest.TestCase):
    def setUp(self):
        self.t = tempfile.TemporaryDirectory()
        self.d = self.t.name

    def tearDown(self):
        self.t.cleanup()

    def w(self, name, data):
        p = os.path.join(self.d, name)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "wb") as f:
            f.write(data)
        return p

    def test_clean_tree_passes(self):
        self.w("a/openboot.bin", CLEAN)
        self.w("b/readme.txt", b"hello")
        rc, out = scan(self.d)
        self.assertEqual(rc, 0, out)

    def test_ftab_content_detected(self):
        self.w("x/blob.dat", FTAB)
        rc, out = scan(self.d)
        self.assertEqual(rc, 1)
        self.assertIn("ftab", out)

    def test_im4p_detected(self):
        self.w("x/payload.bin", IM4P)
        rc, out = scan(self.d)
        self.assertEqual(rc, 1)
        self.assertIn("IM4P", out)

    def test_bare_parser_constant_is_not_a_container(self):
        self.w("x/code.bin", b"PKG1\x00\x00\x00\x00\x16\x04IMG4\x00\x84\x00")
        rc, out = scan(self.d)
        self.assertEqual(rc, 0, out)

    def test_names_detected(self):
        for n in ("fw/n1-0123456789abcdef.bin", "n1-firmware.bin", "x/foo.im4p", "x/J716s_Multitouch.bin"):
            self.w(n, CLEAN)
            rc, out = scan(os.path.join(self.d, n))
            self.assertEqual(rc, 1, n)
        rc, _ = scan(self.w("x/n1-notours.txt", CLEAN))
        self.assertEqual(rc, 0)

    def test_inside_tar_gz_and_zip_and_nested(self):
        inner = io.BytesIO()
        with zipfile.ZipFile(inner, "w") as z:
            z.writestr("deep/data.bin", FTAB)
        tgz = os.path.join(self.d, "rel.tar.gz")
        with tarfile.open(tgz, "w:gz") as t:
            ti = tarfile.TarInfo("pkg/inner.zip")
            ti.size = len(inner.getvalue())
            t.addfile(ti, io.BytesIO(inner.getvalue()))
            ok = tarfile.TarInfo("pkg/ok.txt")
            ok.size = 2
            t.addfile(ok, io.BytesIO(b"ok"))
        rc, out = scan(tgz)
        self.assertEqual(rc, 1)
        self.assertIn("inner.zip!deep/data.bin", out)

    def test_clean_archive_passes(self):
        zp = os.path.join(self.d, "r.zip")
        with zipfile.ZipFile(zp, "w") as z:
            z.writestr("a.txt", "x")
        rc, _ = scan(zp)
        self.assertEqual(rc, 0)

    def test_deny_list(self):
        p = self.w("o/opaque.bin", b"opaque bytes")
        dl = self.w("deny.txt", ("# known\n%s\n" % hashlib.sha256(b"opaque bytes").hexdigest()).encode())
        self.assertEqual(scan(p)[0], 0)
        rc, out = scan("--deny-sha256", dl, p)
        self.assertEqual(rc, 1)
        self.assertIn("deny list", out)
        bad = self.w("bad.txt", b"zz\n")
        self.assertEqual(scan("--deny-sha256", bad, p)[0], 2)

    def test_missing_path(self):
        self.assertEqual(scan(os.path.join(self.d, "nope"))[0], 2)


class Repro(unittest.TestCase):
    def run_repro(self, out, cmd):
        r = subprocess.run(["sh", REPRO, out, "--"] + cmd, capture_output=True, text=True)
        return r.returncode, r.stdout + r.stderr

    def test_deterministic_and_nondeterministic(self):
        with tempfile.TemporaryDirectory() as d:
            o = os.path.join(d, "o.bin")
            rc, _ = self.run_repro(o, ["sh", "-c", "printf fixed > '%s'" % o])
            self.assertEqual(rc, 0)
            rc, msg = self.run_repro(o, ["sh", "-c", "date +%%N$$ > '%s'" % o])
            self.assertEqual(rc, 1, msg)
            rc, _ = self.run_repro(o, ["true"])
            self.assertEqual(rc, 2)


if __name__ == "__main__":
    unittest.main()
