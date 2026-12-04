# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import hashlib
import os
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(HERE)), "tools", "obinstall", "src"))

import fwrefresh  # noqa: E402

CUR = b"synthetic current firmware"
OLD = b"synthetic rollback firmware"
H = lambda b: hashlib.sha256(b).hexdigest()  # noqa: E731


def put(d, name, data):
    with open(os.path.join(d, name), "wb") as f:
        f.write(data)


class T(unittest.TestCase):
    def setUp(self):
        self.t = tempfile.TemporaryDirectory()
        self.fw = os.path.join(self.t.name, "esp", "fw")
        self.rep = os.path.join(self.t.name, "repair")
        os.makedirs(self.rep)
        self.slot = os.path.join(self.t.name, "slot.bin")
        put(self.t.name, "slot.bin", b"slot bytes")

    def tearDown(self):
        self.t.cleanup()

    def names(self):
        return sorted(os.listdir(self.fw))

    def test_repair_from_copy(self):
        os.makedirs(self.fw)
        put(self.fw, fwrefresh.name_for(H(CUR)), b"damaged")
        put(self.rep, fwrefresh.name_for(H(CUR)), CUR)
        r = fwrefresh.refresh(self.fw, [H(CUR)], self.rep)
        self.assertEqual(r["repaired"], [fwrefresh.name_for(H(CUR))])
        self.assertEqual(open(os.path.join(self.fw, fwrefresh.name_for(H(CUR))), "rb").read(), CUR)

    def test_reextract_from_bundle_equal_pin(self):
        r = fwrefresh.refresh(self.fw, [H(CUR)], self.rep, extract=lambda pin: CUR)
        self.assertEqual(r["reextracted"], [fwrefresh.name_for(H(CUR))])
        # a bundle that yields different bytes is not written
        with self.assertRaises(fwrefresh.FwError):
            fwrefresh.refresh(self.fw + "2", [H(CUR)], self.rep, extract=lambda pin: b"other build")
        self.assertEqual(os.listdir(self.fw + "2"), [])

    def test_unpinned_never_written(self):
        bad = os.path.join(self.t.name, "x.bin")
        with self.assertRaises(fwrefresh.FwError):
            fwrefresh._write_pinned(bad, b"unpinned", H(CUR))
        self.assertFalse(os.path.exists(bad))
        # a repair copy with a wrong digest is ignored, then the bundle is tried, then failure
        os.makedirs(self.fw)
        put(self.rep, fwrefresh.name_for(H(CUR)), b"poisoned copy")
        with self.assertRaises(fwrefresh.FwError):
            fwrefresh.refresh(self.fw, [H(CUR)], self.rep)
        self.assertEqual(self.names(), [])

    def test_gc_keeps_current_and_rollback(self):
        os.makedirs(self.fw)
        put(self.fw, fwrefresh.name_for(H(CUR)), CUR)
        put(self.fw, fwrefresh.name_for(H(OLD)), OLD)
        stale = fwrefresh.name_for(H(b"stale"))
        put(self.fw, stale, b"stale")
        put(self.fw, "n1-firmware.bin", b"legacy name, not ours")
        r = fwrefresh.refresh(self.fw, [H(CUR), H(OLD)], self.rep)
        self.assertEqual(r["removed"], [stale])
        self.assertEqual(self.names(), sorted([fwrefresh.name_for(H(CUR)), fwrefresh.name_for(H(OLD)),
                                               "n1-firmware.bin"]))

    def test_never_touches_slot(self):
        before = open(self.slot, "rb").read()
        fwrefresh.refresh(self.fw, [H(CUR)], self.rep, extract=lambda pin: CUR)
        self.assertEqual(open(self.slot, "rb").read(), before)

    def test_bad_pins_refused(self):
        with self.assertRaises(fwrefresh.FwError):
            fwrefresh.refresh(self.fw, ["ABC"], self.rep)
        a = "a" * 16 + "0" * 48
        b = "a" * 16 + "1" * 48
        with self.assertRaises(fwrefresh.FwError):
            fwrefresh.refresh(self.fw, [a, b], self.rep)


if __name__ == "__main__":
    unittest.main()
