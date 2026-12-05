# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""IC11 host tests: the pure logic of fillgen (the list, the baked ids, the refusals). The shell side is test_fill_sh.py."""
import hashlib
import os
import re
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import fillfake as F  # noqa: E402
import fillgen  # noqa: E402


class FillGen(unittest.TestCase):
    def setUp(self):
        self.e = F.FillEnv()
        self.addCleanup(self.e.td.cleanup)

    def kit(self, **over):
        return fillgen.kit_files(**self.e.kit_args(**over))

    def test_files_and_ids(self):
        f = self.kit()
        self.assertEqual(sorted(f), ["BuildManifest.plist", "fill.list", "fill.sh", "kit.md5", "ob1tr.sh", "stub-bundle.json"])
        kid = hashlib.md5(f["fill.list"]).hexdigest()
        self.assertIn("KIT_ID=%s\n" % kid, f["fill.sh"].decode())
        self.assertIn("STUB=%s\n" % F.STUB, f["fill.sh"].decode())
        self.assertNotRegex(f["fill.sh"].decode(), r"@OB_[A-Z0-9_]+@")
        for ln in f["kit.md5"].decode().splitlines():
            md5, name = ln.split("  ")
            self.assertEqual(md5, hashlib.md5(f[name]).hexdigest())
        self.assertNotIn("kit.md5", f["kit.md5"].decode())

    def test_list_is_sorted_files_before_links_and_excludes_the_ticket(self):
        rows = [r.split("\t") for r in self.kit()["fill.list"].decode().splitlines()]
        kinds = [r[0] for r in rows]
        self.assertEqual(kinds, sorted(kinds, key=lambda k: k == "l"))
        self.assertEqual(kinds[-1], "l")
        self.assertEqual([r[3] for r in rows if "apticket" in r[3]], ["apticket.j999ap.im4m"])
        self.assertFalse([r for r in rows if r[3] == "BuildManifest.plist"])
        self.assertIn(("m", "restore/BuildManifest.plist"), [(r[0], r[3]) for r in rows])
        for r in rows:
            self.assertEqual(len(r), 5)
        self.assertEqual(self.kit()["fill.list"], self.kit()["fill.list"])

    def test_no_apticket_member_and_no_source_manifest(self):
        for rel in ("apticket.j999ap.0123.im4m", "Firmware/apticket.x.1.im4m", "BuildManifest.plist", "stub-bundle.json", "apticket.J1.im4m", "sub/apticket.j1.im4m"):
            m = self.e.members() + [{"rel": rel, "size": 1, "md5": "0" * 32}]
            with self.assertRaises(fillgen.FillgenError, msg=rel):
                self.kit(members=m)

    def test_exactly_one_global_ticket(self):
        with self.assertRaises(fillgen.FillgenError):
            self.kit(members=[m for m in self.e.members() if "apticket" not in m["rel"]])
        with self.assertRaises(fillgen.FillgenError):
            self.kit(members=self.e.members() + [{"rel": "apticket.j1ap.im4m", "size": 1, "md5": "0" * 32}])

    def test_unsafe_names_refused(self):
        for rel in ("a\tb", "a\nb", "../x", "a/../b", "/abs", "a//b", "", "x.part", "a\\b", "a/./b"):
            with self.assertRaises(fillgen.FillgenError, msg=repr(rel)):
                self.kit(members=self.e.members() + [{"rel": rel, "size": 1, "md5": "0" * 32}])
        for tgt in ("/abs", "a\tb", "a\nb", ""):
            with self.assertRaises(fillgen.FillgenError, msg=repr(tgt)):
                self.kit(links={"Fw/Res": tgt})
        with self.assertRaises(fillgen.FillgenError):
            self.kit(links={"../x": "y"})

    def test_bad_values_refused(self):
        bad = [dict(stub_vgid="nope"), dict(src_vgid=F.STUB), dict(legacy_vgid=F.MAC), dict(pb_uuid=F.RV_U), dict(s_uuid="x"),
               dict(name_s="a;b"), dict(name_d="$(x)"), dict(build="a'b"), dict(rbp="../x"), dict(rbp="/restore"), dict(rbp="re store"),
               dict(bm_md5="XYZ"), dict(legacy_kc_md5="0"), dict(legacy_kc_rel="a b"), dict(legacy_kc_rel="../x"), dict(reduced_manifest=b""),
               dict(members=[{"rel": "a", "size": -1, "md5": "0" * 32}]), dict(members=[{"rel": "a", "size": 1, "md5": "G" * 32}])]
        for over in bad:
            with self.assertRaises(fillgen.FillgenError, msg=str(over)):
                self.kit(**over)

    def test_duplicate_destination_refused(self):
        m = self.e.members()
        with self.assertRaises(fillgen.FillgenError):
            self.kit(members=m + [dict(m[0])])
        with self.assertRaises(fillgen.FillgenError):
            self.kit(links={"SystemVersion.plist": "x"})

    def test_test_knobs_baked_only_with_test(self):
        self.assertIn("OB_TESTMODE=1\n", self.kit(test=True)["fill.sh"].decode())
        self.assertIn("OB_TESTMODE=0\n", self.kit(test=False)["fill.sh"].decode())

    def test_uuids_are_upper_cased(self):
        f = self.kit(stub_vgid=F.STUB.lower())
        self.assertIn("STUB=%s\n" % F.STUB, f["fill.sh"].decode())

    def test_baked_values_cannot_inject_shell(self):
        text = self.kit()["fill.sh"].decode()
        for ln in text.splitlines():
            if re.match(r"^(STUB|MAC|LEG|PB_UUID|RV_UUID|S_UUID|D_UUID|BM_MD5|LEGKC|LEGKCMD5|KIT_ID|RBP)=", ln):
                self.assertRegex(ln, r"^[A-Z_0-9]+=[A-Za-z0-9._/-]+$")


if __name__ == "__main__":
    unittest.main()
