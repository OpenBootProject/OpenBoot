# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Task 4.5 host tests: pinned bundle selection and fetch, firmware allow list, stub tree. Synthetic data only."""
import hashlib
import io
import json
import os
import plistlib
import subprocess
import sys
import tempfile
import unittest
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tools", "obinstall", "src"))
sys.path.insert(0, HERE)

import mkfixtures as F  # noqa: E402
import restore_bundle as RB  # noqa: E402
import stub  # noqa: E402
import urlcache  # noqa: E402
from sysinfo import SysInfo  # noqa: E402

CHIP, BOARD = 0x9990, 0x77
URL = "https://example.invalid/synthetic.zip"
BUILD = "TESTBUILD1"
GROUP = "AAAAAAAA-1111-2222-3333-BBBBBBBBBBBB"


def sha(b):
    return hashlib.sha256(b).hexdigest()


def si(sfr="26.3", model="TestMac1,1"):
    return SysInfo(model, CHIP, BOARD, "27.0", sfr, "alice", True, False, "")


def build_manifest(chip=CHIP, board=BOARD):
    return {"BuildIdentities": [{
        "ApChipID": hex(chip), "ApBoardID": hex(board), "Info": {"Variant": "Customer Upgrade Install (IPSW)", "DeviceClass": "j999ap"},
        "Manifest": {"OS": {"Info": {"Path": "rootfs.dmg"}}, "Cryptex1,OS": {"Info": {"Path": "cx.dmg"}},
                     "BaseSystem": {"Info": {"Path": "BaseSystem/arm64eBaseSystem.dmg"}},
                     "iBoot": {"Info": {"Path": "Firmware/all_flash/iBoot.im4p"}}}}]}


TP = F.im4p("mtfw", F.mtfw_payload())
FTAB, TICKET = F.ftab(), F.im4m()
SYSVER = {"ProductName": "macOS", "ProductUserVisibleVersion": "26.3", "ProductVersion": "26.3", "ProductBuildVersion": "TB1"}
BOOTCACHES = {"bless2": {"RestoreBundlePath": "restore", "BootObjectsPath": "usr/standalone/firmware"}}
FILES = {
    "BuildManifest.plist": plistlib.dumps(build_manifest()),
    "SystemVersion.plist": plistlib.dumps(SYSVER),
    "RestoreVersion.plist": plistlib.dumps({"RestoreLongVersion": "26.3.0.1"}),
    "usr/standalone/bootcaches.plist": plistlib.dumps(BOOTCACHES),
    "rootfs.dmg": b"R" * 5000,
    "cx.dmg": b"C" * 100,
    "BaseSystem/arm64eBaseSystem.dmg": b"base system " * 300,
    "Firmware/all_flash/iBoot.im4p": b"iboot " * 50,
    "Firmware/Tboard_Multitouch.im4p": TP,
    "Firmware/Centauri/ftab.bin": FTAB,
    "Firmware/Centauri/centauri.tboardap.im4m": TICKET,
}
ALLOW = {BUILD: {"tp-src-sha256": [sha(TP)], "n1-src-sha256": [sha(FTAB + TICKET)]}}


def make_zip(files=FILES):
    b = io.BytesIO()
    with zipfile.ZipFile(b, "w") as z:
        for i, (n, d) in enumerate(sorted(files.items())):
            z.writestr(zipfile.ZipInfo(n), d, compress_type=zipfile.ZIP_DEFLATED if i % 2 else zipfile.ZIP_STORED)
    return b.getvalue()


class FakeTransport:
    def __init__(self, data, fail_after=None):
        self.data, self.calls, self.fail_after = data, [], fail_after

    def size(self, url):
        return len(self.data)

    def read(self, url, a, b):
        if self.fail_after is not None and len(self.calls) >= self.fail_after:
            raise urlcache.ZipError("network down")
        self.calls.append((a, b))
        return self.data[a:b + 1]


def devices(version="26.3"):
    return [{"model": "TestMac1,1", "board": "tboard",
             "stub_firmware": {"build": BUILD, "version": version, "url": URL}}]


