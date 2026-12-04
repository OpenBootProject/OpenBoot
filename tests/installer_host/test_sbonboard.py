# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import os
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(HERE)), "tools", "obinstall", "src"))

import sbonboard as S  # noqa: E402

BASE = dict(secureboot="off", testsigning="off", cks_policy="absent", obans="absent", obans_loaded="no", latch="unarmed")


def txt(**kw):
    d = dict(BASE)
    d.update(kw)
    return "\n".join("%s=%s" % kv for kv in d.items())


class T(unittest.TestCase):
    def ph(self, **kw):
        return S.check(txt(**kw))

    def test_each_state_of_the_sequence(self):
        cases = [
            (dict(), "setup-done", True),
            (dict(testsigning="on"), "testsigning-on", True),
            (dict(testsigning="on", cks_policy="present", obans="installed"), "installed-not-loaded", True),
            (dict(testsigning="on", cks_policy="present", obans="installed", obans_loaded="yes"), "ready-for-secureboot", True),
            (dict(secureboot="on", testsigning="on", cks_policy="present", obans="installed", obans_loaded="yes", latch="armed"),
             "secureboot-on-testsigning-on", True),
            (dict(secureboot="on", cks_policy="present", obans="installed", obans_loaded="yes", latch="armed"), "done", True),
        ]
        for kw, want, ok in cases:
            n, _, o = self.ph(**kw)
            self.assertEqual((n, o), (want, ok), kw)

    def test_problem_states(self):
        cases = [
            (dict(latch="armed"), "latch-without-secureboot"),
            (dict(secureboot="on"), "sb-on-nothing-installed"),
            (dict(secureboot="on", cks_policy="present", obans="installed"), "drivers-refused"),
            (dict(testsigning="on", cks_policy="present"), "half-installed"),
            (dict(secureboot="on", cks_policy="present", obans="installed", obans_loaded="yes"), "latch-not-armed"),
        ]
        for kw, want in cases:
            n, _, o = self.ph(**kw)
            self.assertEqual((n, o), (want, False), kw)

    def test_bad_input_is_refused(self):
        for bad in ("secureboot=maybe", "colour=blue", "secureboot=on", "no equals sign"):
            with self.assertRaises(S.StateError):
                S.parse_state(bad if bad != "secureboot=on" else bad)
        S.parse_state("# comment\n" + txt())

    def test_cli(self):
        out = []
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "s.txt")
            with open(p, "w") as f:
                f.write(txt(secureboot="on", cks_policy="present", obans="installed", obans_loaded="yes", latch="armed"))
            self.assertEqual(S.main(["check", p], out.append), 0)
            self.assertEqual(S.main(["check", os.path.join(d, "none")], out.append), 2)
        self.assertEqual(S.main(["steps"], out.append), 0)
        self.assertIn("phase: done", out)


if __name__ == "__main__":
    unittest.main()
