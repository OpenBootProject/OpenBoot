# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""`check` and `--dry-run` on a Mac shaped like the real Mac17,8 probe (macOS 27.3): Windows already installed, the free gaps
hold a stub and an ESP but not a Windows area; nobody logged in at the screen (console user root). Identifiers are synthetic."""
import os
import plistlib
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from fakes import gptfake as F  # noqa: E402
import gptread  # noqa: E402
import partition  # noqa: E402
import preflight  # noqa: E402
from test_stage1_main import Base, table, ARGS  # noqa: E402

G = F.G
NSZE = 200_000_001  # 4096-byte LBAs; synthetic numbers of the same shape as the real Mac (small gaps after Windows)


def probe_gpt():
    ents = [G.entry(G.T_APFS_ISC, G.uid(10), 6, 140_005, 0, "iSC"),
            G.entry(G.T_APFS, G.uid(11), 140_006, 140_006 + 120_000_000 - 1, 0, "Container"),
            G.entry(G.T_ESP, G.uid(1), 120_150_000, 120_150_000 + 131_072 - 1),
            G.entry(G.T_MSR, G.uid(2), 120_281_072, 120_281_072 + 4_096 - 1),
            G.entry(G.T_BASIC, G.uid(3), 120_286_208, 120_286_208 + 70_000_000 - 1),
            G.entry(G.T_WINRE, G.uid(4), 190_286_208, 190_286_208 + 262_144 - 1),
            G.entry(G.T_BASIC, G.uid(900), 191_200_000, 191_200_000 + 62_208 - 1, 0, "OBLLLOG"),
            G.entry(G.T_RECOVERY, G.uid(12), 191_480_000, 191_480_000 + 1_310_709 - 1, 0, "Recovery")]
    return F.gpt(ents, nsze=NSZE)


def probe_table(console="user"):
    g = probe_gpt()
    raw = gptread.encode(g)
    return table({("dd", "if=/dev/rdisk0", "bs=4096", "count=6"): raw[:6 * 4096],
                  ("dd", "if=/dev/rdisk0", "bs=4096", "skip=%d" % (g.nsze - 5), "count=5"): raw[6 * 4096:],
                  ("diskutil", "info", "-plist", "disk0"): plistlib.dumps({"DeviceBlockSize": 4096, "TotalSize": g.nsze * 4096}),
                  ("stat", "-f", "%Su", "/dev/console"): (console + "\n").encode()})


class Layout(unittest.TestCase):
    OPTS = {"stub_bytes": 2_500_000_000, "esp_bytes": 500_000_000, "basic_bytes": 64_000_000_000, "no_log": True}

    def test_full_plan_does_not_fit_but_stub_only_does(self):
        with self.assertRaises(partition.PlanRefused) as c:
            partition.plan(probe_gpt(), [], dict(self.OPTS, stub_only=False))
        self.assertIn("no-fit", str(c.exception))
        pp = partition.plan(probe_gpt(), [], dict(self.OPTS, stub_only=True))
        self.assertEqual(sorted(p.name for p in pp.parts), ["esp", "stub"])


class Flow(Base):
    def go(self, extra, console="user", cmd=()):
        runner = __import__("fakes").Runner(probe_table(console))
        full = "--full" in extra
        return self.run_main([x for x in extra if x != "--full"], runner=runner, hooks=self.hooks(), cmd=cmd,
                             base=[a for a in ARGS if a != "--stub-only"] if full else ARGS)

    def test_dry_run_full_names_the_cause_and_stub_only(self):
        rc = self.go(["--dry-run", "--full"])
        text = "\n".join(self.out)
        self.assertEqual(rc, 2, text)
        self.assertIn("REFUSED (no-space)", text)
        self.assertIn("--stub-only", text)
        self.assertIn("G4c2", text)

    def test_dry_run_stub_only_passes_the_space_check(self):
        rc = self.go(["--dry-run"])
        text = "\n".join(self.out)
        self.assertEqual(rc, 0, text)
        self.assertNotIn("no-space", text)
        self.assertIn("ob:partition", text)

    def test_root_console_message_says_to_log_in(self):
        rc = self.go([], console="root")  # a real install (a dry run only warns "would refuse")
        text = "\n".join(self.out)
        self.assertEqual(rc, 2)
        self.assertIn("REFUSED (not-admin-console)", text)
        self.assertIn("log in to the Mac at its own screen", text)
        self.assertIn("'root'", text)

    def test_check_does_not_need_console_space_backup_or_a_plan(self):
        rc = self.go([], console="root", cmd=["check"])
        text = "\n".join(self.out)
        self.assertNotIn("backup must be acknowledged", text)
        self.assertNotIn("REFUSED", text)
        self.assertIn("warning: not-admin-console", text)
        self.assertEqual(rc, 0, text)  # no installed slot: nothing to disagree with

    def test_check_still_refuses_a_wrong_machine(self):
        from fakes import Runner
        t = probe_table()
        t[("sysctl", "-n", "hw.model")] = b"Mac15,1\n"
        rc = self.run_main([], runner=Runner(t), hooks=self.hooks(), cmd=["check"])
        self.assertEqual(rc, 2)
        self.assertTrue(any("REFUSED (model)" in x for x in self.out))

    def test_read_only_demotes_only_what_a_read_does_not_need(self):
        self.assertEqual(set(preflight.READ_ONLY_REFUSALS), {"model", "macos-too-old", "sfr-too-old", "no-4096-lba", "no-raw-read"})


if __name__ == "__main__":
    unittest.main()
