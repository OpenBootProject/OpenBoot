# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""remove / remove --stub-only against a stateful fake diskutil that renumbers devices like the real one."""
import os
import plistlib
import sys
import unittest
from types import SimpleNamespace

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(HERE)), "tools", "obinstall", "src"))

import remove  # noqa: E402

VG_MAC = "AAAAAAAA-0000-0000-0000-000000000001"
VG_LEG = "CCCCCCCC-0000-0000-0000-000000000003"
VG_NEW = "EEEEEEEE-0000-0000-0000-000000000005"
G = lambda n: "00000000-0000-0000-0000-%012d" % n  # noqa: E731
APFS = "Apple_APFS"
ESP = "EFI"
WIN = "Microsoft Basic Data"


class FakeSystem:
    """Ordered partitions; dev names are re-assigned from the order after every deletion."""

    def __init__(self, entries, boot="disk3s1", sip_blocks_rm=False, fail_bless=False, bless_sets=True):
        self.entries = [dict(e) for e in entries]
        self.log = []
        self.boot = boot
        self.sip = sip_blocks_rm
        self.fail_bless = fail_bless
        self.bless_sets = bless_sets
        self.nvram = {}
        self.groups = {VG_MAC: "disk3", VG_LEG: "disk4", VG_NEW: "disk9"}  # vgid -> container ref
        self.decoy_name = {}

    def dev(self, i):
        return "disk0s%d" % (i + 1)

    def index_of_dev(self, d):
        for i in range(len(self.entries)):
            if self.dev(i) == d:
                return i
        return None

    def __call__(self, argv, capture_output=False, **kw):
        argv = list(argv)
        self.log.append(tuple(argv))
        ok = lambda out=b"": SimpleNamespace(returncode=0, stdout=out)  # noqa: E731
        bad = SimpleNamespace(returncode=1, stdout=b"")
        if argv[:3] == ["diskutil", "list", "-plist"]:
            parts = [{"DeviceIdentifier": self.dev(i), "Content": e["content"], "Size": e["size"],
                      "VolumeName": e.get("name", "")} for i, e in enumerate(self.entries)]
            return ok(plistlib.dumps({"AllDisksAndPartitions": [
                {"DeviceIdentifier": "disk0", "Size": 10 ** 12, "Partitions": parts}]}))
        if argv[:3] == ["diskutil", "info", "-plist"]:
            i = self.index_of_dev(argv[3])
            if i is None:
                return bad
            return ok(plistlib.dumps({"DiskUUID": self.entries[i]["guid"]}))
        if argv[:3] == ["diskutil", "apfs", "list"]:
            cs = []
            for vg, ref in self.groups.items():
                store = next((self.dev(i) for i, e in enumerate(self.entries) if e.get("vgid") == vg), None)
                if store is None:
                    continue
                cs.append({"ContainerReference": ref, "DesignatedPhysicalStore": store, "CapacityCeiling": 1,
                           "CapacityFree": 1, "Volumes": [{"DeviceIdentifier": ref + "s1", "Name": "V",
                                                           "Roles": ["System"], "APFSVolumeGroupID": vg,
                                                           "APFSVolumeUUID": vg}]})
            return ok(plistlib.dumps({"Containers": cs}))
        if argv[:3] == ["diskutil", "apfs", "deleteContainer"]:
            ref = argv[3]
            vg = next((v for v, r in self.groups.items() if r == ref), None)
            if vg is None:
                return bad
            for e in self.entries:
                if e.get("vgid") == vg:
                    e["content"] = "Free"  # the store stays as a partition until freed
            self.groups.pop(vg)
            return ok()
        if argv[:4] == ["diskutil", "eraseVolume", "free", "free"]:
            i = self.index_of_dev(argv[4])
            if i is None:
                return bad
            del self.entries[i]
            return ok()
        if argv[:2] == ["bless", "--setBoot"]:
            if self.fail_bless:
                return bad
            if self.bless_sets:
                self.boot = "disk3s1"
            return ok()
        if argv[:2] == ["bless", "--getBoot"]:
            return ok(("/dev/%s\n" % self.boot).encode())
        if argv[0] == "nvram":
            if argv[1] == "-d":
                self.nvram.pop(argv[2], None)
            else:
                k, v = argv[1].split("=", 1)
                self.nvram[k] = v
            return ok()
        if argv[0] == "rm":
            return bad if self.sip else ok()
        raise AssertionError("unexpected command %r" % (argv,))

    def guids(self):
        return [e["guid"] for e in self.entries]


