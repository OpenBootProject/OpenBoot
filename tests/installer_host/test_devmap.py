# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from fakes import gptfake as F  # noqa: E402
import devmap  # noqa: E402


class T(unittest.TestCase):
    def test_resolve_and_renumber(self):
        d = F.FakeDisk(F.gpt())
        g = F.G.uid(12)
        a = devmap.resolve(g, d)
        d.epoch += 1
        b = devmap.resolve(g, d)
        self.assertNotEqual(a, b)  # never cached
        self.assertRegex(b, r"^disk0s\d+$")

    def test_unknown_and_wrong_guid(self):
        d = F.FakeDisk(F.gpt())
        with self.assertRaises(devmap.DevmapError):
            devmap.resolve(F.G.uid(555), d)

    def test_answer_for_other_guid_refused(self):
        import plistlib
        from types import SimpleNamespace

        def run(argv, capture_output=False):
            return SimpleNamespace(returncode=0, stdout=plistlib.dumps({"DeviceIdentifier": "disk0s2", "DiskUUID": "0" * 8 + "-0000-0000-0000-000000000000"}))
        with self.assertRaises(devmap.DevmapError):
            devmap.resolve(F.G.uid(1), run)

    def test_whole_disk_and_foreign_disk_refused(self):
        import plistlib
        from types import SimpleNamespace
        want = devmap.guid_text(F.G.uid(1))

        def mk(dev, parent):
            return lambda argv, capture_output=False: SimpleNamespace(returncode=0, stdout=plistlib.dumps(
                {"DeviceIdentifier": dev, "DiskUUID": want, "ParentWholeDisk": parent}))
        with self.assertRaises(devmap.DevmapError):
            devmap.resolve(F.G.uid(1), mk("disk0", "disk0"))
        with self.assertRaises(devmap.DevmapError):
            devmap.resolve(F.G.uid(1), mk("disk5s1", "disk5"))


if __name__ == "__main__":
    unittest.main()
