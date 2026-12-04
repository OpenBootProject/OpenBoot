# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Review 2 H4: the Secure Boot key-set guard of `update` (pure logic)."""
import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(HERE)), "tools", "obinstall", "src"))
import keyset  # noqa: E402


class Ask:
    def __init__(self, *a):
        self.a, self.asked = list(a), []

    def __call__(self, prompt):
        self.asked.append(prompt)
        if not self.a:
            raise EOFError
        return self.a.pop(0)


class T(unittest.TestCase):
    def go(self, installed, new, *answers):
        out, ask = [], Ask(*answers)
        return keyset.guard(installed, new, ask, out.append), out, ask

    def test_same_keyset_passes_silently(self):
        ok, out, ask = self.go("prod-1", "prod-1")
        self.assertTrue(ok)
        self.assertEqual((out, ask.asked), ([], []))

    def test_different_keyset_needs_the_typed_word_and_names_the_windows_impact(self):
        ok, out, ask = self.go("prod-1", "prod-2", "change-keyset")
        self.assertTrue(ok)
        text = " ".join(out)
        for w in ("prod-1", "prod-2", "Windows", "re-enrol", "Code Integrity", "latch"):
            self.assertIn(w, text)

    def test_different_keyset_wrong_word_or_eof_refuses(self):
        for answers in (("yes",), ("",), ()):
            ok, _, _ = self.go("prod-1", "prod-2", *answers)
            self.assertFalse(ok, answers)

    def test_unknown_installed_or_new_keyset_is_not_assumed_equal(self):
        for inst, new in ((None, "prod-1"), ("prod-1", None), (None, None), ("", "prod-1")):
            ok, _, _ = self.go(inst, new)
            self.assertFalse(ok, (inst, new))
            ok, _, _ = self.go(inst, new, "change-keyset")
            self.assertTrue(ok, (inst, new))

    def test_case_and_whitespace_do_not_make_keysets_equal_silently(self):
        ok, _, _ = self.go("prod-1", "PROD-1")
        self.assertFalse(ok)


if __name__ == "__main__":
    unittest.main()
