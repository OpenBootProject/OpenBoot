# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""`install --adopt --rollback-object`: an older slot-capable object is zeroed, rebound (slot version 1, the stub's VGID, the main
object's new install id) and staged as the step-2 rollback. Pre-slot objects and objects outside the manifest list are refused.
Synthetic data only."""
import hashlib
import json
import os
import re
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from fakes import gptfake as F  # noqa: E402
import accept  # noqa: E402
import hooks as hk  # noqa: E402
import obslot  # noqa: E402
import seal  # noqa: E402
import state  # noqa: E402
import step2gen  # noqa: E402
import test_hooks_adopt as TA  # noqa: E402
import test_stage1_main as T1  # noqa: E402

OB = hk._obpack()
OLD_RB_ID = b"\x55" * 16


def rollback_object(slot_raw=None, flags_slot=True):
    """A layout-3 KC-sized object with a well-formed package, and (like an installed one) a filled v1 slot."""
    hdr = OB.build_hdr(0, 0, "synthetic-rb", "", OB.KC_OBJECT_SIZE)
    region = (slot_raw or TA.source_slot(install_id=OLD_RB_ID)).ljust(OB.SLOT_SIZE, b"\0")
    pkg = hdr + region + bytes(OB.FD_SIZE)
    return bytes(OB.KC_PAYLOAD_OFF) + pkg + bytes(OB.KC_OBJECT_SIZE - OB.KC_PAYLOAD_OFF - len(pkg))


def zeroed(raw):
    off = accept.OBJECT_SLOT_OFF
    return raw[:off] + bytes(obslot.REGION_SIZE) + raw[off + obslot.REGION_SIZE:]


class Rollback(TA.AdoptFlow):
    def setUp(self):
        super().setUp()
        self.rb_raw = rollback_object()
        self.rb_path = os.path.join(self.tmp.name, "rollback.bin")
        with open(self.rb_path, "wb") as f:
            f.write(self.rb_raw)
        self.set_manifest([{"md5": hashlib.md5(zeroed(self.rb_raw)).hexdigest(), "slot_versions": [1]}])

    def set_manifest(self, entries):
        mp = os.path.join(self.rel, "manifest.json")
        man = json.load(open(mp))
        if entries is None:
            man.pop("rollback_objects", None)
        else:
            man["rollback_objects"] = entries
        json.dump(man, open(mp, "w"))

    def go_rb(self, extra=(), **ctx):
        return self.go_adopt(["--rollback-object", self.rb_path] + list(extra), **ctx)

    def sysdir(self):
        vol = [v for v in self.mac.vols if v["roles"] == ["System"]][0]
        return self.mac.path(vol)

    def test_rollback_is_a_v1_slot_bound_to_the_stub_with_the_shared_id(self):
        self.assertEqual(self.go_rb(), 0, self.text())
        inst = state.load(self.state)["install"]
        d = os.path.join(self.sysdir(), "OpenBoot")
        main_slot = accept.read_slot(os.path.join(d, step2gen.OBJ))
        rbp = os.path.join(d, "rollback", step2gen.OBJ)
        rb = accept.read_slot(rbp)
        self.assertEqual(rb["version"], 1)
        self.assertEqual(accept._guid(rb["vgid"]).upper(), inst["vgid"].upper())
        self.assertEqual(rb["install_id"], main_slot["install_id"])
        self.assertEqual(rb["install_id"].hex(), inst["install_id"])
        self.assertNotEqual(rb["install_id"], OLD_RB_ID)
        self.assertEqual((rb["area_first"], rb["area_last"]), F.AREA)
        self.assertEqual(rb["n1_size"], 0)
        # only the slot region differs from the manifest's object; the package verifies
        raw = open(rbp, "rb").read()
        off = accept.OBJECT_SLOT_OFF
        self.assertEqual(zeroed(raw), zeroed(self.rb_raw))
        at = step2gen.PKG_OFF
        OB.check_package(raw[at:at + OB.PKG_SIZE], None, OB.KC_OBJECT_SIZE)
        self.assertNotEqual(raw[off:off + 8], bytes(8))
        self.assertIn("rollback: rebound object sealed (slot v1", self.text())

    def test_step2_offers_the_rollback(self):
        self.assertEqual(self.go_rb(), 0, self.text())
        res = os.path.join(self.sysdir(), "Finish Installation.app", "Contents", "Resources")
        rbp = os.path.join(self.sysdir(), "OpenBoot", "rollback", step2gen.OBJ)
        rmd5 = hashlib.md5(open(rbp, "rb").read()).hexdigest()
        s2 = open(os.path.join(res, "step2.sh")).read()
        self.assertIn(rmd5, s2)
        self.assertIn("POLICY='-n -k'", s2)
        self.assertIn(rmd5, open(os.path.join(res, "ob-common.sh")).read())
        self.assertRegex(s2, r"have_rb=1|HAVE_RB=1|RB_MD5=['\"]?%s" % rmd5)

    def test_copies_include_the_rollback_slot(self):
        self.assertEqual(self.go_rb(), 0, self.text())
        inst = state.load(self.state)["install"]
        p = os.path.join(self.copies, "sealed-slot-%s-rollback.bin" % inst["install_id"][:8])
        self.assertEqual(obslot.parse(open(p, "rb").read())["version"], 1)

    def test_without_the_flag_there_is_no_rollback(self):
        self.assertEqual(self.go_adopt(), 0, self.text())
        self.assertFalse(os.path.exists(os.path.join(self.sysdir(), "OpenBoot", "rollback")))

    def test_pre_slot_object_refused_before_any_write(self):
        before = F.gpt()
        for bad in (bytes(step2gen.KC_SIZE),                       # no package at all
                    b"\0" * 1000,                                  # wrong size
                    self.rb_raw[:step2gen.PKG_OFF + 8] + (1).to_bytes(4, "little") + self.rb_raw[step2gen.PKG_OFF + 12:]):  # v1 package header
            with open(self.rb_path, "wb") as f:
                f.write(bad)
            self.out.clear()
            self.assertEqual(self.go_rb(), 2, self.text())
            self.assertIn("rollback object", self.text())
            self.assertEqual([e.raw for e in self.disk.g.entries], [e.raw for e in before.entries])

    def test_object_not_in_the_manifest_refused(self):
        for m in (None, [], [{"md5": "0" * 32, "slot_versions": [1]}]):
            self.set_manifest(m)
            self.out.clear()
            self.assertEqual(self.go_rb(), 2, self.text())
            self.assertIn("rollback_objects", self.text())

    def test_manifest_entry_needs_valid_slot_versions(self):
        md5 = hashlib.md5(zeroed(self.rb_raw)).hexdigest()
        for sv in (None, [], [3], ["1"]):
            self.set_manifest([{"md5": md5, "slot_versions": sv}])
            self.out.clear()
            self.assertEqual(self.go_rb(), 2, self.text())
            self.assertIn("slot_versions", self.text())

    def test_slot_version_outside_the_manifest_entry_refused(self):
        prep = SimpleP(zeroed(self.rb_raw), {"md5": "x", "slot_versions": [1]}, self)
        real = seal.build_adopt

        def v2(*a, **k):
            f = real(*a, **dict(k, max_version=2))
            return f
        seal.build_adopt = v2
        self.addCleanup(setattr, seal, "build_adopt", real)
        with self.assertRaises(hk.HookError) as c:
            hk.seal_rollback(prep, F.gpt(), bytes(range(1, 17)), bytes(range(2, 18)), "k", "line")
        self.assertIn("allows [1]", str(c.exception))

    def test_a_v2_source_is_still_sealed_as_v1_for_the_rollback(self):
        self.plant(TA.source_slot(version=2))
        self.assertEqual(self.go_rb(), 0, self.text())
        rb = accept.read_slot(os.path.join(self.sysdir(), "OpenBoot", "rollback", step2gen.OBJ))
        self.assertEqual(rb["version"], 1)

    def test_rollback_flag_without_adopt_refused(self):
        run = self.make_runner()
        args = ["--rollback-object", self.rb_path, "--device", os.path.join(T1.ROOT, "devices", "t6050", "j716s.toml"),
                "--state", self.state, "--local", self.rel]
        rc = TA.obmain.main(["install"] + args, run=run, ask=lambda p: "", out=self.out.append, env={}, ctx_args={})
        self.assertEqual(rc, 2)
        self.assertIn("--rollback-object belongs to `install --adopt`", self.text())

    def test_resume_keeps_the_rollback(self):
        self.assertEqual(self.go_rb(), 0, self.text())
        self.out.clear()
        self.assertEqual(self.go_rb(), 0, self.text())
        self.assertIn("resuming: the slot is already sealed", self.text())
        self.assertTrue(os.path.isfile(os.path.join(self.sysdir(), "OpenBoot", "rollback", step2gen.OBJ)))


class SimpleP:
    def __init__(self, zeroed_obj, entry, flow):
        self.rollback = (zeroed_obj, entry)
        self.adopt_slot = obslot.parse(flow.slot_raw)


if __name__ == "__main__":
    unittest.main()
