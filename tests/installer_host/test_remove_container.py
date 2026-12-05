# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""remove in container mode: a stub group inside an existing APFS container. The only destructive verb is
deleteVolumeGroup of the recorded group; deleteContainer / eraseVolume / gpt are never issued, whatever the record says."""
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
U = lambda n: "BBBBBBBB-0000-0000-0000-%012d" % n  # noqa: E731
MAC_VOLS = (U(1), U(2))
NEW_VOLS = (U(5), U(6))
GAP_GUIDS = {"disk0s2": "00000000-0000-0000-0000-000000000010", "disk0s3": "00000000-0000-0000-0000-000000000011"}
FORBIDDEN = (("diskutil", "apfs", "deleteContainer"), ("diskutil", "eraseVolume"), ("diskutil", "apfs", "resizeContainer"))


class FakeCont:
    """One container disk3: Macintosh HD group (running), legacy group, the stub group; shared Preboot/Recovery."""

    def __init__(self, boot="disk3s1", booted=VG_MAC, stub_uuids=NEW_VOLS, fail_group_delete=False, stub_present=True):
        self.log = []
        self.mounts = {}          # device -> mount point (a directory of the test)
        self.mountable = {}       # device -> mount point `diskutil mount readOnly` yields
        self.boot = boot
        self.booted = booted
        self.fail = fail_group_delete
        self.vols = [("disk3s1", "Macintosh HD", ["System"], VG_MAC, U(1)), ("disk3s2", "Macintosh HD - Data", ["Data"], VG_MAC, U(2)),
                     ("disk3s3", "Preboot", ["Preboot"], "", U(20)), ("disk3s4", "Recovery", ["Recovery"], "", U(21)),
                     ("disk3s7", "Data", ["Data"], VG_LEG, U(3)), ("disk3s8", "System", ["System"], VG_LEG, U(4))]
        if stub_present:
            self.vols += [("disk3s9", "OpenBoot - Data", ["Data"], VG_NEW, stub_uuids[0]),
                          ("disk3s10", "OpenBoot", ["System"], VG_NEW, stub_uuids[1])]

    def __call__(self, argv, capture_output=False, **kw):
        argv = list(argv)
        self.log.append(tuple(argv))
        ok = lambda out=b"": SimpleNamespace(returncode=0, stdout=out)  # noqa: E731
        bad = SimpleNamespace(returncode=1, stdout=b"")
        if argv[:5] == ["ioreg", "-p", "IODeviceTree", "-l", "-n"]:
            return ok(('"apfs-preboot-uuid" = <"%s">\n' % self.booted).encode())
        if argv[:3] == ["diskutil", "apfs", "list"]:
            return ok(plistlib.dumps({"Containers": [{"ContainerReference": "disk3", "DesignatedPhysicalStore": "disk0s2",
                "CapacityCeiling": 1, "CapacityFree": 1, "Volumes": [
                    {"DeviceIdentifier": d, "Name": n, "Roles": r, "APFSVolumeUUID": u} for d, n, r, g, u in self.vols]}]}))
        if argv[:3] == ["diskutil", "list", "-plist"]:
            return ok(plistlib.dumps({"AllDisksAndPartitions": [{"DeviceIdentifier": "disk0", "Size": 10 ** 12, "Partitions": [
                {"DeviceIdentifier": "disk0s2", "Content": "Apple_APFS", "Size": 400},
                {"DeviceIdentifier": "disk0s3", "Content": "EFI", "Size": 500}]}]}))
        if argv[:3] == ["diskutil", "info", "-plist"] and argv[3] in ("disk0s2", "disk0s3"):
            return ok(plistlib.dumps({"DiskUUID": GAP_GUIDS[argv[3]]}))
        if argv[:3] == ["diskutil", "info", "-plist"]:
            v = next((v for v in self.vols if v[0] == argv[3]), None)
            d = {"APFSVolumeGroupID": v[3]} if v else None
            if d is not None and argv[3] in self.mounts:
                d["MountPoint"] = self.mounts[argv[3]]
            return ok(plistlib.dumps(d)) if v else bad
        if argv[:3] == ["diskutil", "mount", "readOnly"]:
            if argv[3] not in self.mountable:
                return bad
            self.mounts[argv[3]] = self.mountable[argv[3]]
            return ok()
        if argv[:2] == ["diskutil", "unmount"]:
            self.mounts.pop(argv[2], None)
            return ok()
        if argv[:4] == ["diskutil", "apfs", "deleteVolume", argv[3] if len(argv) > 3 else ""] and len(argv) == 4:
            self.vols = [v for v in self.vols if v[0] != argv[3]]
            return ok()
        if argv[:2] == ["bless", "--getBoot"]:
            return ok(("/dev/%s\n" % self.boot).encode() if self.boot else b"")
        if argv[:4] == ["diskutil", "apfs", "deleteVolumeGroup", argv[3] if len(argv) > 3 else ""] and len(argv) == 4:
            if self.fail:
                return bad
            self.vols = [v for v in self.vols if v[3] != argv[3]]
            return ok()
        raise AssertionError("unexpected command %r" % (argv,))

    def destructive(self):
        return [c for c in self.log if c[:3] == ("diskutil", "apfs", "deleteVolumeGroup") or c[:3] == ("diskutil", "apfs", "deleteVolume") or any(c[:len(f)] == f for f in FORBIDDEN)
                or c[0] in ("gpt", "sgdisk") or c[:2] == ("diskutil", "partitionDisk")]


def rec(**kw):
    d = {"install_id": "i1", "placement": "container", "vgid": VG_NEW, "stub_volume_uuids": list(NEW_VOLS),
         "adopted": {"from_vgid": VG_LEG}, "nvram_set": {}}
    d.update(kw)
    return d


def kit_state(td, lines):
    """A stub System volume mount point holding OpenBoot/1tr/state.txt with `lines`."""
    d = os.path.join(td, "stubsys", "OpenBoot", "1tr")
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, "state.txt"), "w") as f:
        f.write("".join(ln + "\n" for ln in lines))
    return os.path.join(td, "stubsys")


def go(sysm, inst, answers=("remove",), **kw):
    out, ans = [], list(answers)
    kw.setdefault("stub_only", True)
    kw.setdefault("predict", lambda: "window")
    rc = remove.run_remove(sysm, lambda p: ans.pop(0) if ans else "", out.append, inst, **kw)
    return rc, out


class TestContainerRemove(unittest.TestCase):
    def test_removes_only_the_recorded_group(self):
        s = FakeCont()
        rc, out = go(s, rec())
        self.assertEqual(rc, 0, out)
        self.assertEqual(s.destructive(), [("diskutil", "apfs", "deleteVolumeGroup", VG_NEW)])
        self.assertEqual({v[3] for v in s.vols}, {"", VG_MAC, VG_LEG})

    def test_full_remove_flavour_also_only_group(self):
        s = FakeCont()
        rc, out = go(s, rec(), stub_only=False, predict=None)
        self.assertEqual(rc, 0, out)
        self.assertEqual(s.destructive(), [("diskutil", "apfs", "deleteVolumeGroup", VG_NEW)])

    def test_old_gap_shape_with_container_id_refused(self):
        for extra in ({"container": "disk3"}, {"container_ref": "disk3"}, {"container_id": "disk3"}):
            for stub_only in (True, False):
                s = FakeCont()
                inst = {"vgid": VG_NEW, "stub_store_guid": "00000000-0000-0000-0000-000000000010",
                        "esp_guid": "00000000-0000-0000-0000-000000000011"}
                inst.update(extra)
                rc, out = go(s, inst, stub_only=stub_only, predict=(lambda: "window") if stub_only else None,
                             other={"mount": "/Volumes/M", "dev": "disk3s1"})
                self.assertEqual(rc, 2, out)
                self.assertEqual(s.destructive(), [])

    def test_gap_shape_naming_the_main_container_never_deletes_it(self):
        # no `created`; the store/ESP GUIDs resolve; the container holds the running group: the shared guard stops it
        # before any deleteContainer, in both flavours
        for vg in (VG_MAC, VG_NEW):
            for stub_only in (True, False):
                s = FakeCont()
                inst = {"vgid": vg, "stub_store_guid": GAP_GUIDS["disk0s2"], "esp_guid": GAP_GUIDS["disk0s3"]}
                rc, out = go(s, inst, stub_only=stub_only, predict=(lambda: "window") if stub_only else None,
                             other={"mount": "/Volumes/M", "dev": "disk3s1"})
                self.assertEqual(rc, 3, (vg, out))
                self.assertEqual(s.destructive(), [])

    def test_guard_container_unit(self):
        s = FakeCont()
        with self.assertRaises(remove.Stop):
            remove._guard_container(s, ("disk3", [("disk3s1", VG_MAC), ("disk3s9", VG_NEW)]), VG_NEW)
        with self.assertRaises(remove.Stop):
            remove._guard_container(s, ("disk3", [("disk3s9", VG_NEW), ("disk3s7", VG_LEG)]), VG_NEW)
        remove._guard_container(s, ("disk3", [("disk3s9", VG_NEW)]), VG_NEW)

    def test_main_group_refused(self):
        # the running group (3) and the legacy group = the adopt source (2), each with its real, matching volume UUIDs
        for vg, vols, want in ((VG_MAC, MAC_VOLS, 3), (VG_LEG, (U(3), U(4)), 2)):
            s = FakeCont()
            rc, out = go(s, rec(vgid=vg, stub_volume_uuids=list(vols), adopted={"from_vgid": VG_LEG}))
            self.assertEqual(rc, want, out)
            self.assertEqual(s.destructive(), [], vg)

    def test_legacy_and_adopt_source_refused(self):
        s = FakeCont()
        self.assertEqual(go(s, rec(), legacy_vgid=VG_NEW)[0], 2)
        self.assertEqual(go(s, rec(legacy=True))[0], 2)
        self.assertEqual(go(s, rec(adopted={"from_vgid": VG_NEW}))[0], 2)
        self.assertEqual(s.destructive(), [])

    def test_volume_set_must_equal_recorded(self):
        s = FakeCont(stub_uuids=(U(7), U(8)))
        rc, out = go(s, rec())
        self.assertEqual(rc, 3, out)
        s = FakeCont()
        rc, out = go(s, rec(stub_volume_uuids=[NEW_VOLS[0]]))
        self.assertEqual(rc, 3, out)
        s = FakeCont()
        s.vols.append(("disk3s11", "Extra", ["Data"], VG_NEW, U(9)))
        self.assertEqual(go(s, rec())[0], 3)
        self.assertEqual(s.destructive(), [])

    def test_boot_volume_in_stub_group_stops(self):
        s = FakeCont(boot="disk3s10")
        rc, out = go(s, rec())
        self.assertEqual(rc, 3, out)
        self.assertEqual(s.destructive(), [])
        s = FakeCont()
        s.boot = ""
        self.assertEqual(go(s, rec())[0], 3)

    def test_running_group_unknown_or_equal_stops(self):
        s = FakeCont(booted=VG_NEW)
        self.assertEqual(go(s, rec())[0], 3)
        s = FakeCont(booted="")
        self.assertEqual(go(s, rec())[0], 3)
        self.assertEqual(s.destructive(), [])

    def test_not_confirmed_changes_nothing(self):
        s = FakeCont()
        rc, _ = go(s, rec(), answers=("no",))
        self.assertEqual(rc, 1)
        self.assertEqual(s.destructive(), [])

    def test_group_already_gone(self):
        s = FakeCont(stub_present=False)
        rc, out = go(s, rec())
        self.assertEqual(rc, 0)
        self.assertEqual(s.destructive(), [])

    def test_delete_failure_and_gate(self):
        self.assertEqual(go(FakeCont(fail_group_delete=True), rec())[0], 4)
        self.assertEqual(go(FakeCont(), rec(), predict=lambda: "apple-entries")[0], 5)
        self.assertEqual(go(FakeCont(), rec(), predict=None)[0], 2)

    def test_hostile_records(self):
        long_bad = [
            {"vgid": "../../etc"}, {"vgid": VG_NEW + "; rm"}, {"vgid": None}, {"vgid": ["x"]}, {"vgid": ""},
            {"stub_volume_uuids": []}, {"stub_volume_uuids": None}, {"stub_volume_uuids": "x"}, {"stub_volume_uuids": [1, 2]},
            {"stub_volume_uuids": {"a": "b"}}, {"stub_volume_uuids": [NEW_VOLS[0], NEW_VOLS[0]]},
            {"stub_volume_uuids": ["not-a-uuid", NEW_VOLS[1]]},
            {"created": {"stub": {"guid": "00" * 16, "raw": ""}}}, {"stub_store_guid": "00000000-0000-0000-0000-000000000010"},
            {"esp_guid": "00000000-0000-0000-0000-000000000011"}, {"log_guid": "x"}, {"windows_guids": []},
        ]
        for k in long_bad:
            s = FakeCont()
            rc, out = go(s, rec(**k))
            self.assertEqual(rc, 2, (k, out))
            self.assertEqual(s.destructive(), [], k)
        for ad in (None, {}, {"from_vgid": "x"}, {"from_vgid": VG_NEW}, "x", [VG_LEG]):
            s = FakeCont()
            self.assertEqual(go(s, rec(adopted=ad))[0], 2, ad)
            self.assertEqual(s.destructive(), [])
        for pl in ("gap", "", None, 1, "CONTAINER", ["container"]):
            s = FakeCont()
            rc, out = go(s, rec(placement=pl))
            self.assertEqual(rc, 2, (pl, out))
            self.assertEqual(s.destructive(), [])
        # missing keys
        for drop in ("vgid", "stub_volume_uuids", "placement", "adopted"):
            inst = rec()
            del inst[drop]
            s = FakeCont()
            self.assertEqual(go(s, inst)[0], 2, drop)
            self.assertEqual(s.destructive(), [])

    def test_never_container_or_partition_verbs_in_any_flag_combo(self):
        for stub_only in (True, False):
            for legacy in (None, VG_LEG):
                for ans in ("remove", "no", ""):
                    s = FakeCont()
                    go(s, rec(), answers=(ans, "remove-windows"), stub_only=stub_only, legacy_vgid=legacy,
                       predict=(lambda: "window") if stub_only else None, other={"mount": "/Volumes/M", "dev": "disk3s1"})
                    for c in s.log:
                        self.assertFalse(any(c[:len(f)] == f for f in FORBIDDEN), c)
                        self.assertNotIn(c[0], ("gpt", "sgdisk", "rm", "nvram"))


class TestFilledGroupNeedsUndo(unittest.TestCase):                       # M5
    def setUp(self):
        import tempfile
        self.td = tempfile.TemporaryDirectory()
        self.addCleanup(self.td.cleanup)
        self.st = os.path.join(self.td.name, "state.json")

    def kit_recorded(self):
        import state
        state.save(self.st, {"kit_written": True})

    def test_refuses_a_filled_group_until_the_undo_ran(self):
        self.kit_recorded()
        s = FakeCont()
        s.mounts["disk3s10"] = kit_state(self.td.name, ["fill.start=x", "fill=ok", "fill.check=ok"])
        rc, out = go(s, rec(), stub_only=False, predict=None, other={"mount": "/", "dev": "disk3s1"}, state_path=self.st)
        self.assertEqual(rc, 3, out)
        self.assertEqual(s.destructive(), [])
        self.assertTrue(any("1TR undo has not been run" in o for o in out), out)
        self.assertTrue(any('ob1tr.sh" --undo' in o for o in out), out)

    def test_allows_it_after_undo_ok(self):
        self.kit_recorded()
        s = FakeCont()
        s.mounts["disk3s10"] = kit_state(self.td.name, ["fill.start=x", "fill=ok", "undo=ok"])
        rc, out = go(s, rec(), state_path=self.st)
        self.assertEqual(rc, 0, out)
        self.assertEqual(s.destructive(), [("diskutil", "apfs", "deleteVolumeGroup", VG_NEW)])

    def test_a_refill_after_an_undo_needs_a_new_undo(self):
        self.kit_recorded()
        s = FakeCont()
        s.mounts["disk3s10"] = kit_state(self.td.name, ["fill=ok", "undo=ok", "fill.start=y"])
        rc, out = go(s, rec(), state_path=self.st)
        self.assertEqual(rc, 3, out)
        self.assertEqual(s.destructive(), [])

    def test_kit_written_and_unreadable_state_refuses(self):
        self.kit_recorded()
        s = FakeCont()                                   # System volume not mounted and not mountable
        rc, out = go(s, rec(), state_path=self.st)
        self.assertEqual(rc, 3, out)
        self.assertEqual(s.destructive(), [])
        self.assertTrue(any("cannot be read" in o for o in out), out)

    def test_kit_written_never_filled_is_removable(self):
        self.kit_recorded()
        s = FakeCont()
        s.mounts["disk3s10"] = os.path.join(self.td.name, "empty")
        os.makedirs(s.mounts["disk3s10"])
        rc, out = go(s, rec(), state_path=self.st)
        self.assertEqual(rc, 0, out)

    def test_a_read_only_mount_is_made_for_the_read_and_undone(self):
        self.kit_recorded()
        s = FakeCont()
        s.mountable["disk3s10"] = kit_state(self.td.name, ["fill=ok", "undo=ok"])
        rc, out = go(s, rec(), state_path=self.st)
        self.assertEqual(rc, 0, out)
        self.assertIn(("diskutil", "mount", "readOnly", "disk3s10"), s.log)
        self.assertIn(("diskutil", "unmount", "disk3s10"), s.log)

    def test_no_kit_no_probe_no_mount(self):
        s = FakeCont()
        rc, out = go(s, rec(), state_path=self.st)
        self.assertEqual(rc, 0, out)
        self.assertNotIn(("diskutil", "mount", "readOnly", "disk3s10"), s.log)

    def test_leftover_preboot_dir_is_reported_with_the_exact_command(self):
        s = FakeCont()
        left = os.path.join(self.td.name, "Preboot")
        os.makedirs(os.path.join(left, VG_NEW))
        old = remove.PREBOOT_MOUNT
        remove.PREBOOT_MOUNT = left
        self.addCleanup(setattr, remove, "PREBOOT_MOUNT", old)
        rc, out = go(s, rec(), state_path=self.st)
        self.assertEqual(rc, 0, out)
        self.assertTrue(any("survives" in o and "rm -rf" in o and VG_NEW in o for o in out), out)


class TestHalfMadeGroup(unittest.TestCase):                              # M6
    def half(self, **kw):
        d = {"install_id": "i1", "placement": "container", "container_ref": "disk3", "partial": True,
             "stub_volume_uuids": [NEW_VOLS[0]], "pending_volume": "OpenBoot", "adopted": {"from_vgid": VG_LEG}}
        d.update(kw)
        return d

    def lone_data(self):
        s = FakeCont()
        s.vols = [v for v in s.vols if v[0] != "disk3s10"]          # only D was created
        return s

    def test_a_half_made_record_is_actionable_and_deletes_only_recorded_volumes(self):
        s = self.lone_data()
        rc, out = go(s, self.half())
        self.assertEqual(rc, 0, out)
        self.assertEqual(s.destructive(), [("diskutil", "apfs", "deleteVolume", "disk3s9")])
        self.assertEqual({v[0] for v in s.vols}, {"disk3s1", "disk3s2", "disk3s3", "disk3s4", "disk3s7", "disk3s8"})

    def test_both_volumes_made_but_no_vgid_yet(self):
        s = FakeCont()
        rc, out = go(s, self.half(stub_volume_uuids=list(NEW_VOLS)))
        self.assertEqual(rc, 0, out)
        self.assertEqual([c[3] for c in s.destructive()], ["disk3s10", "disk3s9"])        # System first

    def test_a_recorded_uuid_that_sits_in_another_group_is_refused(self):
        s = FakeCont()
        rc, out = go(s, self.half(stub_volume_uuids=[U(7)]))      # U(7) not present: nothing to remove
        self.assertEqual(rc, 0, out)
        self.assertEqual(s.destructive(), [])
        s = FakeCont()
        rc, out = go(s, self.half(stub_volume_uuids=[U(3)]))      # U(3) is the legacy Data volume
        self.assertEqual(rc, 3, out)
        self.assertEqual(s.destructive(), [])
        s = FakeCont()
        rc, out = go(s, self.half(stub_volume_uuids=[U(1)]))      # U(1) is Macintosh HD (the running group)
        self.assertEqual(rc, 3, out)
        self.assertEqual(s.destructive(), [])

    def test_an_unrecorded_extra_volume_in_the_group_is_refused(self):
        s = FakeCont()
        rc, out = go(s, self.half(stub_volume_uuids=[NEW_VOLS[0]]))   # S of the group exists but is not recorded
        self.assertEqual(rc, 3, out)
        self.assertEqual(s.destructive(), [])

    def test_nothing_recorded_but_a_volume_of_that_name_exists_is_never_deleted_by_name(self):
        s = self.lone_data()
        s.vols.append(("disk3s11", "OpenBoot", ["System"], VG_NEW, U(30)))
        rc, out = go(s, self.half(stub_volume_uuids=[]))
        self.assertEqual(rc, 2, out)
        self.assertEqual(s.destructive(), [])
        self.assertTrue(any("NOT touched" in o for o in out), out)

    def test_boot_volume_in_the_stub_is_a_stop(self):
        s = self.lone_data()
        s.boot = "disk3s9"
        rc, out = go(s, self.half())
        self.assertEqual(rc, 3, out)
        self.assertEqual(s.destructive(), [])

    def test_a_partial_flag_cannot_smuggle_a_vgid_record_past_the_full_checks(self):
        s = FakeCont()
        rc, out = go(s, rec(partial=True, stub_volume_uuids=[NEW_VOLS[0]]))
        self.assertEqual(rc, 3, out)
        self.assertEqual(s.destructive(), [])


if __name__ == "__main__":
    unittest.main()