def entries(with_decoy=False):
    e = [
        {"guid": G(1), "content": "Apple_APFS_ISC", "size": 5},
        {"guid": G(2), "content": APFS, "size": 400, "vgid": VG_MAC},
        {"guid": G(3), "content": APFS, "size": 100, "vgid": VG_LEG},
        {"guid": G(10), "content": APFS, "size": 2400, "vgid": VG_NEW},   # new stub store
        {"guid": G(11), "content": ESP, "size": 500},                      # new ESP
        {"guid": G(12), "content": "Microsoft Reserved", "size": 16, "name": "OBLLLOG"},  # log
        {"guid": G(13), "content": WIN, "size": 900},                      # Windows
        {"guid": G(4), "content": "Apple_APFS_Recovery", "size": 5},
    ]
    if with_decoy:
        e.insert(4, {"guid": G(99), "content": ESP, "size": 500, "name": "OpenBoot"})
    return e


def install(**kw):
    d = {"install_id": "i1", "vgid": VG_NEW, "stub_store_guid": G(10), "esp_guid": G(11), "log_guid": G(12),
         "windows_guids": [G(13)], "nvram_set": {"ob-default": None, "ob-autoboot": "1"}}
    d.update(kw)
    return d


OTHER = {"mount": "/Volumes/Mac", "dev": "disk3s1"}


class Ask:
    def __init__(self, *answers):
        self.a = list(answers)
        self.asked = []

    def __call__(self, prompt):
        self.asked.append(prompt)
        return self.a.pop(0) if self.a else ""


def go(sysm, ask, inst=None, **kw):
    out = []
    kw.setdefault("other", OTHER)
    rc = remove.run_remove(sysm, ask, out.append, inst or install(), **kw)
    return rc, out


def writes(sysm):
    return [c for c in sysm.log if c[0] in ("bless", "nvram", "rm") and c[1:2] != ["--getBoot"] or
            c[:3] in (("diskutil", "apfs", "deleteContainer"),) or c[:2] == ("diskutil", "eraseVolume")]


