# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Pending-update probe: `softwareupdate -l --no-scan` (offline, read-only; output shape measured on macOS 27.3)."""
import os
import plistlib
import subprocess
import sys
import unittest
from unittest import mock
from types import SimpleNamespace

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(HERE)), "tools", "obinstall", "src"))
import preflight  # noqa: E402

BOTH = """Software Update Tool

Software Update found the following new or updated software:
* Label: Command Line Tools for Xcode 27.2-27.2
\tTitle: Command Line Tools for Xcode 27.2, Version: 27.2, Size: 521120KiB, Recommended: YES, 
* Label: macOS 27.3 Beta 3-26C5056a
\tTitle: macOS 27.3 Beta 3, Version: 27.3, Size: 5506633KiB, Recommended: YES, Action: restart, 
"""
CLT_ONLY = BOTH.split("* Label: macOS")[0]
NONE = "Software Update Tool\n\nNo new software available.\n"


def runner(out=b"", rc=0, exc=None, seen=None):
    def run(argv, **kw):
        if seen is not None:
            seen.append((list(argv), kw))
        if exc:
            raise exc
        return SimpleNamespace(returncode=rc, stdout=out)
    return run


class T(unittest.TestCase):
    def test_parse(self):
        self.assertIs(preflight.parse_pending_update(BOTH), True)
        self.assertIs(preflight.parse_pending_update(CLT_ONLY), False)  # other software is not a pending macOS update
        self.assertIs(preflight.parse_pending_update(NONE), False)
        self.assertIsNone(preflight.parse_pending_update(""))
        self.assertIsNone(preflight.parse_pending_update("softwareupdate: some error\n"))

    def test_probe_is_offline_bounded_and_unattended(self):
        seen = []
        self.assertIs(preflight.probe_pending_update(runner(BOTH.encode(), seen=seen)), True)
        argv, kw = seen[0]
        self.assertEqual(argv, ["softwareupdate", "-l", "--no-scan"])  # never the plain -l (it contacts Apple)
        self.assertIs(kw["stdin"], subprocess.DEVNULL)
        self.assertEqual(kw["timeout"], preflight.SWUPDATE_TIMEOUT)

    def test_unknown_on_failure(self):
        self.assertIsNone(preflight.probe_pending_update(runner(b"", rc=1)))
        self.assertIsNone(preflight.probe_pending_update(runner(exc=subprocess.TimeoutExpired("x", 1))))
        self.assertIsNone(preflight.probe_pending_update(runner(exc=FileNotFoundError())))

    def test_collect_facts_uses_the_probe(self):
        def run(argv, **kw):
            if argv[0] == "softwareupdate":
                return SimpleNamespace(returncode=0, stdout=NONE.encode())
            return SimpleNamespace(returncode=1, stdout=b"")
        self.assertIs(preflight.collect_facts(run)["pending_update"], False)


class Staged(unittest.TestCase):
    """The listing alone cannot tell a downloaded (staged) update from one pending install: Preboot decides."""
    def setUp(self):
        import tempfile
        import test_local_source as TL
        self.tl = TL
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.t = TL.Tree(self.tmp.name)  # restore/ build TB1, boot/active NSIH, Preboot/staging present

    def staged(self, build=None, nsih=None):
        return preflight.staged_not_applied(self.t.pre, self.tl.VG, build or self.tl.BUILD, nsih or self.tl.NSIH)

    def test_staged_beta_is_not_pending(self):
        self.tl.write(self.t.vg, "restore-staged/BuildManifest.plist", b"x")
        facts = {"pending_update": True}
        preflight.settle_pending(facts, self.staged)
        self.assertIs(facts["pending_update"], False)
        self.assertIs(facts["staged_update"], True)

    def test_applied_update_stays_pending(self):
        for kw in ({"build": "NEWER"}, {"nsih": "FEDCBA9876543210"}):  # running build moved on / boot/active is not the policy's
            facts = {"pending_update": True}
            preflight.settle_pending(facts, lambda kw=kw: self.staged(**kw))
            self.assertIs(facts["pending_update"], True, kw)

    def test_unknown_state_stays_pending(self):
        self.assertFalse(preflight.staged_not_applied(self.t.pre, self.tl.VG, self.tl.BUILD, None))  # no nsih
        self.assertFalse(preflight.staged_not_applied(self.t.pre, "NO-SUCH", self.tl.BUILD, self.tl.NSIH))  # tree unreadable

    def test_not_asked_when_nothing_is_listed(self):
        for v in (False, None):
            facts = {"pending_update": v}
            preflight.settle_pending(facts, lambda: self.fail("asked"))
            self.assertIs(facts["pending_update"], v)

    def test_main_helper_reads_build_and_nsih_from_the_system(self):
        import main
        import osenum
        g = osenum.Group(self.tl.VG, "disk3", ("System",), "Mac", False, False, False, False, ())
        si = type("S", (), {"chosen_preboot_uuid": self.tl.VG})()
        bput = ("\tNext Stage Image4 Hash (nsih): %s\n\tCustomKC or fuOS Image4 Hash (coih): absent\n" % self.tl.NSIH).encode()

        def run(argv, **kw):
            if argv[0] == "sw_vers":
                return SimpleNamespace(returncode=0, stdout=(self.tl.BUILD + "\n").encode())
            return SimpleNamespace(returncode=0, stdout=bput)
        raw = plistlib.dumps({"Containers": []})
        with mock.patch.object(main.entry, "PREBOOT", self.t.pre), \
                mock.patch.object(main.entry, "running_container", lambda *a: "disk3"), \
                mock.patch.object(main.diskutil, "parse_containers", lambda r: []):
            self.assertTrue(main._staged_only(run, si, [g], raw))
            self.assertFalse(main._staged_only(lambda a, **k: SimpleNamespace(returncode=0, stdout=b"OTHER\n" if a[0] == "sw_vers" else bput),
                                               si, [g], raw))

    def test_staged_gives_a_warning_not_a_refusal(self):
        from types import SimpleNamespace as NS
        si = NS(model="x", chip_id=0, board_id=0, macos="27.3", sfr="", console_user="u", on_ac=True, filevault=False, chosen_preboot_uuid="")
        facts = {"console_is_admin": True, "invoker": "u", "block_size": 4096, "raw_gpt": object(), "pending_update": False, "staged_update": True}
        with mock.patch.object(preflight.sysinfo, "check_device", lambda *a: None):
            p = preflight.run(si, {}, facts, [], {"read_only": True})
        self.assertNotIn("pending-macos-update", p.refusals)
        self.assertTrue(any(w.startswith("staged-macos-update") for w in p.warnings))


if __name__ == "__main__":
    unittest.main()
