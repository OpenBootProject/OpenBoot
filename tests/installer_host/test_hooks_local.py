# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""LS4-min: stage 1 from a bundle exported from the running group: firmware from the running Preboot, real PlatformSupport.plist."""
import os
import plistlib
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(HERE)), "tools", "obinstall", "src"))

from fakes import VG_MAC  # noqa: E402
import hooks as hk  # noqa: E402
import local_source as LS  # noqa: E402
import state  # noqa: E402
import test_hooks as TH  # noqa: E402
import test_stub as TS  # noqa: E402

NSIH = "ABCDEF0123456789"
REAL_PS = plistlib.dumps({"SupportedBoardIds": ["J716sAP", "J999AP"], "SupportedModelProperties": ["x"]})


class LocalFlow(TH.Flow):
    def setUp(self):
        super().setUp()
        vg = os.path.join(self.pre, VG_MAC)
        r = vg + "/restore"
        files = dict(TS.FILES, **{"BuildManifest.plist": plistlib.dumps(dict(TS.build_manifest(0x6050, 0x0C), ProductBuildVersion=TS.BUILD)),
                                    "SystemVersion.plist": plistlib.dumps(dict(TS.SYSVER, ProductBuildVersion=TS.BUILD)),
                                    "RestoreVersion.plist": plistlib.dumps({"RestoreLongVersion": "26.3.0.1"})})
        for rel, data in files.items():
            if rel.startswith("BaseSystem") or rel in ("rootfs.dmg", "cx.dmg", "usr/standalone/bootcaches.plist"):
                continue
            p = os.path.join(r, *rel.split("/"))
            if rel.startswith("Firmware/Centauri"):  # ftab and ticket live in boot/<nsih> on the real Mac
                p = os.path.join(vg, "boot", NSIH, "usr", "standalone", "firmware", "Centauri", rel.split("/")[-1])
            os.makedirs(os.path.dirname(p), exist_ok=True)
            with open(p, "wb") as f:
                f.write(data)
        with open(os.path.join(vg, "boot", "active"), "w") as f:
            f.write(NSIH)
        os.makedirs(os.path.join(self.pre, "staging"))
        rec = os.path.join(self.tmp.name, "recovery")
        os.makedirs(rec)
        with open(os.path.join(rec, "arm64eBaseSystem.dmg"), "wb") as f:
            f.write(b"base" * 50)
        bc = os.path.join(self.tmp.name, "bootcaches.plist")
        with open(bc, "wb") as f:
            f.write(plistlib.dumps(TS.BOOTCACHES))
        self.ps = os.path.join(self.tmp.name, "PlatformSupport.plist")
        with open(self.ps, "wb") as f:
            f.write(REAL_PS)
        self.exp = os.path.join(self.tmp.name, "exported")
        LS.export(VG_MAC, self.pre, rec, bc, self.exp, 0x6050, 0x0C, BOARD_NAME, TS.BUILD, nsih=NSIH)

    def stub_ps(self):
        sysvol = [v for v in self.mac.vols if v["roles"] == ["System"]][0]
        return open(os.path.join(self.mac.path(sysvol), "System/Library/CoreServices/PlatformSupport.plist"), "rb").read()

    def test_exported_bundle_stage_1_uses_running_firmware_and_real_platform_list(self):
        rc = self.go(["--bundle", self.exp], platform_support_path=self.ps)
        self.assertEqual(rc, 0, self.text())
        self.assertEqual(self.stub_ps(), REAL_PS)
        self.assertIn("source", open(os.path.join(self.exp, "stub-bundle.json")).read())
        self.assertTrue(state.load(self.state)["ready_for_handoff"])

    def test_missing_running_platform_file_refused_before_any_write(self):
        rc = self.go(["--bundle", self.exp], platform_support_path=os.path.join(self.tmp.name, "absent.plist"))
        self.assertNotEqual(rc, 0)
        self.assertEqual(len(self.mac.vols), 0)

    def test_platform_list_without_the_target_is_derived_from_the_manifest(self):
        with open(self.ps, "wb") as f:
            f.write(plistlib.dumps({"SupportedBoardIds": ["VMM-x86_64"]}))
        rc = self.go(["--bundle", self.exp], platform_support_path=self.ps)
        self.assertEqual(rc, 0, self.text())
        self.assertEqual(plistlib.loads(self.stub_ps())["SupportedBoardIds"], ["J999AP"])

    def test_unparsable_platform_file_refused(self):
        with open(self.ps, "wb") as f:
            f.write(b"junk")
        rc = self.go(["--bundle", self.exp], platform_support_path=self.ps)
        self.assertNotEqual(rc, 0)
        self.assertEqual(len(self.mac.vols), 0)

    def test_bundle_from_another_group_refused(self):
        import json
        p = os.path.join(self.exp, "stub-bundle.json")
        rec = json.load(open(p))
        rec["source"] = "local:11111111-2222-3333-4444-555555555555"
        json.dump(rec, open(p, "w"))
        rc = self.go(["--bundle", self.exp], platform_support_path=self.ps)
        self.assertNotEqual(rc, 0)
        self.assertIn("not the running one", self.text())

    def test_firmware_digest_not_allowed_still_refused(self):
        p = os.path.join(self.pre, VG_MAC, "restore", "Firmware", "Tboard_Multitouch.im4p")
        with open(p, "wb") as f:
            f.write(TS.F.im4p("mtfw", TS.F.mtfw_payload(("OTHER,1",))))
        rc = self.go(["--bundle", self.exp], platform_support_path=self.ps)
        self.assertNotEqual(rc, 0)


BOARD_NAME = TH.BOARD

if __name__ == "__main__":
    unittest.main()
