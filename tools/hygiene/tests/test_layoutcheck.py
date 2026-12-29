# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Tests for tools/hygiene/layoutcheck.py on throw-away git repositories."""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
HYG = os.path.dirname(HERE)
CHECK = os.path.join(HYG, "layoutcheck.py")

TOML = """[win]
entries = ["README.md", "debug"]

[shared]
entries = ["README.md", "obans"]

[openboot_src]
dirs = ["soc", "hv"]

[ratchet]
scope = ["openboot/src", "uefi/OpenBootPkg"]
exempt = ["openboot/src/soc"]
files = ["openboot/src/old.c"]

[soc_named]
allowed = []
"""


class LayoutCheck(unittest.TestCase):
    def setUp(self):
        self.d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.d)
        self.git("init", "-q")
        self.put("tools/hygiene/layout.toml", TOML)
        self.put("win/README.md", "x\n")
        self.put("win/debug/kdcom-samsung/a.c", "x\n")
        self.put("openboot/src/hv/h.c", "x\n")
        self.put("openboot/src/soc/README.md", "x\n")
        self.put("openboot/src/old.c", "uses T6040 here\n")
        self.put("openboot/src/common.c", "nothing\n")

    def git(self, *a):
        subprocess.run(["git", "-C", self.d, *a], check=True, capture_output=True)

    def put(self, rel, text):
        p = os.path.join(self.d, rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "w") as f:
            f.write(text)
        self.git("add", "-f", rel)

    def run_check(self):
        r = subprocess.run([sys.executable, "-I", CHECK, "--root", self.d], capture_output=True, text=True)
        return r.returncode, r.stdout

    def assertFails(self, needle=None):
        rc, out = self.run_check()
        self.assertEqual(rc, 1, out)
        self.assertIn("layoutcheck: FAIL", out)
        if needle:
            self.assertIn(needle, out)

    def test_clean_passes(self):
        rc, out = self.run_check()
        self.assertEqual(rc, 0, out)
        self.assertIn("layoutcheck: PASS", out)

    def test_new_win_dir_fails(self):
        self.put("win/zzz/a", "x\n")
        self.assertFails("win/zzz")

    def test_driver_in_group_passes_loose_file_fails(self):
        self.put("win/debug/other/a.c", "x\n")
        rc, out = self.run_check()
        self.assertEqual(rc, 0, out)
        self.put("win/debug/loose.c", "x\n")
        self.assertFails("win/debug/loose.c")

    def test_new_shared_dir_fails(self):
        self.put("shared/zzz/a.h", "x\n")
        self.assertFails("shared/zzz")

    def test_shared_relative_include_fails(self):
        self.put("shared/obans/a.c", '#include "a.h"\n')
        rc, out = self.run_check()
        self.assertEqual(rc, 0, out)
        self.put("shared/obans/b.c", '#include "../../win/debug/kdcom-samsung/a.h"\n')
        self.assertFails("shared/obans/b.c")

    def test_new_src_dir_fails(self):
        self.put("openboot/src/zzz/a.c", "x\n")
        self.assertFails("openboot/src/zzz")

    def test_flat_file_naming_soc_fails(self):
        self.put("openboot/src/new.c", "/* T6050 */\n")
        self.assertFails("openboot/src/new.c")

    def test_same_file_under_soc_passes(self):
        self.put("openboot/src/soc/t6050/new.c", "/* T6050 */\n")
        rc, out = self.run_check()
        self.assertEqual(rc, 0, out)

    def test_listed_file_without_soc_id_fails(self):
        self.put("openboot/src/old.c", "clean now\n")
        self.assertFails("only shrinks")

    def test_compatible_string_passes(self):
        self.put("openboot/src/compat.c", 'x = "apcie,t6040";\n')
        rc, out = self.run_check()
        self.assertEqual(rc, 0, out)

    def test_soc_named_file_flat_fails_and_under_soc_passes(self):
        self.put("openboot/src/foo_t8103.c", "nothing\n")
        self.assertFails("foo_t8103.c")
        os.makedirs(os.path.join(self.d, "openboot/src/soc/t8103"))
        self.git("mv", "openboot/src/foo_t8103.c", "openboot/src/soc/t8103/foo_t8103.c")
        rc, out = self.run_check()
        self.assertEqual(rc, 0, out)


if __name__ == "__main__":
    unittest.main()