class Select(unittest.TestCase):
    def test_select_pinned_build(self):
        b = RB.select(devices(), si(), build_manifest())
        self.assertEqual((b.build, b.version, b.url, b.board), (BUILD, "26.3", URL, "tboard"))
        self.assertTrue(RB.select(devices("26.3"), si("26.3.1")))

    def test_newer_than_sfr_refused(self):
        with self.assertRaises(RB.BundleError) as c:
            RB.select(devices("26.4"), si("26.3.1"))
        self.assertEqual(c.exception.reason, "stub-newer-than-sfr")
        with self.assertRaises(RB.BundleError) as c:
            RB.select(devices(), si(""))
        self.assertEqual(c.exception.reason, "sfr-unknown")

    def test_identity_missing_refused(self):
        with self.assertRaises(RB.BundleError) as c:
            RB.select(devices(), si(), build_manifest(chip=1))
        self.assertEqual(c.exception.reason, "identity-missing")
        with self.assertRaises(RB.BundleError) as c:
            RB.select(devices(), si(), build_manifest(board=1))
        self.assertEqual(c.exception.reason, "identity-missing")

    def test_not_personalisable_refused(self):
        with self.assertRaises(RB.BundleError) as c:
            RB.select(devices(), si(), build_manifest(), tss_check=lambda b: False)
        self.assertEqual(c.exception.reason, "not-personalisable")
        self.assertTrue(RB.select(devices(), si(), build_manifest(), tss_check=lambda b: True))

    def test_unknown_device_and_incomplete_manifest(self):
        with self.assertRaises(RB.BundleError) as c:
            RB.select(devices(), si(model="Other1,1"))
        self.assertEqual(c.exception.reason, "unsupported-device")
        d = devices()
        del d[0]["stub_firmware"]["url"]
        with self.assertRaises(RB.BundleError) as c:
            RB.select(d, si())
        self.assertEqual(c.exception.reason, "manifest-incomplete")


