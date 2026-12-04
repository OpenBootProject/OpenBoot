# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import hashlib
import json
import os
import struct
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
TOOL = os.path.join(ROOT, "tools", "obfwextract")
sys.path.insert(0, HERE)
sys.path.insert(0, TOOL)

import img4  # noqa: E402
import mkfixtures as F  # noqa: E402
import mtfw  # noqa: E402
import n1ftab  # noqa: E402

sys.path.insert(0, os.path.join(ROOT, "tools", "ui"))
sys.path.insert(0, os.path.join(ROOT, "tools"))


def sha(b):
    return hashlib.sha256(b).hexdigest()


class Unit(unittest.TestCase):
    def test_im4p_roundtrip_and_refusals(self):
        t, v, p = img4.parse_im4p(F.im4p("mtfw", b"hello"))
        self.assertEqual((t, p), ("mtfw", b"hello"))
        with self.assertRaises(img4.Img4Error):
            img4.parse_im4p(F.im4p("mtfw", b"bvx2....."))
        with self.assertRaises(img4.Img4Error):
            img4.parse_im4p(F.im4p("mtfw", b"x")[:-1])
        with self.assertRaises(img4.Img4Error):
            img4.parse_im4p(F.im4p("mtfw", b"x") + b"\0")
        with self.assertRaises(img4.Img4Error):
            img4.parse_im4p(F.im4m())

    def test_blob_structure(self):
        import ui_mtp_mtfw as M
        blob = mtfw.payload_to_blob(F.mtfw_payload())
        self.assertEqual(mtfw.check_blob(blob), 3)
        # encoder agrees with the generator used for the embedded build
        import gen_mtfw_blob as G
        self.assertEqual(blob, G.build_cbor_firmware(M.parse_mtfw(F.mtfw_payload())))

    def test_two_personalities_refused(self):
        with self.assertRaises(mtfw.MtfwError):
            mtfw.payload_to_blob(F.mtfw_payload(("C1FD2,3", "C1FD9,9")))

    def test_check_blob_bad(self):
        for bad in (b"", b"\xa0", b"\x80", b"\x9f"):
            with self.assertRaises(mtfw.MtfwError):
                mtfw.check_blob(bad)

    def test_ftab_manifest_words(self):
        f, m = F.ftab(), F.im4m()
        out = n1ftab.add_manifest(f, m)
        w = struct.unpack_from("<8I", out, 0)
        self.assertEqual((w[4], w[5]), (len(f), len(m)))
        self.assertEqual(len(out), len(f) + len(m))
        self.assertEqual(out[24:len(f)], f[24:])
        self.assertEqual(out[:16], f[:16])
        self.assertEqual(out[len(f):], m)

    def test_ftab_refusals(self):
        bad = bytearray(F.ftab()); bad[0x20] = 0
        with self.assertRaises(n1ftab.FtabError):
            n1ftab.add_manifest(bytes(bad), F.im4m())
        with self.assertRaises(n1ftab.FtabError):
            n1ftab.add_manifest(F.ftab(entries=100000), F.im4m())
        with self.assertRaises(n1ftab.FtabError):
            n1ftab.add_manifest(F.ftab(), b"not an im4m")
        done = n1ftab.add_manifest(F.ftab(), F.im4m())
        with self.assertRaises(n1ftab.FtabError):
            n1ftab.add_manifest(done, F.im4m())


