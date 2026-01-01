# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Host tests for tools/host/chainplan.py: python3 -I tests/dbg_host/test_chainplan.py
import pathlib, sys, unittest
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[2] / "tools" / "host"))
from chainplan import plan, parse_arm_result

BASE = 0x10005000000
MM = {"RTBuddySeg": (BASE + 0x2804000, 0x11c000)}


class ChainPlan(unittest.TestCase):
    def test_inplace_ok(self):
        p = plan(BASE, MM, BASE + 0x2804000 + 0x728000, 0x2804000, True)
        self.assertEqual((p["mode"], p["copy_len"], p["relocate"]), ("inplace", 0x2804000, False))
        self.assertEqual(p["bootargs"], BASE + 0x2804000 + 0x728000)

    def test_inplace_layout_3_over_layout_3(self):
        mm = {"RTBuddySeg": (BASE + 0x2844000, 0x11c000)}
        p = plan(BASE, mm, BASE + 0x2844000 + 0x728000, 0x2844000, True)
        self.assertEqual((p["mode"], p["copy_len"]), ("inplace", 0x2844000))

    def test_inplace_refuses_layout_3_over_layout_2(self):
        with self.assertRaises(ValueError):
            plan(BASE, MM, 0, 0x2844000, True)  # the installed object is the shorter layout 2

    def test_inplace_refuses_wrong_size(self):
        with self.assertRaises(ValueError):
            plan(BASE, MM, 0, 0x2000000, True)  # bare openboot.bin

    def test_inplace_refuses_other_first_stage(self):
        old = {"RTBuddySeg": (BASE + 0x4d0000, 0x11c000)}
        with self.assertRaises(ValueError):
            plan(BASE, old, 0, 0x2804000, True)  # the old proxy stage is running

    def test_relocate_stacks_blobs_then_bootargs(self):
        mm = {"SEPFW": (0x9000, 0x20000), "RTBuddySeg": (0xa000, 0x4001), "RAMDisk": (0xffffffffffffffff, 0xffffffffffffffff)}
        p = plan(BASE, mm, 0, 0x4d0004, False, ("SEPFW", "RTBuddySeg", "RAMDisk"))
        self.assertEqual(p["blobs"], [("SEPFW", 0x9000, 0x20000, 0x4d4000),
                                      ("RTBuddySeg", 0xa000, 0x4001, 0x4f4000)])
        self.assertEqual((p["mode"], p["relocate"], p["bootargs_off"]), ("relocate", True, 0x4fc000))
        self.assertEqual((p["bootargs"], p["copy_len"]), (BASE + 0x4fc000, 0x500000))

    def test_arm_reports_not_held(self):
        self.assertEqual(parse_arm_result(200, None)[0], 1)
        self.assertEqual(parse_arm_result(200, 900)[0], 0)
        self.assertEqual(parse_arm_result(None, None)[0], 1)

    def test_arm_late_reply_is_not_held(self):
        self.assertEqual(parse_arm_result(200, 3201)[0], 1)
        self.assertEqual(parse_arm_result(200, 3200)[0], 0)


if __name__ == "__main__":
    unittest.main()