class Fetch(unittest.TestCase):
    def setUp(self):
        self.t = tempfile.TemporaryDirectory()
        self.addCleanup(self.t.cleanup)
        self.out = os.path.join(self.t.name, "bundle")
        self.zip = make_zip()
        self.build = RB.select(devices(), si(), build_manifest())

    def members(self):
        return RB.members_for(build_manifest(), self.build)

    def test_members_exclude_os_and_cryptex(self):
        req, opt = self.members()
        self.assertEqual(req, ["BuildManifest.plist", "SystemVersion.plist", "RestoreVersion.plist", "usr/standalone/bootcaches.plist",
                               "BaseSystem/arm64eBaseSystem.dmg", "Firmware/all_flash/iBoot.im4p"])
        self.assertIn("Firmware/Tboard_Multitouch.im4p", opt)

    def test_member_sha_recorded(self):
        req, opt = self.members()
        got = RB.fetch(self.build, self.out, req, FakeTransport(self.zip), ALLOW, opt)
        self.assertNotIn("rootfs.dmg", got)
        self.assertNotIn("cx.dmg", got)
        for n, d in got.items():
            self.assertEqual(d, sha(FILES[n]))
            self.assertEqual(open(os.path.join(self.out, *n.split("/")), "rb").read(), FILES[n])
        rec = json.load(open(os.path.join(self.out, "stub-bundle.json")))
        self.assertEqual(rec["members"], got)
        self.assertEqual(rec["build"], BUILD)

    def test_fw_from_bundle_allowlisted(self):
        req, opt = self.members()
        RB.fetch(self.build, self.out, req, FakeTransport(self.zip), ALLOW, opt)
        rec = json.load(open(os.path.join(self.out, "stub-bundle.json")))
        self.assertEqual(rec["firmware_src"], {"tp-src-sha256": sha(TP), "n1-src-sha256": sha(FTAB + TICKET)})
        # the extractor takes the same files, pinned to the same build
        o = os.path.join(self.t.name, "fw")
        am = os.path.join(self.t.name, "m.json")
        json.dump({"firmware_allow": ALLOW}, open(am, "w"))
        r = subprocess.run([sys.executable, "-I", os.path.join(ROOT, "tools", "obfwextract", "obfwextract.py"),
                            "--bundle", self.out, "--board", "tboard", "--out", o, "--allow", am,
                            "--macos-build", BUILD], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertTrue(os.path.isfile(os.path.join(o, "n1-ftab.bin")))

    def test_fw_not_allowlisted_refused(self):
        req, opt = self.members()
        for allow in (None, {}, {BUILD: {"tp-src-sha256": [sha(TP)], "n1-src-sha256": ["0" * 64]}},
                      {"OTHER": ALLOW[BUILD]}):
            with self.assertRaises(RB.BundleError) as c:
                RB.fetch(self.build, self.out, req, FakeTransport(self.zip), allow, opt)
            self.assertEqual(c.exception.reason, "fw-not-allowed")
            self.assertFalse(os.path.exists(os.path.join(self.out, "stub-bundle.json")))

    def test_range_fetch_resume(self):
        files = dict(FILES)
        files["big.bin"] = bytes(range(256)) * 1000
        z = make_zip(files)
        zf = urlcache.RemoteZip(URL, FakeTransport(z))
        dest = os.path.join(self.t.name, "big.bin")
        m = zf.members["big.bin"]
        start = zf._data_offset(m)
        with open(dest + ".part", "wb") as f:  # a previous run got 1000 bytes
            f.write(z[start:start + 1000])
        tr = FakeTransport(z)
        zf = urlcache.RemoteZip(URL, tr)
        tr.calls.clear()
        self.assertEqual(zf.fetch("big.bin", dest), sha(files["big.bin"]))
        data_calls = [c for c in tr.calls if c[0] >= start]
        self.assertEqual(data_calls[0][0], start + 1000)
        self.assertEqual(open(dest, "rb").read(), files["big.bin"])
        self.assertFalse(os.path.exists(dest + ".part"))

    def test_interrupted_fetch_keeps_part(self):
        tr = FakeTransport(self.zip)
        zf = urlcache.RemoteZip(URL, tr)
        tr.fail_after = len(tr.calls) + 1  # the local header read passes, the data read fails
        with self.assertRaises(urlcache.ZipError):
            zf.fetch("rootfs.dmg", os.path.join(self.t.name, "x"))
        self.assertFalse(os.path.exists(os.path.join(self.t.name, "x")))

    def test_corrupt_member_rejected_and_part_dropped(self):
        z = bytearray(self.zip)
        zf = urlcache.RemoteZip(URL, FakeTransport(bytes(z)))
        m = zf.members["rootfs.dmg"]
        z[zf._data_offset(m) + 10] ^= 0xFF
        zf = urlcache.RemoteZip(URL, FakeTransport(bytes(z)))
        d = os.path.join(self.t.name, "r")
        with self.assertRaises(urlcache.ZipError):
            zf.fetch("rootfs.dmg", d)
        self.assertFalse(os.path.exists(d + ".part"))
        self.assertFalse(os.path.exists(d))

    def test_unsafe_names_refused(self):
        zf = urlcache.RemoteZip(URL, FakeTransport(self.zip))
        for n in ("../x", "/etc/passwd", "a/../b", "a//b", ""):
            with self.assertRaises(urlcache.ZipError):
                zf.fetch(n, os.path.join(self.t.name, "z"))

    def test_http_refused(self):
        with self.assertRaises(urlcache.ZipError):
            urlcache.UrllibTransport().size("http://example.invalid/x.zip")


class FakeOps:
    def __init__(self, root, group=GROUP):
        self.root, self.group, self.calls, self.immut = root, group, [], []
        self.bootable = None

    def add_volume(self, container, name, role, group_with=None):
        self.calls.append((container, name, role, group_with))
        p = os.path.join(self.root, role)
        os.makedirs(p)
        return stub.Vol("diskXs%d" % len(self.calls), self.group if role == "S" else "", p)

    def set_bootable(self, path):
        self.bootable = path

    def immutable(self, path):
        self.immut.append(path)


def admin_plist(users=("alice", "bob")):
    return plistlib.dumps({u: {"UserName": u} for u in users})


class Stub(unittest.TestCase):
    def setUp(self):
        self.t = tempfile.TemporaryDirectory()
        self.addCleanup(self.t.cleanup)
        self.bundle = os.path.join(self.t.name, "bundle")
        b = RB.select(devices(), si(), build_manifest())
        req, opt = RB.members_for(build_manifest(), b)
        RB.fetch(b, self.bundle, req, FakeTransport(make_zip()), ALLOW, opt)
        self.vols = os.path.join(self.t.name, "vols")
        os.makedirs(self.vols)
        self.ops = FakeOps(self.vols)
        self.out = []

    def build(self, **kw):
        a = kw.pop("admin", stub.AdminInfo("alice", admin_plist()))
        return stub.build("disk9", self.bundle, a, self.ops, out=self.out.append,
                          icon=b"icns", finish_app={"Contents/Info.plist": b"x", "Contents/step2.sh": b"#!/bin/sh\n"},
                          board_ids=[BOARD], chip_id=CHIP, board_id=BOARD, **kw)

    def test_platform_support_from_the_manifest_is_not_empty(self):
        self.build()
        ps = plistlib.load(open(os.path.join(self.vols, "S", "System/Library/CoreServices/PlatformSupport.plist"), "rb"))
        self.assertEqual(ps["SupportedBoardIds"], [BOARD])  # explicit ids win
        self.setUp()
        stub.build("disk9", self.bundle, stub.AdminInfo("alice", admin_plist()), self.ops, out=self.out.append, chip_id=CHIP, board_id=BOARD)
        ps = plistlib.load(open(os.path.join(self.vols, "S", "System/Library/CoreServices/PlatformSupport.plist"), "rb"))
        self.assertEqual(ps["SupportedBoardIds"], ["J999AP"])  # derived from the BuildManifest DeviceClass

    def ps_bytes(self):
        return open(os.path.join(self.vols, "S", "System/Library/CoreServices/PlatformSupport.plist"), "rb").read()

    def test_platform_board_id_spelling(self):
        self.assertEqual(stub.platform_board_id("j716sap"), "J716sAP")
        self.assertEqual(stub.platform_board_id("j999ap"), "J999AP")
        self.assertEqual(stub.platform_board_id("J716sAP"), "J716sAP")
        self.assertEqual(stub.platform_board_id("odd"), "odd")  # not a <letter><digits...>ap class: unchanged

    def test_real_platform_support_with_the_target_is_written_verbatim(self):
        for ids in (["J999AP", "b"], ["j999ap"]):  # the match ignores case
            self.setUp()
            raw = plistlib.dumps({"SupportedBoardIds": ids, "SupportedModelProperties": ["m"]})
            stub.build("disk9", self.bundle, stub.AdminInfo("alice", admin_plist()), self.ops, out=self.out.append, chip_id=CHIP, board_id=BOARD,
                       platform_support=raw)
            self.assertEqual(self.ps_bytes(), raw)

    def test_real_platform_support_without_the_target_is_not_passed_through(self):
        # the running macOS 27.3 file lists only VMM-x86_64
        raw = plistlib.dumps({"SupportedBoardIds": ["VMM-x86_64"], "SupportedModelProperties": []})
        for r in (raw, plistlib.dumps({"SupportedBoardIds": []})):
            self.setUp()
            stub.build("disk9", self.bundle, stub.AdminInfo("alice", admin_plist()), self.ops, out=self.out.append, chip_id=CHIP, board_id=BOARD,
                       platform_support=r)
            self.assertEqual(plistlib.loads(self.ps_bytes())["SupportedBoardIds"], ["J999AP"])

    def test_unparsable_platform_support_refused_before_any_volume(self):
        for raw in (b"not a plist", plistlib.dumps([1])):
            with self.assertRaises(stub.StubError):
                self.build(platform_support=raw)
            self.assertEqual(self.ops.calls, [])

    def test_no_board_ids_anywhere_refused_before_any_volume(self):
        mf = build_manifest()
        for i in mf["BuildIdentities"]:
            del i["Info"]["DeviceClass"]
        with open(os.path.join(self.bundle, "BuildManifest.plist"), "wb") as f:
            f.write(plistlib.dumps(mf))
        with self.assertRaises(stub.StubError):
            stub.build("disk9", self.bundle, stub.AdminInfo("alice", admin_plist()), self.ops, out=self.out.append, chip_id=CHIP, board_id=BOARD)
        self.assertEqual(self.ops.calls, [])

    def test_stub_tree_layout(self):
        s = self.build()
        self.assertEqual([c[2] for c in self.ops.calls], ["D", "S", "B", "R"])
        self.assertEqual(self.ops.calls[1][3], "diskXs1")  # S grouped with D
        self.assertEqual(s.vgid, GROUP)
        S, B, R, D = (os.path.join(self.vols, r) for r in "SBRD")
        v = plistlib.load(open(os.path.join(S, "System/Library/CoreServices/SystemVersion.plist"), "rb"))
        self.assertEqual(v["ProductVersion"], "26.3")
        self.assertEqual(v["ProductUserVisibleVersion"], "26.3 (stub)")
        for rel in ("System/Library/CoreServices/PlatformSupport.plist", "usr/standalone/bootcaches.plist",
                    ".VolumeIcon.icns", ".IAPhysicalMedia", "Finish Installation.app/Contents/Info.plist"):
            self.assertTrue(os.path.isfile(os.path.join(S, rel)), rel)
        self.assertEqual(self.ops.bootable, S)
        self.assertTrue(os.path.isdir(os.path.join(D, "private/var/db/dslocal")))
        pre = os.path.join(B, GROUP)
        self.assertEqual(s.preboot_dir, pre)
        for rel in ("restore/BuildManifest.plist", "restore/Firmware/all_flash/iBoot.im4p", "stub-bundle.json"):
            self.assertTrue(os.path.isfile(os.path.join(pre, rel)), rel)
        info = os.path.join(pre, "var/db/AdminUserRecoveryInfo.plist")
        self.assertEqual(open(info, "rb").read(), admin_plist())
        self.assertEqual(self.ops.immut, [info])
        dmg = os.path.join(R, GROUP, "usr/standalone/firmware/arm64eBaseSystem.dmg")
        self.assertEqual(open(dmg, "rb").read(), FILES["BaseSystem/arm64eBaseSystem.dmg"])
        self.assertFalse(os.path.exists(os.path.join(pre, "BaseSystem")))

    def test_admin_users_listed(self):
        self.build()
        self.assertTrue(any("alice, bob" in l for l in self.out))

    def test_console_user_missing_refused_before_any_volume(self):
        with self.assertRaises(stub.StubError):
            self.build(admin=stub.AdminInfo("carol", admin_plist()))
        self.assertEqual(self.ops.calls, [])

    def test_filevault_user_missing_refused(self):
        with self.assertRaises(stub.StubError):
            self.build(admin=stub.AdminInfo("alice", admin_plist(), ("dave",)))
        self.assertEqual(self.ops.calls, [])

    def test_bad_admin_plist_refused(self):
        with self.assertRaises(stub.StubError):
            self.build(admin=stub.AdminInfo("alice", b"not a plist"))
        self.assertEqual(self.ops.calls, [])

    def test_never_on_legacy(self):
        with self.assertRaises(stub.StubError):
            self.build(legacy=True)
        self.assertEqual(self.ops.calls, [])

    def test_incomplete_bundle_refused_before_any_volume(self):
        os.unlink(os.path.join(self.bundle, "stub-bundle.json"))
        with self.assertRaises(stub.StubError):
            self.build()
        self.assertEqual(self.ops.calls, [])

    def test_no_group_id_refused(self):
        self.ops.group = ""
        with self.assertRaises(stub.StubError):
            self.build()

    def test_path_escape_refused(self):
        with self.assertRaises(urlcache.ZipError):
            stub._put(self.vols, "../evil", b"x")


if __name__ == "__main__":
    unittest.main()