class Cli(unittest.TestCase):
    def setUp(self):
        self.d = tempfile.TemporaryDirectory()
        self.addCleanup(self.d.cleanup)
        self.src = os.path.join(self.d.name, "src")
        os.makedirs(os.path.join(self.src, "Centauri"))
        self.out = os.path.join(self.d.name, "out")
        self.put("J716s_Multitouch.im4p", F.im4p("mtfw", F.mtfw_payload()))
        self.ftab, self.tick = F.ftab(), F.im4m()
        self.put("Centauri/ftab.bin", self.ftab)
        self.put("Centauri/centauri.j716sap.im4m", self.tick)

    def put(self, rel, data):
        with open(os.path.join(self.src, rel), "wb") as f:
            f.write(data)

    def run_cli(self, *extra):
        r = subprocess.run([sys.executable, "-I", os.path.join(TOOL, "obfwextract.py"), "--dir", self.src,
                            "--board", "j716s", "--out", self.out, *extra], capture_output=True, text=True)
        return r

    def allow_file(self, tp=(), n1=(), build="TESTBUILD"):
        p = os.path.join(self.d.name, "manifest.json")
        json.dump({"firmware_allow": {build: {"tp-src-sha256": list(tp), "n1-src-sha256": list(n1)}}}, open(p, "w"))
        return p

    def src_digests(self):
        tp = sha(open(os.path.join(self.src, "J716s_Multitouch.im4p"), "rb").read())
        return tp, sha(self.ftab + self.tick)

    def test_extract_all(self):
        r = self.run_cli()
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("tp ok", r.stdout)
        self.assertIn("n1 ok", r.stdout)
        n1 = open(os.path.join(self.out, "n1-ftab.bin"), "rb").read()
        self.assertEqual(n1, n1ftab.add_manifest(self.ftab, self.tick))
        man = open(os.path.join(self.out, "fw.manifest")).read().splitlines()
        self.assertEqual(man[0], "V 1")
        self.assertEqual(man[1], "D j716s")
        f = [x.split() for x in man if x.startswith("F ")]
        self.assertEqual({x[1] for x in f}, {"tp-mtfw.bin", "n1-ftab.bin"})
        for x in f:
            blob = open(os.path.join(self.out, x[1]), "rb").read()
            self.assertEqual((int(x[2]), x[3]), (len(blob), sha(blob)))
            self.assertEqual(oct(os.stat(os.path.join(self.out, x[1])).st_mode & 0o777), "0o600")

    def test_wrong_tag(self):
        self.put("J716s_Multitouch.im4p", F.im4p("xxxx", F.mtfw_payload()))
        r = self.run_cli("--only", "tp")
        self.assertEqual(r.returncode, 2)
        self.assertIn("tp refused", r.stdout)
        self.assertFalse(os.path.exists(os.path.join(self.out, "tp-mtfw.bin")))

    def test_two_keys(self):
        self.put("J716s_Multitouch.im4p", F.im4p("mtfw", F.mtfw_payload(("C1FD1,1", "C1FD2,2"))))
        r = self.run_cli("--only", "tp")
        self.assertEqual(r.returncode, 2)
        self.assertIn("tp refused", r.stdout)

    def test_bad_ftab(self):
        bad = bytearray(self.ftab); bad[0x21] = 0
        self.put("Centauri/ftab.bin", bytes(bad))
        r = self.run_cli("--only", "n1")
        self.assertEqual(r.returncode, 2)
        self.assertIn("n1 refused", r.stdout)

    def test_not_found(self):
        os.remove(os.path.join(self.src, "Centauri", "ftab.bin"))
        r = self.run_cli("--only", "n1")
        self.assertEqual(r.returncode, 1)
        self.assertIn("n1 not-found", r.stdout)

    def test_allow_list(self):
        tp, n1 = self.src_digests()
        ok = self.allow_file([tp], [n1])
        r = self.run_cli("--allow", ok, "--macos-build", "TESTBUILD")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        # unlisted n1 digest refused, tp still extracted
        r = self.run_cli("--allow", self.allow_file([tp], ["0" * 64]), "--macos-build", "TESTBUILD")
        self.assertEqual(r.returncode, 2)
        self.assertIn("n1 refused not-allowed", r.stdout)
        # unknown build refused
        r = self.run_cli("--allow", ok, "--macos-build", "OTHER")
        self.assertEqual(r.returncode, 2)
        # interactive accept records U lines
        r = self.run_cli("--allow", self.allow_file([], []), "--macos-build", "TESTBUILD", "--accept-unlisted")
        self.assertEqual(r.returncode, 0, r.stdout)
        man = open(os.path.join(self.out, "fw.manifest")).read()
        self.assertEqual(man.count("\nU "), 2)

    def test_allow_needs_build(self):
        r = self.run_cli("--allow", self.allow_file())
        self.assertEqual(r.returncode, 2)


