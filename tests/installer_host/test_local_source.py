# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Local-source stub input (LS1): refusals, member map, sizes, BaseSystem, export. A synthetic Preboot tree only."""
import contextlib
import hashlib
import io
import json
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

import local_source as LS  # noqa: E402
import restore_bundle as RB  # noqa: E402
import stub  # noqa: E402
import test_stub as TS  # noqa: E402

VG = "AAAAAAAA-1111-2222-3333-BBBBBBBBBBBB"
NSIH = "0123456789ABCDEF"
CHIP, BOARD = 0x9990, 0x77
BUILD = "TB1"


def manifest(extra_manifest=None, variants=("macOS Customer Software Update",)):
    mf = {"OS": {"Info": {"Path": "../Restore/os.dmg.aea"}},
          "BaseSystem": {"Info": {"Path": "../Restore/base.dmg.aea"}},
          "Cryptex1,OS": {"Info": {"Path": "cx.dmg"}},
          "Ap,SystemVolumeCanonicalMetadata": {"Info": {"Path": "meta.bin"}},
          "iBoot": {"Info": {"Path": "Firmware/all_flash/iBoot.im4p"}},
          "KernelCache": {"Info": {"Path": "kernelcache.release.t1"}},
          "Ap,RestoreDCP2": {"Info": {"Path": "Firmware/dcp/restore.im4p"}},
          "RestoreLogo": {"Info": {"Path": "Firmware/logo.im4p"}},
          "iBEC": {"Info": {"Path": "Firmware/ibec.im4p"}}}
    mf.update(extra_manifest or {})
    for k, v in mf.items():   # the digests the ticket must carry (the real manifest: Digest + Trusted on every trusted AP component)
        v["Digest"] = hashlib.sha384(k.encode()).digest()
        v["Trusted"] = True
    mf["Wireless1,Radio"] = {"Info": {}, "Digest": hashlib.sha384(b"radio").digest(), "Trusted": True}
    return {"ProductBuildVersion": BUILD, "BuildIdentities": [
        {"ApChipID": hex(CHIP), "ApBoardID": hex(BOARD), "Info": {"Variant": v, "DeviceClass": "j999ap"}, "Manifest": mf}
        for v in variants]}


def ticket_bytes(drop=None):
    """A fake global ticket: DER SEQUENCE + IM4M + the digest of every AP-side trusted component (not the Wireless1,* ones, as measured)."""
    body = b"IM4M"
    for k in sorted(manifest()["BuildIdentities"][0]["Manifest"]):
        if "," not in k and k != drop:
            body += hashlib.sha384(k.encode()).digest()
    return b"\x30\x82" + len(body).to_bytes(2, "big") + body


def write(root, rel, data):
    p = os.path.join(root, *rel.split("/"))
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "wb") as f:
        f.write(data)
    return p


class Tree:
    """Preboot root with one group `VG`, a Recovery root, and the running bootcaches."""

    def __init__(self, base):
        self.pre = os.path.join(base, "Preboot")
        self.vg = os.path.join(self.pre, VG)
        self.rec = os.path.join(base, "Recovery", VG, "usr", "standalone", "firmware")
        self.bootcaches = os.path.join(base, "bootcaches.plist")
        r = self.vg + "/restore"
        write(r, "BuildManifest.plist", plistlib.dumps(manifest()))
        write(r, "SystemVersion.plist", plistlib.dumps(TS.SYSVER | {"ProductBuildVersion": BUILD}))
        write(r, "RestoreVersion.plist", plistlib.dumps({"RestoreLongVersion": "26.3.1.2.3,0"}))
        write(r, "bootcaches.plist", b"restore-root-bootcaches")
        write(r, "Firmware/all_flash/iBoot.im4p", b"iboot")
        write(r, "kernelcache.release.t1", b"kc" * 100)
        write(r, "Firmware/%s_Multitouch.im4p" % "J999", b"tp")
        write(r, "Firmware/dcp/restore.im4p", b"x")
        write(r, "meta.bin", b"m")
        write(r, "apticket.j999ap.im4m", ticket_bytes())
        write(r, "cx.dmg", b"c")
        write(self.vg, "boot/active", NSIH.encode())
        write(self.vg, "boot/%s/usr/standalone/firmware/FUD/x.img4" % NSIH, b"f" * 50)
        write(self.vg, "boot/%s/kernelcache.custom.abc" % NSIH, b"k" * 77)
        write(self.rec, "arm64eBaseSystem.dmg", b"BASE" * 100)
        with open(self.bootcaches, "wb") as f:
            f.write(plistlib.dumps(TS.BOOTCACHES))
        os.makedirs(os.path.join(self.pre, "staging"))
        # the members the synthetic manifest names but the tree lacks are made missing on purpose by the tests

    def path(self, rel):
        return os.path.join(self.vg, "restore", *rel.split("/"))


