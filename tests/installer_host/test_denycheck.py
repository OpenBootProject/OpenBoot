# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import os
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TOOL = os.path.join(ROOT, "tools", "hygiene", "denycheck.py")
N = 123456789  # synthetic


def run(root, deny, *extra):
    env = {k: v for k, v in os.environ.items() if k != "OB_HYGIENE_DENY"}
    if deny is not None:
        env["OB_HYGIENE_DENY"] = deny
    return subprocess.run([sys.executable, "-I", TOOL, "--root", root, *extra], capture_output=True, text=True, env=env)


class T(unittest.TestCase):
    def setUp(self):
        self.d = tempfile.TemporaryDirectory()
        self.addCleanup(self.d.cleanup)

    def put(self, name, data):
        p = os.path.join(self.d.name, name)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "wb") as f:
            f.write(data if isinstance(data, bytes) else data.encode())

    def test_clean_tree(self):
        self.put("a.c", "int x = 5;\n")
        r = run(self.d.name, str(N))
        self.assertEqual((r.returncode, r.stdout.strip()), (0, "denycheck: 1 numbers, 0 hits"))

    def test_decimal_and_hex_forms(self):
        for name, txt in (("a.c", "x = %d;" % N), ("b.c", "x = 0x%X;" % N), ("c.txt", "lba=%08x " % N),
                          ("d.txt", "0x%016x" % N), ("e.txt", "x = %d" % (N * 8)), ("f.txt", "%x" % (N * 4096))):
            self.put(name, txt)
            r = run(self.d.name, "0x%x" % N)
            self.assertEqual(r.returncode, 1, name)
            self.assertIn(name, r.stdout)
            os.remove(os.path.join(self.d.name, name))

    def test_binary_forms(self):
        self.put("x.bin", b"\0" * 100 + struct.pack("<I", N) + b"\1" * 10)
        self.assertEqual(run(self.d.name, str(N)).returncode, 1)
        self.put("x.bin", b"\0" * 100 + struct.pack("<Q", N) + b"\1" * 10)
        self.assertEqual(run(self.d.name, str(N)).returncode, 1)

    def test_longer_number_is_not_a_hit(self):
        self.put("a.txt", "x = 9%d1; 0xa%x;" % (N, N))
        self.assertEqual(run(self.d.name, str(N)).returncode, 0)

    def test_list_from_file_with_comments(self):
        self.put("a.txt", "%d" % N)
        lst = os.path.join(self.d.name, "..", "list-%d.txt" % os.getpid())
        with open(lst, "w") as f:
            f.write("# private\n\n%d  # window\n" % N)
        self.addCleanup(os.remove, lst)
        self.assertEqual(run(self.d.name, lst).returncode, 1)

    def test_output_never_prints_the_number(self):
        self.put("a.txt", "%d" % N)
        r = run(self.d.name, str(N))
        self.assertNotIn(str(N), r.stdout + r.stderr)

    def test_no_list(self):
        self.assertEqual(run(self.d.name, None).returncode, 0)
        self.assertEqual(run(self.d.name, None, "--require").returncode, 2)
        self.assertEqual(run(self.d.name, "abc").returncode, 2)

    def test_git_tracked_only(self):
        subprocess.run(["git", "-C", self.d.name, "init", "-q"], check=True)
        self.put("tracked.txt", "ok")
        self.put("untracked.txt", str(N))
        subprocess.run(["git", "-C", self.d.name, "add", "tracked.txt"], check=True)
        self.assertEqual(run(self.d.name, str(N)).returncode, 0)


if __name__ == "__main__":
    unittest.main()
