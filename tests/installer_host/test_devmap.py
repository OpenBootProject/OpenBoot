# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from fakes import gptfake as F  # noqa: E402
import devmap  # noqa: E402
import gptread  # noqa: E402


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

    def test_missing_parent_key_and_size_mismatch_refused(self):
        import plistlib
        from types import SimpleNamespace
        want = devmap.guid_text(F.G.uid(1))

        def mk(**kw):
            d = {"DeviceIdentifier": "disk0s2", "DiskUUID": want}
            d.update(kw)
            return lambda argv, capture_output=False: SimpleNamespace(returncode=0, stdout=plistlib.dumps(d))
        with self.assertRaises(devmap.DevmapError):  # fails closed: ParentWholeDisk must be reported
            devmap.resolve(F.G.uid(1), mk())
        self.assertEqual(devmap.resolve(F.G.uid(1), mk(ParentWholeDisk="disk0", TotalSize=4096), size=4096), "disk0s2")
        with self.assertRaises(devmap.DevmapError):
            devmap.resolve(F.G.uid(1), mk(ParentWholeDisk="disk0", TotalSize=8192), size=4096)
        self.assertEqual(devmap.resolve(F.G.uid(1), mk(ParentWholeDisk="disk9"), whole="disk9"), "disk0s2")


class ResolveVolume(unittest.TestCase):
    """Shape of `diskutil info -plist <volume UUID>` measured on macOS 27.3 (Mac17,8), identifiers synthetic."""
    VG = "11111111-2222-4333-8444-555555555555"

    def info(self, **kw):
        d = {"DeviceIdentifier": "disk3s5", "DiskUUID": self.VG, "VolumeUUID": self.VG, "APFSVolumeGroupID": self.VG,
             "ParentWholeDisk": "disk3", "APFSContainerReference": "disk3", "DeviceBlockSize": 4096,
             "APFSPhysicalStores": [{"APFSPhysicalStore": "disk0s2"}]}
        d.update(kw)
        return lambda argv, capture_output=False: __import__("types").SimpleNamespace(returncode=0, stdout=__import__("plistlib").dumps(d))

    def test_volume_on_synthesized_container_resolves_via_physical_store(self):
        self.assertEqual(devmap.resolve_volume(self.VG, self.info()), "disk3s5")

    def test_no_apfs_volume_uuid_key_needed(self):
        self.assertEqual(devmap.resolve_volume(self.VG.lower(), self.info(DiskUUID="0" * 8 + "-0000-0000-0000-000000000000")), "disk3s5")

    def test_strict_partition_resolve_still_refuses_a_volume(self):
        with self.assertRaises(devmap.DevmapError):  # resolve() is for GPT slices of disk0 only
            devmap.resolve(self.VG, self.info())

    def test_refusals(self):
        for kw in ({"APFSPhysicalStores": []}, {"APFSPhysicalStores": [{"APFSPhysicalStore": "disk5s2"}]},
                   {"APFSPhysicalStores": [{"APFSPhysicalStore": "disk0s2"}, {"APFSPhysicalStore": "disk9s1"}]},
                   {"DeviceIdentifier": "disk3"}, {"VolumeUUID": "A" * 8 + "-0000-0000-0000-000000000000", "DiskUUID": "B" * 8 + "-0000-0000-0000-000000000000"}):
            with self.assertRaises(devmap.DevmapError, msg=str(kw)):
                devmap.resolve_volume(self.VG, self.info(**kw))
        self.assertEqual(devmap.resolve_volume(self.VG, self.info(APFSPhysicalStores=[{"APFSPhysicalStore": "disk5s2"}]), whole="disk5"), "disk3s5")


class ReadGpt(unittest.TestCase):
    """accept.read_gpt: block size from diskutil, 4096 only (512 only for a disk image with the test switch)."""

    def run_for(self, info, g=None):
        import plistlib
        from types import SimpleNamespace
        g = g or F.gpt()
        raw = gptread.encode(g)
        bs = 4096

        def run(argv, capture_output=False):
            if argv[:3] == ["diskutil", "info", "-plist"]:
                return SimpleNamespace(returncode=0, stdout=plistlib.dumps(info))
            if argv[0] == "dd":
                blk = int(argv[2][3:])
                cnt = int([a for a in argv if a.startswith("count=")][0][6:])
                skip = [int(a[5:]) for a in argv if a.startswith("skip=")]
                head, tail = raw[:6 * bs], raw[6 * bs:]
                return SimpleNamespace(returncode=0, stdout=tail if skip else head)
            raise AssertionError(argv)
        return run

    def test_block_size_required_and_4096_only(self):
        import accept
        Refused = accept.Refused
        g = F.gpt()
        ok = {"TotalSize": g.nsze * 4096, "DeviceBlockSize": 4096}
        self.assertEqual(accept.read_gpt(self.run_for(ok, g)).entries, g.entries)
        for bad in ({"TotalSize": g.nsze * 4096}, dict(ok, DeviceBlockSize=512)):
            with self.assertRaises(Refused):
                accept.read_gpt(self.run_for(bad, g))
        os.environ["OB_TEST_IMAGE"] = "1"
        try:
            with self.assertRaises(Refused):  # 512 bytes but not a disk image
                accept.read_gpt(self.run_for(dict(ok, DeviceBlockSize=512), g))
        finally:
            del os.environ["OB_TEST_IMAGE"]


if __name__ == "__main__":
    unittest.main()
