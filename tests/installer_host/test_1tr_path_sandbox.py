# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The kit scripts run in the 1TR shell, which has no readlink, diff or cmp (measured 2026-12-05). Every script must pass a dry run with PATH
holding exactly the tools proven there, and no kit script may name a tool outside that set."""
import os
import re
import shutil
import subprocess
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import fillfake as F  # noqa: E402

STEP2 = os.path.join(F.ROOT, "tools", "obinstall", "step2")
FORBIDDEN = ("readlink", "diff", "cmp")


def code_lines(path):
    for ln in open(path).read().splitlines():
        if not ln.lstrip().startswith("#"):
            yield ln


class Sandbox(unittest.TestCase):
    def setUp(self):
        self.e = F.FillEnv()
        self.addCleanup(self.e.td.cleanup)
        self.e.write_kit()
        # PATH = only the proven tools (+ sh, which runs the script); the fakes of the Apple-only ones are copies, helpers inside them
        # are called by absolute path so they do not widen PATH
        self.sb = os.path.join(self.e.root, "sandbox")
        os.makedirs(self.sb)
        for t in F.PROVEN_1TR + ["sh"]:
            src = os.path.join(self.e.bin, t)
            if not os.path.lexists(src):
                src = shutil.which(t)
            if src is None:
                continue          # a proven tool this host does not have (plutil, hdiutil, ...) and the scripts never run
            dst = os.path.join(self.sb, t)
            if os.path.basename(src) in ("md5",) or open(os.path.realpath(src), "rb").read(2) == b"#!":
                body = open(src).read().replace("md5sum", shutil.which("md5sum"))
                open(dst, "w").write(body)
                os.chmod(dst, 0o755)
            else:
                os.symlink(src, dst)
        self.e.bin = self.sb

    def test_sandbox_holds_only_proven_tools(self):
        names = set(os.listdir(self.sb))
        self.assertFalse(names & set(FORBIDDEN))
        self.assertLessEqual(names, set(F.PROVEN_1TR) | {"sh", "bputil"})

    def test_fill_sh_dry_run(self):
        rc, out = self.e.run_sh(os.path.join(self.e.kit, "fill.sh"), ["--dry-run"])
        self.assertEqual(rc, 0, out)

    def test_fill_sh_real_run_and_link_resume(self):
        rc, out = self.e.run_sh(os.path.join(self.e.kit, "fill.sh"))
        self.assertEqual(rc, 0, out)
        rc, out = self.e.run_sh(os.path.join(self.e.kit, "fill.sh"))      # resume: links already there are recognised by `stat -f %Y`
        self.assertEqual(rc, 0, out)

    def test_ob1tr_dry_run(self):
        rc, out = self.e.run_sh(os.path.join(self.e.kit, "ob1tr.sh"), ["--dry-run"])
        self.assertEqual(rc, 0, out)

    def test_ob1tr_full_run_without_bputil(self):
        kdir = os.path.join(self.e.s, "OpenBoot", "1tr")
        for n in os.listdir(self.e.kit):
            shutil.copy(os.path.join(self.e.kit, n), os.path.join(kdir, n))
        rc, out = self.e.run_sh(os.path.join(kdir, "ob1tr.sh"), stdin="\n\n\n")
        self.assertEqual(rc, 0, out)


class Static(unittest.TestCase):
    def kit_scripts(self):
        return [os.path.join(STEP2, n) for n in ("fill.sh.in", "ob1tr.sh.in", "step2.sh.in")]

    def test_no_forbidden_tool_in_any_kit_script(self):
        for p in self.kit_scripts():
            for ln in code_lines(p):
                self.assertIsNone(re.search(r"(^|[\s;|&(`$])(%s)\s" % "|".join(FORBIDDEN), ln), "%s: %s" % (p, ln))

    def test_preflight_lists_are_proven_tools(self):
        for p in self.kit_scripts():
            for ln in code_lines(p):
                m = re.match(r"\s*for t in ([a-z0-9 ]+); do\s*$", ln)
                if m and "command -v" in open(p).read():
                    self.assertLessEqual(set(m.group(1).split()), set(F.PROVEN_1TR) | {"bputil"}, p)

    def test_gates_do_not_use_cmp_or_diff(self):
        g = os.path.join(F.ROOT, "tools", "obinstall", "gates")
        for n in os.listdir(g):
            for ln in code_lines(os.path.join(g, n)):
                self.assertIsNone(re.search(r"(^|[\s;|&(`$])(cmp|diff|readlink)\s", ln), "%s: %s" % (n, ln))


if __name__ == "__main__":
    unittest.main()
