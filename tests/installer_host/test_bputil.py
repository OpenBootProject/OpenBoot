# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""`bputil -d` needs `-v <group>` on a Mac with several groups (it prompts otherwise, macOS 27.3): every call is `-d -v`,
with stdin closed and a bounded timeout; a timeout is a failure, never a hang."""
import glob
import os
import re
import subprocess
import sys
import unittest
from types import SimpleNamespace

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(os.path.dirname(os.path.dirname(HERE)), "tools", "obinstall", "src")
sys.path.insert(0, SRC)
import osenum  # noqa: E402

VG = "AAAAAAAA-1111-4222-8333-444444444444"


class T(unittest.TestCase):
    def test_argv_stdin_and_timeout(self):
        seen = []

        def run(argv, **kw):
            seen.append((list(argv), kw))
            return SimpleNamespace(returncode=0, stdout=b"Security Mode: Full\n")
        r = osenum.bputil_d(run, VG)
        self.assertEqual(r.returncode, 0)
        argv, kw = seen[0]
        self.assertEqual(argv, ["bputil", "-d", "-v", VG])
        self.assertIs(kw["stdin"], subprocess.DEVNULL)
        self.assertEqual(kw["timeout"], osenum.BPUTIL_TIMEOUT)
        self.assertTrue(kw["capture_output"])

    def test_timeout_is_a_failure_not_a_hang(self):
        def run(argv, **kw):
            raise subprocess.TimeoutExpired(argv, kw["timeout"])
        r = osenum.bputil_d(run, VG, timeout=1)
        self.assertNotEqual(r.returncode, 0)
        self.assertEqual(r.stdout, b"")

    def test_option_like_group_refused(self):
        with self.assertRaises(ValueError):
            osenum.bputil_d(lambda *a, **k: None, "-n")
        with self.assertRaises(ValueError):
            osenum.bputil_d(lambda *a, **k: None, "")

    def test_no_bare_bputil_d_in_the_installer(self):
        for f in glob.glob(os.path.join(SRC, "*.py")) + [os.path.join(SRC, "..", "step2", "step2.sh.in")]:
            text = open(f, encoding="utf-8").read()
            for m in re.finditer(r"bputil[\"', ]+-d\b[^\n]*", text):
                self.assertRegex(m.group(0), r"-v", "%s: %s" % (f, m.group(0)))
        sh = open(os.path.join(SRC, "..", "step2", "step2.sh.in"), encoding="utf-8").read()
        for m in re.finditer(r"bputil -d [^\n]*", sh):
            self.assertIn("</dev/null", m.group(0), m.group(0))  # 1TR: stdin closed too


if __name__ == "__main__":
    unittest.main()