class TestRemove(unittest.TestCase):
    def test_bless_before_delete(self):
        s = FakeSystem(entries(), boot="disk9s1")
        rc, _ = go(s, Ask("remove", ""))
        self.assertEqual(rc, 0)
        verbs = [c[1] if c[0] == "bless" else c[2] if c[:2] == ("diskutil", "apfs") else c[1] for c in s.log
                 if c[0] == "bless" or c[:3] == ("diskutil", "apfs", "deleteContainer")]
        self.assertEqual(verbs, ["--setBoot", "--getBoot", "deleteContainer"])

    def test_no_delete_when_boot_volume_wrong(self):
        s = FakeSystem(entries(), boot="disk9s1", bless_sets=False)
        rc, out = go(s, Ask("remove", ""))
        self.assertEqual(rc, 3)
        self.assertFalse([c for c in s.log if c[0] == "diskutil" and c[1] in ("eraseVolume",) or
                          c[:3] == ("diskutil", "apfs", "deleteContainer")])
        self.assertEqual(s.guids(), [e["guid"] for e in entries()])

    def test_never_by_pattern(self):
        # a decoy ESP labelled OpenBoot sits next to the real one; a record without GUIDs selects nothing
        s = FakeSystem(entries(with_decoy=True), boot="disk9s1")
        rc, _ = go(s, Ask("remove", ""), inst={"vgid": VG_NEW})
        self.assertEqual(rc, 2)
        self.assertEqual(len(s.entries), 9)
        s = FakeSystem(entries(with_decoy=True), boot="disk9s1")
        rc, _ = go(s, Ask("remove", ""))
        self.assertEqual(rc, 0)
        self.assertIn(G(99), s.guids())

    def test_windows_only_with_second_typed(self):
        s = FakeSystem(entries(), boot="disk9s1")
        rc, out = go(s, Ask("remove", "yes"))
        self.assertEqual(rc, 0)
        self.assertIn(G(13), s.guids())
        s = FakeSystem(entries(), boot="disk9s1")
        rc, _ = go(s, Ask("remove", "remove-windows"))
        self.assertEqual(rc, 0)
        self.assertNotIn(G(13), s.guids())

    def test_legacy_refused(self):
        s = FakeSystem(entries(), boot="disk9s1")
        rc, out = go(s, Ask("remove"), legacy_vgid=VG_NEW)
        self.assertEqual(rc, 2)
        rc, out = go(s, Ask("remove"), inst=install(legacy=True))
        self.assertEqual(rc, 2)
        self.assertEqual(writes(s), [])

    def test_restores_only_own_nvram(self):
        s = FakeSystem(entries(), boot="disk9s1")
        s.nvram = {"ob-default": "legacy-thing", "ob-autoboot": "0", "ob-apple-accept": "keep", "other": "x"}
        rc, _ = go(s, Ask("remove", ""))
        self.assertEqual(rc, 0)
        self.assertEqual(s.nvram, {"ob-autoboot": "1", "ob-apple-accept": "keep", "other": "x"})

    def test_stub_only_rollback_returns_legacy_to_window(self):
        s = FakeSystem(entries(), boot="disk9s1")
        rc, _ = go(s, Ask("remove"), stub_only=True, other=None, predict=lambda: "window")
        self.assertEqual(rc, 0)
        self.assertEqual(s.guids(), [G(1), G(2), G(3), G(12), G(13), G(4)])
        self.assertFalse([c for c in s.log if c[0] in ("bless", "nvram", "rm")])
        s = FakeSystem(entries(), boot="disk9s1")
        rc, _ = go(s, Ask("remove"), stub_only=True, other=None, predict=lambda: "apple-entries")
        self.assertEqual(rc, 5)
        s = FakeSystem(entries())
        rc, _ = go(s, Ask("remove"), stub_only=True, other=None)
        self.assertEqual(rc, 2)

    def test_device_renumbering(self):
        s = FakeSystem(entries(), boot="disk9s1")
        rc, _ = go(s, Ask("remove", "remove-windows"))
        self.assertEqual(rc, 0)
        erased = [c[4] for c in s.log if c[:2] == ("diskutil", "eraseVolume")]
        # every erase targets the device that held the GUID at that moment: ESP, log, Windows shift down
        self.assertEqual(erased[0], "disk0s4")   # stub store
        self.assertEqual(erased[1], "disk0s4")   # ESP moved into its slot
        self.assertEqual(erased[2], "disk0s4")
        self.assertEqual(erased[3], "disk0s4")
        self.assertEqual(s.guids(), [G(1), G(2), G(3), G(4)])

    def test_iscpreboot_sip_blocked_reported(self):
        s = FakeSystem(entries(), boot="disk9s1", sip_blocks_rm=True)
        rc, out = go(s, Ask("remove", ""))
        self.assertEqual(rc, 0)
        self.assertTrue([o for o in out if "iSCPreboot" in o and "SIP" in o])

    def test_post_compare(self):
        class Tamper(FakeSystem):
            def __call__(self, argv, **kw):
                r = super().__call__(argv, **kw)
                if list(argv[:2]) == ["diskutil", "eraseVolume"]:
                    self.entries[0]["size"] += 1  # an unrelated entry changes behind our back
                return r
        s = Tamper(entries(), boot="disk9s1")
        rc, out = go(s, Ask("remove", ""))
        self.assertEqual(rc, 5)
        self.assertTrue([o for o in out if "VERIFY FAILED" in o])

    def test_not_confirmed_changes_nothing(self):
        s = FakeSystem(entries(), boot="disk9s1")
        rc, _ = go(s, Ask("no"))
        self.assertEqual(rc, 1)
        self.assertEqual(writes(s), [])

    def test_stale_record_refused(self):
        s = FakeSystem(entries(), boot="disk9s1")
        rc, _ = go(s, Ask("remove"), inst=install(stub_store_guid=G(2)))
        self.assertEqual(rc, 3)
        self.assertEqual(writes(s), [])


if __name__ == "__main__":
    unittest.main()