class Base(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.t = Tree(self.tmp.name)

    def consistent(self, **kw):
        a = dict(running_build=BUILD, love="26.3.1.2.3,0", nsih=NSIH)
        a.update(kw)
        return LS.check_consistency(self.t.pre, VG, **a)

    def refuses(self, reason, fn, *a, **kw):
        with self.assertRaises(LS.LocalSourceError) as c:
            fn(*a, **kw)
        self.assertEqual(c.exception.reason, reason)


class Consistency(Base):
    def test_consistent_passes(self):
        self.assertEqual(self.consistent()["build"], BUILD)

    def test_running_build_mismatch(self):
        self.refuses("local-source-mismatch", self.consistent, running_build="OTHER")

    def test_manifest_build_mismatch(self):
        write(self.t.vg + "/restore", "BuildManifest.plist", plistlib.dumps(dict(manifest(), ProductBuildVersion="NEWER")))
        self.refuses("local-source-mismatch", self.consistent)

    def test_love_mismatch(self):
        self.refuses("local-source-mismatch", self.consistent, love="26.4.0.0.1,0")

    def test_love_dotted_part_compared_on_both_sides(self):
        # real Mac: the policy's love and RestoreLongVersion both read '26.3.35.5.18,0'; the old code split only love
        self.assertEqual(self.consistent(love="26.3.1.2.3,0")["long_version"], "26.3.1.2.3,0")
        write(self.t.vg + "/restore", "RestoreVersion.plist", plistlib.dumps({"RestoreLongVersion": "26.3.1.2.3"}))
        self.consistent(love="26.3.1.2.3,0")

    def test_staged_update_is_reported_not_refused(self):
        # staged != applied: the running build stays authoritative while the active restore/ is the running build
        write(self.t.pre, "staging/x/boot/NEW/f", b"y")
        write(self.t.vg, "restore-staged/BuildManifest.plist", plistlib.dumps({"ProductBuildVersion": "NEWER"}))
        r = self.consistent()
        self.assertEqual(r["build"], BUILD)
        self.assertEqual(r["staged_build"], "NEWER")
        self.assertIn("Preboot/staging", r["staged"])
        self.assertIn("Preboot/restore-staged", r["staged"])

    def test_applied_update_refused(self):
        # the active restore/ was replaced by the newer build: it no longer equals the running build
        write(self.t.pre, "staging/x/boot/NEW/f", b"y")
        write(self.t.vg + "/restore", "BuildManifest.plist", plistlib.dumps(dict(manifest(), ProductBuildVersion="NEWER")))
        write(self.t.vg + "/restore", "SystemVersion.plist", plistlib.dumps(TS.SYSVER | {"ProductBuildVersion": "NEWER"}))
        self.refuses("local-source-mismatch", self.consistent)

    def test_active_nsih_not_the_policy_one(self):
        self.refuses("local-source-mismatch", self.consistent, nsih="FFFF")

    def test_rapid_security_response_tolerated(self):
        # the running build carries a response suffix; the base build is the restore tree's
        r = self.consistent(running_build=BUILD + "a", version_extra="(a)")
        self.assertEqual(r["rsr_extra"], "(a)")

    def test_rsr_with_unrelated_build_still_refused(self):
        self.refuses("local-source-mismatch", self.consistent, running_build="ZZ9a", version_extra="(a)")

    def test_suffix_without_extra_refused(self):
        self.refuses("local-source-mismatch", self.consistent, running_build=BUILD + "a")


class Members(Base):
    def check(self):
        return LS.check_members(self.t.vg + "/restore", manifest(), CHIP, BOARD)

    def test_restore_only_members_are_listed_not_fatal(self):
        os.remove(self.t.path("Firmware/dcp/restore.im4p"))
        r = self.check()
        self.assertEqual(r["restore_only_missing"], ["Firmware/dcp/restore.im4p", "Firmware/ibec.im4p", "Firmware/logo.im4p"])
        self.assertIn("Firmware/all_flash/iBoot.im4p", r["present"])

    def test_skipped_keys_never_checked(self):
        # OS and BaseSystem live at ../Restore/...: skipped by key before any path rule
        r = self.check()
        self.assertFalse([p for p in r["present"] if p.startswith("..")])

    def test_missing_required_member_refused(self):
        os.remove(self.t.path("kernelcache.release.t1"))
        self.refuses("local-source-incomplete", self.check)

    def test_symlink_refused(self):
        os.remove(self.t.path("meta.bin"))
        os.symlink("/etc/hostname", self.t.path("meta.bin"))
        self.refuses("local-source-symlink", self.check)

    def test_stray_symlink_anywhere_refused(self):
        os.symlink("/etc", self.t.path("Firmware/stray"))
        self.refuses("local-source-symlink", self.check)

    def test_relative_symlinks_inside_the_tree_accepted(self):
        self.framework()
        self.assertIn("Firmware/all_flash/iBoot.im4p", self.check()["present"])

    def test_relative_escape_refused(self):
        os.symlink("../../outside", self.t.path("Firmware/up"))
        self.refuses("local-source-symlink", self.check)

    def test_chain_escaping_through_a_link_refused(self):
        os.symlink("a", self.t.path("b"))
        os.symlink("../../x", self.t.path("a"))
        self.refuses("local-source-symlink", self.check)

    def test_absolute_symlink_refused(self):
        os.symlink(self.t.path("meta.bin"), self.t.path("abs"))
        self.refuses("local-source-symlink", self.check)

    def framework(self):
        fw = "Bootability/BootabilityBrain.framework"
        write(self.t.vg + "/restore", fw + "/Versions/A/BootabilityBrain", b"bin")
        write(self.t.vg + "/restore", fw + "/Versions/A/Resources/Info.plist", b"i")
        os.symlink("A", self.t.path(fw + "/Versions/Current"))
        os.symlink("Versions/Current/Resources", self.t.path(fw + "/Resources"))
        os.symlink("Versions/Current/BootabilityBrain", self.t.path(fw + "/BootabilityBrain"))

    def test_path_escape_refused(self):
        m = manifest({"Evil": {"Info": {"Path": "../outside.bin"}}})
        self.refuses("local-source-incomplete", LS.check_members, self.t.vg + "/restore", m, CHIP, BOARD)

    def test_no_identity(self):
        self.refuses("local-source-incomplete", LS.check_members, self.t.vg + "/restore", manifest(), 1, 2)

    def test_ambiguous_identity_refused(self):
        m = manifest(variants=("macOS Customer Software Update", "macOS Customer Software Update"))
        self.refuses("local-source-ambiguous", LS.check_members, self.t.vg + "/restore", m, CHIP, BOARD)

    def test_variant_preference(self):
        m = manifest(variants=("Erase", "macOS Customer Software Update"))
        r = LS.check_members(self.t.vg + "/restore", m, CHIP, BOARD)
        self.assertEqual(r["variant"], "macOS Customer Software Update")


class BaseSystem(Base):
    def test_plain_dmg_found(self):
        p = LS.find_basesystem(self.t.rec)
        self.assertTrue(p.endswith("arm64eBaseSystem.dmg"))

    def test_aea_refused(self):
        write(self.t.rec, "arm64eBaseSystem.dmg", b"AEA1" + b"x" * 40)
        self.refuses("local-basesystem", LS.find_basesystem, self.t.rec)

    def test_absent_refused(self):
        os.remove(os.path.join(self.t.rec, "arm64eBaseSystem.dmg"))
        self.refuses("local-basesystem", LS.find_basesystem, self.t.rec)

    def test_other_name_single_dmg_ok_two_ambiguous(self):
        os.rename(os.path.join(self.t.rec, "arm64eBaseSystem.dmg"), os.path.join(self.t.rec, "other.dmg"))
        self.assertTrue(LS.find_basesystem(self.t.rec).endswith("other.dmg"))
        write(self.t.rec, "second.dmg", b"s")
        self.refuses("local-basesystem", LS.find_basesystem, self.t.rec)


class Mount(unittest.TestCase):
    def test_unmounted_also_on_error(self):
        calls = []

        def run(argv, **kw):
            calls.append(tuple(argv))
            out = plistlib.dumps({"MountPoint": "/Volumes/Recovery"}) if argv[:2] == ("diskutil", "info") else b""
            return SimpleNamespace(returncode=0, stdout=out)
        with self.assertRaises(RuntimeError):
            with LS.recovery_mounted(run, "disk3s3") as mnt:
                self.assertEqual(mnt, "/Volumes/Recovery")
                raise RuntimeError("boom")
        self.assertIn(("diskutil", "mount", "readOnly", "disk3s3"), calls)
        self.assertEqual(calls[-1], ("diskutil", "unmount", "disk3s3"))

    def test_mount_failure_refused_nothing_to_unmount(self):
        calls = []

        def run(argv, **kw):
            calls.append(tuple(argv))
            return SimpleNamespace(returncode=1, stdout=b"")
        with self.assertRaises(LS.LocalSourceError):
            with LS.recovery_mounted(run, "disk3s3"):
                pass
        self.assertFalse([c for c in calls if c[1] == "unmount"])

    def test_no_write_verbs(self):
        for bad in ("erase", "add", "delete", "resize", "partition"):
            self.assertNotIn(bad, " ".join(LS.READ_ONLY_VERBS))


class Sizes(Base):
    def test_four_parts_logical_and_allocated(self):
        s = LS.measure(self.t.vg, NSIH, LS.find_basesystem(self.t.rec), LS.recovery_root_of(self.t.rec))
        for k in ("restore", "boot", "recovery", "basesystem"):
            self.assertIn(k, s)
            self.assertGreaterEqual(s[k]["allocated"], 0)
        self.assertEqual(s["basesystem"]["logical"], 400)
        self.assertEqual(s["recovery"]["logical"], 400)
        self.assertEqual(s["boot"]["logical"], 50)  # kernelcache.custom.* excluded

    def test_budget_and_verdict(self):
        s = {k: {"logical": v, "allocated": v} for k, v in
             (("restore", 600), ("boot", 500), ("recovery", 1000), ("basesystem", 900))}
        b = LS.budget(s, objects=2 * 100)
        self.assertEqual(b, int((600 + 500 + 1000 + 200) * 1.10))
        self.assertEqual(LS.fit_verdict(b, usable=b + 1), "fits")
        self.assertEqual(LS.fit_verdict(b, usable=int(b * 0.97)), "tight")
        self.assertEqual(LS.fit_verdict(b, usable=int(b * 0.5)), "D-L5")


class Staging(Base):
    def stage(self):
        write(self.t.pre, "staging/%s/boot/NEW/f" % VG, b"s" * 1000)
        write(self.t.vg, "restore-staged/BuildManifest.plist", b"r" * 300)
        write(self.t.vg, "boot/NEWNSIH/x", b"n" * 200)
        write(self.t.rec, "arm64eBaseSystem.dmg.staged", b"z" * 5000)
        recvg = LS.os.path.join(LS.recovery_root_of(self.t.rec), VG)
        write(recvg, "boot/NEWNSIH/y", b"q" * 700)
        write(LS.recovery_root_of(self.t.rec), "staging/%s/z" % VG, b"w" * 40)

    def test_sizes_exclude_staged_and_report_it_separately(self):
        base = LS.measure(self.t.vg, NSIH, LS.find_basesystem(self.t.rec), LS.recovery_root_of(self.t.rec))
        self.stage()
        s = LS.measure(self.t.vg, NSIH, LS.find_basesystem(self.t.rec), LS.recovery_root_of(self.t.rec))
        for k in ("restore", "boot", "recovery", "basesystem"):
            self.assertEqual(s[k]["logical"], base[k]["logical"], k)
        self.assertEqual(LS.budget(s), LS.budget(base))
        st = s["staged"]
        self.assertEqual(st["Preboot/staging"]["logical"], 1000)
        self.assertEqual(st["Preboot/restore-staged"]["logical"], 300)
        self.assertEqual(st["Preboot/boot/NEWNSIH"]["logical"], 200)
        self.assertEqual(st["Recovery/arm64eBaseSystem.dmg.staged"]["logical"], 5000)
        self.assertEqual(st["Recovery/boot/NEWNSIH"]["logical"], 700)
        self.assertEqual(st["Recovery/staging"]["logical"], 40)

    def test_inventory_prints_staged_line(self):
        self.stage()
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = LS.main(["--inventory", "--vgid", VG, "--preboot", self.t.pre, "--recovery", self.t.rec, "--chip", hex(CHIP),
                          "--board-id", hex(BOARD), "--running-build", BUILD, "--nsih", NSIH])
        self.assertEqual(rc, 0)
        self.assertIn("staged (not in budget)", buf.getvalue())


class Export(Base):
    def export(self, **kw):
        self.out = os.path.join(self.tmp.name, "export")
        a = dict(vgid=VG, preboot=self.t.pre, recovery_dir=self.t.rec, bootcaches=self.t.bootcaches, out=self.out,
                 chip_id=CHIP, board_id=BOARD, board="j999", running_build=BUILD, love="26.3.1.2.3,0", nsih=NSIH)
        a.update(kw)
        return LS.export(**a)

    def test_export_is_a_bundle_the_stub_builder_accepts(self):
        rec = self.export()
        self.assertEqual(rec["source"], "local:" + VG)
        self.assertEqual(rec["build"], BUILD)
        self.assertEqual(stub.find_base_system(self.out), "BaseSystem/arm64eBaseSystem.dmg")
        self.assertEqual(rec["members"]["Firmware/all_flash/iBoot.im4p"], RB.sha256_file(os.path.join(self.out, "Firmware/all_flash/iBoot.im4p")))
        self.assertTrue(os.path.isfile(os.path.join(self.out, "usr/standalone/bootcaches.plist")))
        self.assertTrue(os.path.isfile(os.path.join(self.out, "BuildManifest.plist")))
        vols = os.path.join(self.tmp.name, "vols")
        os.makedirs(vols)
        s = stub.build("disk9", self.out, stub.AdminInfo("alice", TS.admin_plist()), TS.FakeOps(vols), out=lambda *_: None,
                       chip_id=CHIP, board_id=BOARD)
        self.assertEqual(s.vgid, TS.GROUP)
        ps = plistlib.load(open(os.path.join(vols, "S", "System/Library/CoreServices/PlatformSupport.plist"), "rb"))
        self.assertEqual(ps["SupportedBoardIds"], ["J999AP"])

    def test_export_keeps_symlinks_as_symlinks_and_stub_recreates_them(self):
        Members.framework(self)
        rec = self.export()
        fw = "Bootability/BootabilityBrain.framework"
        self.assertEqual(os.readlink(os.path.join(self.out, fw, "Resources")), "Versions/Current/Resources")
        self.assertEqual(os.readlink(os.path.join(self.out, fw, "Versions", "Current")), "A")
        self.assertEqual(rec["symlinks"][fw + "/Versions/Current"], "A")
        self.assertNotIn(fw + "/Resources", rec["members"])
        vols = os.path.join(self.tmp.name, "vols")
        os.makedirs(vols)
        stub.build("disk9", self.out, stub.AdminInfo("alice", TS.admin_plist()), TS.FakeOps(vols), out=lambda *_: None,
                   chip_id=CHIP, board_id=BOARD)
        rd = [os.path.join(r, d) for r, ds, _ in os.walk(os.path.join(vols, "B")) for d in ds if d == "BootabilityBrain.framework"][0]
        self.assertEqual(os.readlink(os.path.join(rd, "Resources")), "Versions/Current/Resources")
        self.assertTrue(os.path.isfile(os.path.join(rd, "Resources", "Info.plist")))

    def test_record_has_no_admin_data_and_no_boot_objects(self):
        write(self.t.vg, "var/db/AdminUserRecoveryInfo.plist", b"secret-user")
        self.export()
        names = []
        for r, _d, fs in os.walk(self.out):
            names += [os.path.join(r, f) for f in fs]
        self.assertFalse([n for n in names if "AdminUserRecoveryInfo" in n or "/boot/" in n])
        self.assertNotIn("secret-user", open(os.path.join(self.out, "stub-bundle.json")).read())

    def test_nothing_written_when_a_check_fails(self):
        os.remove(self.t.path("kernelcache.release.t1"))
        with self.assertRaises(LS.LocalSourceError):
            self.export()
        self.assertFalse(os.path.exists(self.out))

    def test_refuses_nonempty_output(self):
        os.makedirs(os.path.join(self.tmp.name, "export"))
        write(os.path.join(self.tmp.name, "export"), "x", b"1")
        self.refuses("local-source-output", self.export)

    def test_export_cli_main(self):
        out = os.path.join(self.tmp.name, "cli")
        with contextlib.redirect_stdout(io.StringIO()):
            rc = LS.main(["--export", out, "--vgid", VG, "--preboot", self.t.pre, "--recovery", self.t.rec,
                          "--bootcaches", self.t.bootcaches, "--chip", hex(CHIP), "--board-id", hex(BOARD), "--board", "j999",
                          "--running-build", BUILD, "--love", "26.3.1.2.3,0", "--nsih", NSIH])
        self.assertEqual(rc, 0)
        self.assertTrue(os.path.isfile(os.path.join(out, "stub-bundle.json")))

    def test_inventory_writes_nothing(self):
        before = sorted(os.listdir(self.tmp.name))
        with contextlib.redirect_stdout(io.StringIO()):
            rc = LS.main(["--inventory", "--vgid", VG, "--preboot", self.t.pre, "--recovery", self.t.rec,
                          "--chip", hex(CHIP), "--board-id", hex(BOARD), "--running-build", BUILD, "--love", "26.3.1.2.3,0",
                          "--nsih", NSIH])
        self.assertEqual(rc, 0)
        self.assertEqual(sorted(os.listdir(self.tmp.name)), before)


if __name__ == "__main__":
    unittest.main()
