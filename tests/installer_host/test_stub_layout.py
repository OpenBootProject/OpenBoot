# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Stub layout at Asahi parity and the step-2 rename choreography. Synthetic bundle and volumes only.

The spec list below is taken from the Asahi installer's stub layout (src/stub.py): what lands on the System, Preboot and Recovery
volumes, and the order of the renames around `bless`.
"""
import os
import plistlib
import sys
import tempfile
import unittest
from types import SimpleNamespace

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tools", "obinstall", "src"))
sys.path.insert(0, HERE)

import handoff  # noqa: E402
import step2gen  # noqa: E402
import stub  # noqa: E402
import test_stub as TS  # noqa: E402

VG = TS.GROUP
CS = "System/Library/CoreServices"


def two_identity_manifest():
    m = TS.build_manifest()
    other = dict(m["BuildIdentities"][0], ApChipID="0x1", ApBoardID="0x2")
    m["BuildIdentities"].append(other)
    return m


class Layout(unittest.TestCase):
    def setUp(self):
        self.t = tempfile.TemporaryDirectory()
        self.addCleanup(self.t.cleanup)
        self.bundle = os.path.join(self.t.name, "bundle")
        files = dict(TS.FILES)
        files["BuildManifest.plist"] = plistlib.dumps(two_identity_manifest())
        self.files = files
        b = TS.RB.select(TS.devices(), TS.si(), two_identity_manifest())
        req, opt = TS.RB.members_for(two_identity_manifest(), b)
        TS.RB.fetch(b, self.bundle, req, TS.FakeTransport(TS.make_zip(files)), TS.ALLOW, opt)
        self.vols = os.path.join(self.t.name, "vols")
        os.makedirs(self.vols)
        self.ops = TS.FakeOps(self.vols)
        self.S, self.B, self.R = (os.path.join(self.vols, r) for r in "SBR")

    def build(self, **kw):
        return stub.build("disk9", self.bundle, stub.AdminInfo("alice", TS.admin_plist()), self.ops, out=lambda *_: None,
                          icon=b"icns", finish_app={"Contents/Info.plist": b"x", "Contents/Resources/step2.sh": b"#!/bin/sh\n"},
                          chip_id=TS.CHIP, board_id=TS.BOARD, **kw)

    def test_tree_equals_the_asahi_spec_list(self):
        self.build()
        pre = os.path.join(self.B, VG)
        spec = {
            self.S: [CS + "/SystemVersion.plist", CS + "/PlatformSupport.plist", "usr/standalone/bootcaches.plist", ".VolumeIcon.icns",
                     ".IAPhysicalMedia", "Finish Installation.app/Contents/Info.plist", "Finish Installation.app/Contents/Resources/step2.sh"],
            pre: ["stub-bundle.json", "var/db/AdminUserRecoveryInfo.plist", "restore/BuildManifest.plist", "restore/SystemVersion.plist",
                  "restore/RestoreVersion.plist", "restore/usr/standalone/bootcaches.plist", "restore/Firmware/all_flash/iBoot.im4p"],
            os.path.join(self.R, VG): ["usr/standalone/firmware/arm64eBaseSystem.dmg"],
        }
        for root, rels in spec.items():
            for rel in rels:
                self.assertTrue(os.path.isfile(os.path.join(root, rel)), rel)
        # the recoveryOS image is not in the restore bundle, and the OS / cryptex images were never fetched
        self.assertFalse(os.path.exists(os.path.join(pre, "restore", "BaseSystem")))

    def test_system_volume_symlink_to_the_restore_bundle(self):
        self.build()
        link = os.path.join(self.S, "restore")
        self.assertTrue(os.path.islink(link))
        self.assertEqual(os.readlink(link), os.path.join(self.B, VG, "restore"))

    # real shape of a macOS 26 bootcaches.plist (anonymised): a bless2 dict with BootObjects and NO RestoreBundlePath
    REAL_BC = {"bless2": {"BootObjects": {"ANE": "./usr/standalone/firmware/FUD/ANE.img4", "AOP": "./usr/standalone/firmware/FUD/AOP.img4"},
                          "BootObjectsPath": "usr/standalone/firmware"},
               "preBootPaths": {"Boot": "/usr/standalone/firmware"}}

    def set_bc(self, bc):
        with open(os.path.join(self.bundle, "usr/standalone/bootcaches.plist"), "wb") as f:
            f.write(plistlib.dumps(bc))

    def stub_bc(self):
        return plistlib.load(open(os.path.join(self.S, "usr/standalone/bootcaches.plist"), "rb"))

    def test_stub_bootcaches_names_its_own_restore_dir_absolute(self):
        self.build()
        want = "/System/Volumes/Preboot/%s/restore" % VG
        bc = self.stub_bc()
        self.assertEqual(bc["bless2"]["RestoreBundlePath"], want)
        # everything else of the bundle's file is kept; the restore bundle keeps the bundle's own bytes
        orig = plistlib.loads(self.files["usr/standalone/bootcaches.plist"])
        bc["bless2"].pop("RestoreBundlePath")
        orig["bless2"].pop("RestoreBundlePath", None)
        self.assertEqual(bc, orig)
        self.assertEqual(open(os.path.join(self.B, VG, "restore/usr/standalone/bootcaches.plist"), "rb").read(),
                         self.files["usr/standalone/bootcaches.plist"])

    def test_running_plist_without_the_key_real_shape_builds(self):
        self.set_bc(self.REAL_BC)
        self.build()
        self.assertEqual(self.stub_bc()["bless2"]["RestoreBundlePath"], "/System/Volumes/Preboot/%s/restore" % VG)
        self.assertEqual(self.stub_bc()["bless2"]["BootObjects"], self.REAL_BC["bless2"]["BootObjects"])
        self.assertTrue(os.path.isfile(os.path.join(self.B, VG, "restore/RestoreVersion.plist")))
        self.assertEqual(os.readlink(os.path.join(self.S, "restore")), os.path.join(self.B, VG, "restore"))

    def test_running_plist_without_bless2_at_all_builds(self):
        self.set_bc({"preBootPaths": {}})
        self.build()
        self.assertEqual(self.stub_bc()["bless2"]["RestoreBundlePath"], "/System/Volumes/Preboot/%s/restore" % VG)

    def test_present_key_is_a_cross_check_only(self):
        # the running Mac's key names ITS group; the stub gets its own VGID, the directory name below it is kept
        for key, sub in (("restore2/bundle", "restore2/bundle"), ("/System/Volumes/Preboot/%s/restore2" % ("1" * 8 + VG[8:]), "restore2"),
                         ("restore", "restore")):
            self.set_bc({"bless2": {"RestoreBundlePath": key}})
            self.build()
            self.assertEqual(self.stub_bc()["bless2"]["RestoreBundlePath"], "/System/Volumes/Preboot/%s/%s" % (VG, sub), key)
            self.assertTrue(os.path.isfile(os.path.join(self.B, VG, sub, "RestoreVersion.plist")), key)
            self.assertEqual(os.readlink(os.path.join(self.S, sub)), os.path.join(self.B, VG, sub))
            import shutil
            shutil.rmtree(self.vols)
            os.makedirs(self.vols)
            self.ops = TS.FakeOps(self.vols)

    def test_unsafe_present_restore_bundle_path_refused_before_any_volume(self):
        for bc in ({"bless2": {"RestoreBundlePath": "../x"}}, {"bless2": {"RestoreBundlePath": "/abs"}},
                   {"bless2": {"RestoreBundlePath": "/System/Volumes/Preboot/not-a-guid/restore"}},
                   {"bless2": {"RestoreBundlePath": "/System/Volumes/Preboot/%s/../x" % VG}},
                   {"bless2": {"RestoreBundlePath": 5}}, {"bless2": {"RestoreBundlePath": ""}}):
            self.set_bc(bc)
            with self.assertRaises(stub.StubError, msg=bc):
                self.build()
            self.assertEqual(self.ops.calls, [])

    def test_missing_sources_refused_before_any_volume(self):
        for rel in ("SystemVersion.plist", "RestoreVersion.plist", "usr/standalone/bootcaches.plist"):
            p = os.path.join(self.bundle, *rel.split("/"))
            keep = open(p, "rb").read()
            os.unlink(p)
            with self.assertRaises(stub.StubError):
                self.build()
            self.assertEqual(self.ops.calls, [], rel)
            open(p, "wb").write(keep)

    def test_systemversion_is_the_real_one_with_the_suffix_only_in_the_visible_version(self):
        self.build()
        sv = plistlib.load(open(os.path.join(self.S, CS, "SystemVersion.plist"), "rb"))
        want = dict(TS.SYSVER, ProductUserVisibleVersion="26.3 (stub)")
        self.assertEqual(sv, want)
        rsv = plistlib.load(open(os.path.join(self.B, VG, "restore/SystemVersion.plist"), "rb"))
        self.assertEqual(rsv, TS.SYSVER)            # the restore bundle carries the unsuffixed one

    def test_marker_names_the_app(self):
        self.build()
        m = plistlib.load(open(os.path.join(self.S, ".IAPhysicalMedia"), "rb"))
        self.assertEqual(m, {"AppName": "Finish Installation.app", "ProductBuildVersion": "TB1", "ProductVersion": "26.3"})

    def test_restore_manifest_is_reduced_to_one_identity(self):
        self.build()
        m = plistlib.load(open(os.path.join(self.B, VG, "restore/BuildManifest.plist"), "rb"))
        self.assertEqual(len(m["BuildIdentities"]), 1)
        self.assertEqual(int(m["BuildIdentities"][0]["ApChipID"], 0), TS.CHIP)

    def test_manifest_without_this_machines_identity_refused_before_any_volume(self):
        with self.assertRaises(stub.StubError):
            stub.build("disk9", self.bundle, stub.AdminInfo("alice", TS.admin_plist()), self.ops, out=lambda *_: None,
                       chip_id=0x1234, board_id=0x56)
        self.assertEqual(self.ops.calls, [])

    def test_ambiguous_identity_without_chip_and_board_refused(self):
        with self.assertRaises(stub.StubError):
            stub.build("disk9", self.bundle, stub.AdminInfo("alice", TS.admin_plist()), self.ops, out=lambda *_: None)
        self.assertEqual(self.ops.calls, [])


class Renames(unittest.TestCase):
    def setUp(self):
        self.t = tempfile.TemporaryDirectory()
        self.addCleanup(self.t.cleanup)
        self.s = self.t.name
        os.makedirs(os.path.join(self.s, CS))
        self.sv = os.path.join(self.s, CS, "SystemVersion.plist")
        self.svd = os.path.join(self.s, CS, "SystemVersion-disabled.plist")
        self.iapm = os.path.join(self.s, ".IAPhysicalMedia")
        self.iapmd = os.path.join(self.s, "IAPhysicalMedia-disabled.plist")
        open(self.sv, "w").write("sv")
        open(self.iapm, "w").write("m")

    def test_prepare_for_step2_and_back(self):
        stub.prepare_for_step2(self.s)
        self.assertFalse(os.path.exists(self.sv))
        self.assertEqual(open(self.svd).read(), "sv")
        self.assertTrue(os.path.exists(self.iapm))
        stub.prepare_for_bless(self.s)
        self.assertTrue(os.path.exists(self.sv))
        self.assertFalse(os.path.exists(self.svd))
        stub.prepare_for_bless(self.s)               # idempotent

    def test_prepare_for_step2_enables_a_disabled_marker(self):
        os.replace(self.iapm, self.iapmd)
        stub.prepare_for_step2(self.s)
        self.assertTrue(os.path.exists(self.iapm))
        self.assertFalse(os.path.exists(self.iapmd))

    def test_prepare_for_step2_without_any_marker_changes_nothing(self):
        os.unlink(self.iapm)
        with self.assertRaises(stub.StubError):
            stub.prepare_for_step2(self.s)
        self.assertTrue(os.path.exists(self.sv))

    def test_prepare_for_bless_without_systemversion_refused(self):
        os.unlink(self.sv)
        with self.assertRaises(stub.StubError):
            stub.prepare_for_bless(self.s)

    def test_enable_marker(self):
        self.assertFalse(stub.enable_marker(self.s))
        os.replace(self.iapm, self.iapmd)
        self.assertTrue(stub.enable_marker(self.s))
        self.assertTrue(os.path.exists(self.iapm))
        os.unlink(self.iapm)
        with self.assertRaises(stub.StubError):
            stub.enable_marker(self.s)


class HandoffOrder(unittest.TestCase):
    """bless sees SystemVersion.plist; the rename to -disabled happens after the boot-volume check and the Enter, before the shutdown."""

    def setUp(self):
        self.t = tempfile.TemporaryDirectory()
        self.addCleanup(self.t.cleanup)
        self.s = self.t.name
        os.makedirs(os.path.join(self.s, CS))
        self.sv = os.path.join(self.s, CS, "SystemVersion.plist")
        open(self.sv, "w").write("sv")
        open(os.path.join(self.s, ".IAPhysicalMedia"), "w").write("m")
        self.states = []
        self.fake = _Fake(self.s, self.states, self.sv)

    def go(self, *lines, pw="p"):
        self.out = []
        asks = list(lines)

        def ask(prompt):
            if not asks:
                raise EOFError
            return asks.pop(0)
        return handoff.run_handoff({"vgid": VG, "system_dev": "disk9s1", "admin": "alice"}, self.fake, ask, lambda p: pw, self.out.append)

    def test_order_bless_then_rename_then_shutdown(self):
        self.assertEqual(self.go("bless", ""), 0, self.out)
        self.assertEqual(self.states, [("bless", True), ("shutdown", False)])
        self.assertTrue(os.path.exists(os.path.join(self.s, CS, "SystemVersion-disabled.plist")))
        self.assertTrue(os.path.exists(os.path.join(self.s, ".IAPhysicalMedia")))

    def test_failed_bless_leaves_systemversion_in_place(self):
        self.fake.bless_rc = 1
        self.assertEqual(self.go("bless", pw="p"), 3)
        self.assertTrue(os.path.exists(self.sv))

    def test_no_enter_means_no_rename_and_no_shutdown(self):
        self.assertEqual(self.go("bless"), 1)
        self.assertTrue(os.path.exists(self.sv))
        self.assertNotIn("shutdown", [s[0] for s in self.states])

    def test_prepare_failure_stops_before_the_shutdown(self):
        os.unlink(os.path.join(self.s, ".IAPhysicalMedia"))
        self.assertEqual(self.go("bless", ""), 6, self.out)
        self.assertTrue(os.path.exists(self.sv))               # put back / never moved
        self.assertNotIn("shutdown", [s[0] for s in self.states])

    def test_unmounted_volume_is_refused_before_bless(self):
        self.fake.mp = ""
        self.assertEqual(self.go("bless", ""), 2)
        self.assertNotIn("bless", [s[0] for s in self.states])


class _Fake:
    """diskutil/bless/shutdown stand-in for the stub System volume at `mp`; records whether SystemVersion.plist exists per call."""

    def __init__(self, mp, states, sv):
        self.mp, self.states, self.sv, self.bless_rc = mp, states, sv, 0

    def __call__(self, argv, capture_output=False, input=None, **kw):
        o, rc = b"", 0
        if argv[:2] == ["bless", "--setBoot"]:
            self.states.append(("bless", os.path.exists(self.sv)))
            rc = self.bless_rc
        elif argv[:3] == ["diskutil", "apfs", "list"]:
            o = plistlib.dumps({"Containers": [{"ContainerReference": "disk9", "DesignatedPhysicalStore": "disk0s2", "CapacityCeiling": 1,
                                                "CapacityFree": 1, "Volumes": [{"DeviceIdentifier": "disk9s1", "Name": "OpenBoot",
                                                                                "Roles": ["System"], "APFSVolumeGroupID": VG,
                                                                                "APFSVolumeUUID": "A" * 8 + "-0000-0000-0000-000000000001"}]}]})
        elif argv[:3] == ["diskutil", "info", "-plist"]:
            o = plistlib.dumps({"APFSVolumeGroupID": VG, "MountPoint": self.mp})
        elif argv == ["bless", "--getBoot"]:
            o = b"/dev/disk9s1"
        elif argv[0] == "shutdown":
            self.states.append(("shutdown", os.path.exists(self.sv)))
        return SimpleNamespace(returncode=rc, stdout=o, stderr=b"")


class UpdateMarker(unittest.TestCase):
    def test_update_reenables_the_marker(self):
        with tempfile.TemporaryDirectory() as d:
            sysd = os.path.join(d, "sys")
            os.makedirs(sysd)
            open(os.path.join(sysd, "IAPhysicalMedia-disabled.plist"), "w").write("m")

            def mk(name, tag):
                b = bytearray(step2gen.KC_SIZE)
                b[:len(tag)] = tag
                b[step2gen.PKG_OFF:step2gen.PKG_OFF + 8] = b"OBFDPKG1"
                b[step2gen.PKG_OFF + 16384:step2gen.PKG_OFF + 16392] = b"OBSLOT01"
                p = os.path.join(d, name)
                open(p, "wb").write(b)
                return p
            a, b2 = mk("a", b"a"), mk("b", b"b")
            vg = "11111111-2222-3333-4444-555555555555"
            step2gen.stage_objects(sysd, a, vg, "26.3 (stub)", "26.3", out=lambda *_: None)
            self.assertFalse(os.path.exists(os.path.join(sysd, ".IAPhysicalMedia")))   # staging alone does not touch the marker
            step2gen.update(sysd, b2, vg, "26.3 (stub)", "26.3", out=lambda *_: None)
            self.assertTrue(os.path.exists(os.path.join(sysd, ".IAPhysicalMedia")))
            self.assertFalse(os.path.exists(os.path.join(sysd, "IAPhysicalMedia-disabled.plist")))


class AppFiles(unittest.TestCase):
    def test_launcher_runs_terminal_on_step2(self):
        p = os.path.join(ROOT, "tools", "obinstall", "step2", "Finish Installation.app", "Contents")
        sh = open(os.path.join(p, "MacOS", "launch.sh")).read()
        self.assertIn('exec /System/Applications/Utilities/Terminal.app/Contents/MacOS/Terminal "$res/step2.sh"', sh)
        self.assertNotIn("open -a", sh)
        info = plistlib.load(open(os.path.join(p, "Info.plist"), "rb"))
        self.assertEqual(info["CFBundleExecutable"], "launch.sh")
        self.assertEqual(info["CFBundleDisplayName"], "Finish Installation")


if __name__ == "__main__":
    unittest.main()
