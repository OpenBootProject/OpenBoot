# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""vgroups: real volume-group ids from `diskutil info`, with the real key set of `diskutil apfs list -plist` (no group id)."""
import os
import plistlib
import subprocess
import sys
import unittest
from types import SimpleNamespace

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(HERE)), "tools", "obinstall", "src"))
import diskutil  # noqa: E402
import handoff  # noqa: E402
import hooks  # noqa: E402
import osenum  # noqa: E402
import remove  # noqa: E402
import vgroups  # noqa: E402

LIST = open(os.path.join(HERE, "fixtures", "apfs-list-real-shape.plist"), "rb").read()
VG_MAC = "A1A1A1A1-0000-4000-8000-000000000001"
VG_LEG = "B1B1B1B1-0000-4000-8000-000000000002"
# System volume of the legacy group has its own UUID; only the info call knows the group
GROUP_OF = {"disk3s1": VG_MAC, "disk3s5": VG_MAC, "disk3s7": VG_LEG, "disk3s8": VG_LEG}


class Run:
    def __init__(self, hang=(), norc=()):
        self.calls, self.hang, self.norc = [], set(hang), set(norc)

    def __call__(self, argv, capture_output=False, **kw):
        self.calls.append((list(argv), kw))
        if argv[:4] == ["diskutil", "apfs", "list", "-plist"]:
            return SimpleNamespace(returncode=0, stdout=LIST)
        if argv[:3] == ["diskutil", "info", "-plist"]:
            dev = argv[3].replace("/dev/", "")
            if dev in self.hang:
                raise subprocess.TimeoutExpired(argv, kw.get("timeout"))
            if dev in self.norc or dev not in GROUP_OF:
                return SimpleNamespace(returncode=1, stdout=b"")
            return SimpleNamespace(returncode=0, stdout=plistlib.dumps({"APFSVolumeGroupID": GROUP_OF[dev], "VolumeUUID": "x"}))
        return SimpleNamespace(returncode=1, stdout=b"")

    def info_devs(self):
        return [c[0][3] for c in self.calls if c[0][:3] == ["diskutil", "info", "-plist"]]


class T(unittest.TestCase):
    def conts(self):
        return diskutil.parse_containers(LIST)

    def test_fixture_has_no_group_key(self):
        self.assertNotIn(b"APFSVolumeGroupID", LIST)
        self.assertTrue(all(v.group == "" for c in self.conts() for v in c.volumes))

    def test_groups_keyed_by_vgid_with_data(self):
        run = Run()
        m = vgroups.volume_groups(run, self.conts())
        self.assertEqual(set(m), {VG_MAC, VG_LEG})
        self.assertEqual((m[VG_LEG]["system"], m[VG_LEG]["data"]), ("disk3s8", "disk3s7"))
        self.assertEqual((m[VG_MAC]["system"], m[VG_MAC]["data"]), ("disk3s1", "disk3s5"))
        self.assertEqual(m[VG_LEG]["others"], ["disk3s2", "disk3s3", "disk3s4"])

    def test_only_system_and_data_are_asked_with_a_bound(self):
        run = Run()
        vgroups.volume_groups(run, self.conts())
        self.assertEqual(sorted(run.info_devs()), ["disk3s1", "disk3s5", "disk3s7", "disk3s8"])
        for argv, kw in run.calls:
            self.assertEqual(kw["timeout"], vgroups.INFO_TIMEOUT)
            self.assertIs(kw["stdin"], subprocess.DEVNULL)

    def test_timeout_refuses_cleanly(self):
        with self.assertRaises(vgroups.VGroupError):
            vgroups.volume_groups(Run(hang=["disk3s7"]), self.conts())

    def test_no_answer_is_not_guessed_from_system_uuid(self):
        with self.assertRaises(vgroups.VGroupError):
            vgroups.volume_groups(Run(norc=["disk3s8"]), self.conts())

    def test_osenum_groups_legacy_with_coih(self):
        run = Run()
        vg = vgroups.volume_groups(run, self.conts())
        g = osenum.groups(self.conts(), {VG_LEG: "coih = 55AD19C8D77F\nPermissive\n"}, vg)
        by = {x.vgid: x for x in g}
        self.assertEqual(set(by), {VG_MAC, VG_LEG})
        self.assertTrue(by[VG_LEG].legacy and by[VG_LEG].coih)
        self.assertEqual(by[VG_LEG].roles, ("Data", "System"))
        self.assertEqual(by[VG_LEG].label, "m1n1boot")
        self.assertFalse(by[VG_MAC].legacy or by[VG_MAC].coih)
        self.assertIs(osenum.find_openboot(g, VG_LEG.lower()), by[VG_LEG])  # --legacy-vgid accepted

    def test_osenum_without_vgmap_never_keys_by_system_uuid(self):
        self.assertEqual(osenum.groups(self.conts(), {}), [])

    def test_resolve_system_dev_real_shape(self):
        self.assertEqual(handoff.resolve_system_dev(Run(), VG_LEG), "disk3s8")
        self.assertEqual(handoff.resolve_system_dev(Run(), VG_LEG.lower()), "disk3s8")
        with self.assertRaises(handoff.Refused):
            handoff.resolve_system_dev(Run(), "FFFFFFFF-0000-4000-8000-00000000000F")
        with self.assertRaises(handoff.Refused):
            handoff.resolve_system_dev(Run(hang=["disk3s8"]), VG_LEG)

    def test_find_stub_volumes_real_shape(self):
        self.assertEqual(hooks.find_stub_volumes(Run(), VG_LEG, "disk3"), ("disk3s8", "disk3s7"))
        with self.assertRaises(hooks.HookError):
            hooks.find_stub_volumes(Run(), VG_LEG, "disk9")
        with self.assertRaises(hooks.HookError):
            hooks.find_stub_volumes(Run(hang=["disk3s8"]), VG_LEG, "disk3")

    def test_remove_container_lookups_real_shape(self):
        self.assertEqual(remove.container_of_vgid(Run(), VG_LEG), ("disk3", "disk0s2"))
        self.assertIsNone(remove.container_of_vgid(Run(), "FFFFFFFF-0000-4000-8000-00000000000F"))
        ref, vols = remove.container_of_store(Run(), "disk0s2")
        self.assertEqual(ref, "disk3")
        self.assertEqual({g for _, g in vols if g}, {VG_MAC, VG_LEG})  # the running-group safety check sees real ids
        with self.assertRaises(remove.Stop):
            remove.container_of_store(Run(hang=["disk3s5"]), "disk0s2")


if __name__ == "__main__":
    unittest.main()