class Pinned(Cli):
    """--bundle and --preboot take firmware only on an allow-list hit."""

    def setUp(self):
        super().setUp()
        self.b = os.path.join(self.d.name, "bundle")
        os.makedirs(os.path.join(self.b, "Firmware", "Centauri"))
        for rel, data in (("J716s_Multitouch.im4p", F.im4p("mtfw", F.mtfw_payload())),
                          ("Centauri/ftab.bin", self.ftab), ("Centauri/centauri.j716sap.im4m", self.tick)):
            with open(os.path.join(self.b, "Firmware", rel), "wb") as f:
                f.write(data)

    def run_src(self, flag, *extra):
        return subprocess.run([sys.executable, "-I", os.path.join(TOOL, "obfwextract.py"), flag, self.b,
                               "--board", "j716s", "--out", self.out, *extra], capture_output=True, text=True)

    def test_bundle_allow_hit(self):
        tp, n1 = self.src_digests()
        r = self.run_src("--bundle", "--allow", self.allow_file([tp], [n1]), "--macos-build", "TESTBUILD")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertTrue(os.path.isfile(os.path.join(self.out, "n1-ftab.bin")))

    def test_bundle_needs_allow_list(self):
        r = self.run_src("--bundle")
        self.assertEqual(r.returncode, 2)
        self.assertFalse(os.path.exists(os.path.join(self.out, "tp-mtfw.bin")))

    NSIH = "AB" * 48  # a synthetic 96-hex-digit manifest-hash directory name

    def make_preboot(self, nsih=None, decoy=True):
        """The Preboot group directory as measured on macOS 27.3: IM4P in restore/Firmware, ftab.bin + ticket under boot/<nsih>/..."""
        nsih = nsih or self.NSIH
        rf = os.path.join(self.b, "restore", "Firmware")
        os.makedirs(rf, exist_ok=True)
        os.rename(os.path.join(self.b, "Firmware", "J716s_Multitouch.im4p"), os.path.join(rf, "J716s_Multitouch.im4p"))
        cd = os.path.join(self.b, "boot", nsih, "usr", "standalone", "firmware", "Centauri")
        os.makedirs(cd)
        os.rename(os.path.join(self.b, "Firmware", "Centauri", "ftab.bin"), os.path.join(cd, "ftab.bin"))
        if decoy:  # restore/centauri has tickets only, never ftab.bin
            os.makedirs(os.path.join(self.b, "restore", "centauri"))
            with open(os.path.join(self.b, "restore", "centauri", "centauri.j716sap.im4m"), "wb") as f:
                f.write(self.tick)
        os.rename(os.path.join(self.b, "Firmware", "Centauri", "centauri.j716sap.im4m"), os.path.join(cd, "centauri.j716sap.im4m"))
        return cd

    def test_preboot_locate_real_layout(self):
        import obfwextract
        cd = self.make_preboot()
        tp, ftab, tick = obfwextract.locate(self.b, "preboot", "j716s")
        self.assertEqual(tp, os.path.join(self.b, "restore", "Firmware", "J716s_Multitouch.im4p"))
        self.assertEqual((ftab, tick), (os.path.join(cd, "ftab.bin"), os.path.join(cd, "centauri.j716sap.im4m")))

    def test_preboot_active_nsih_wins_and_missing_boot_is_none(self):
        import obfwextract
        self.make_preboot()
        other = os.path.join(self.b, "boot", "00" * 48, "usr", "standalone", "firmware", "Centauri")
        os.makedirs(other)
        for n in ("ftab.bin", "centauri.j716sap.im4m"):
            with open(os.path.join(other, n), "wb") as f:
                f.write(b"other")
        _, ftab, _ = obfwextract.locate(self.b, "preboot", "j716s")
        self.assertIn("00" * 48, ftab)  # name order without a boot/active file
        with open(os.path.join(self.b, "boot", "active"), "w") as f:
            f.write(self.NSIH.lower() + "\n")
        _, ftab, _ = obfwextract.locate(self.b, "preboot", "j716s")
        self.assertIn(self.NSIH, ftab)
        import shutil
        shutil.rmtree(os.path.join(self.b, "boot"))
        _, ftab, tick = obfwextract.locate(self.b, "preboot", "j716s")
        self.assertEqual((ftab, tick), (None, None))

    def test_preboot_old_assumed_layout_is_not_found(self):
        import obfwextract
        os.makedirs(os.path.join(self.b, "restore"))
        os.rename(os.path.join(self.b, "Firmware"), os.path.join(self.b, "restore", "Firmware"))  # ftab under restore/Firmware/Centauri
        tp, ftab, tick = obfwextract.locate(self.b, "preboot", "j716s")
        self.assertIsNotNone(tp)
        self.assertEqual((ftab, tick), (None, None))

    def test_fw_fallback_only_on_allow_hit(self):
        self.make_preboot()
        r = self.run_src("--preboot")
        self.assertEqual(r.returncode, 2)
        miss = self.allow_file([], [])
        r = self.run_src("--preboot", "--allow", miss, "--macos-build", "TESTBUILD", "--accept-unlisted")
        self.assertEqual(r.returncode, 2, r.stdout)
        self.assertIn("refused not-allowed", r.stdout)
        tp, n1 = self.src_digests()
        r = self.run_src("--preboot", "--allow", self.allow_file([tp], [n1]), "--macos-build", "TESTBUILD")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)


GOLD_TP = "./scratch/macos-m5-dump/restore/Firmware/J716s_Multitouch.im4p"
GOLD_FTAB = "./scratch/kb-raw/centauri-boot-blob/ftab-j716s-with-manifest.bin"
GOLD_DIR = "./scratch/macos-m5-dump/boot-firmware/firmware/Centauri"


class Golden(unittest.TestCase):
    @unittest.skipUnless(os.path.exists(GOLD_TP), "no real dump")
    def test_golden_dump(self):
        want = None
        for ln in open(os.path.join(ROOT, "tests", "dbg_host", "check_mtfw.sh")):
            if ln.startswith("sha="):
                want = ln.strip().split("=", 1)[1]
        self.assertTrue(want)
        blob, _ = __import__("obfwextract").extract_tp(GOLD_TP)
        self.assertEqual((len(blob), sha(blob)), (81388, want))

    @unittest.skipUnless(os.path.exists(GOLD_FTAB) and os.path.isdir(GOLD_DIR), "no real dump")
    def test_golden_ftab(self):
        blob, _ = __import__("obfwextract").extract_n1(os.path.join(GOLD_DIR, "ftab.bin"),
                                                       os.path.join(GOLD_DIR, "centauri.j716sap.im4m"))
        self.assertEqual(blob, open(GOLD_FTAB, "rb").read())


if __name__ == "__main__":
    unittest.main()
