# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Pending-update probe: `softwareupdate -l --no-scan` (offline, read-only; output shape measured on macOS 27.3)."""
import os
import subprocess
import sys
import unittest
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


if __name__ == "__main__":
    unittest.main()
