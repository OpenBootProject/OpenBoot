# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tools", "obinstall", "src"))
sys.path.insert(0, HERE)

import diskutil  # noqa: E402
import main as obmain  # noqa: E402
import osenum  # noqa: E402
import planner  # noqa: E402
import sysinfo  # noqa: E402
from fakes import (BASE_PARTS, GB, MAC, VG_LEG, VG_MAC, VG_MAC2, VG_OB, Runner, apfs_plist, disk_plist,  # noqa: E402
                   volume)

DEVICE = {"device": {"chip_ids": [0x6050], "board_ids": [0x0C]}}
SI = sysinfo.SysInfo("Mac17,8", 0x6050, 0x0C, "27.0", "", "user", True, False, VG_MAC)
BPUT_OB = "Paired: yes\ncoih: 12ab\nSecurity Mode: Permissive\n"
BPUT_MAC = "Paired: yes\nSecurity Mode: Full\n"


def groups_for(containers, texts=None):
    return osenum.groups(diskutil.parse_containers(apfs_plist(containers)), texts or {})


def mk(parts=BASE_PARTS, size=1000 * GB, containers=MAC, texts=None, choice=None, state=None, si=SI):
    disk = disk_plist(parts, size)
    apfs = apfs_plist(containers)
    g = osenum.groups(diskutil.parse_containers(apfs), texts or {})
    ch = {"backup_ack": True}
    ch.update(choice or {})
    return planner.plan(si, disk, apfs, g, ch, DEVICE, state)


def OB(label="OpenBoot", vg=VG_OB):
    return ("disk4", [volume("disk4s1", label, ["System"], vg)])


class T(unittest.TestCase):
    def test_find_by_vgid_not_label(self):
        g = groups_for(MAC + [OB(), ("disk5", [volume("disk5s1", "OpenBoot", ["System"], VG_MAC2)])])
        self.assertEqual(osenum.find_openboot(g, VG_OB).container, "disk4")
        self.assertEqual(osenum.find_openboot(g, VG_MAC2.lower()).container, "disk5")
        self.assertIsNone(osenum.find_openboot(g, "EEEEEEEE-0000-0000-0000-000000000009"))

    def test_new_install_plan_and_preview(self):
        p = mk()
        self.assertEqual(p.mode, "new")
        self.assertTrue(p.actions[0].cmd[:2] == ("diskutil", "addPartition"))
        names = [n for n, _, _ in p.new_gpt_preview]
        self.assertEqual(names, ["stub", "esp", "windows-area"])
        f, l = p.area_first, p.area_last
        self.assertGreater(l, f)
        self.assertEqual((f * 4096) % (1 << 20), 0)
        # previewed partitions do not overlap each other
        prev = p.new_gpt_preview
        for a, b in zip(prev, prev[1:]):
            self.assertEqual(a[2] + 1, b[1])

    def test_apple_entries_untouched(self):
        p = mk()
        existing = {x[0] for x in BASE_PARTS}
        for a in p.actions:
            self.assertFalse(any(v in " ".join(a.cmd) for v in planner.FORBIDDEN_VERBS), a.cmd)
            for c in a.cmd:
                if c in existing:
                    self.assertEqual(a.cmd[1], "addPartition")  # only as the position anchor

    def test_no_free_space(self):
        parts = [("disk0s2", "Apple_APFS", 999 * GB)]
        with self.assertRaises(sysinfo.Refused):
            mk(parts=parts)

    def test_unsupported_model_refused(self):
        bad = sysinfo.SysInfo("Mac15,1", 0x6050, 0x0C, "27.0", "", "u", True, False, VG_MAC)
        with self.assertRaises(sysinfo.Refused):
            mk(si=bad)
        bad = sysinfo.SysInfo("Mac17,8", 0x6051, 0x0C, "27.0", "", "u", True, False, VG_MAC)
        with self.assertRaises(sysinfo.Refused):
            mk(si=bad)

    def test_backup_ack_required(self):
        with self.assertRaises(sysinfo.Refused):
            mk(choice={"backup_ack": False})

    def test_warnings_snapshot_filevault(self):
        c = [("disk3", [volume("disk3s1", "Macintosh HD", ["System"], VG_MAC, snaps=True)])]
        fv = sysinfo.SysInfo("Mac17,8", 0x6050, 0x0C, "27.0", "", "u", True, True, VG_MAC)
        p = mk(containers=c, si=fv)
        self.assertTrue(any("snapshot" in w for w in p.warnings))
        self.assertTrue(any("FileVault" in w for w in p.warnings))

    def test_two_macos_new_install_ok(self):
        c = MAC + [("disk5", [volume("disk5s1", "Other macOS", ["System"], VG_MAC2)])]
        self.assertEqual(mk(containers=c).mode, "new")

    def test_duplicate_label_refused(self):
        c = MAC + [OB(), ("disk5", [volume("disk5s1", "OpenBoot", ["System"], VG_MAC2)])]
        with self.assertRaises(sysinfo.Refused):
            mk(containers=c)

    def test_rerun_existing_openboot(self):
        c = MAC + [OB()]
        with self.assertRaises(sysinfo.Refused):  # new install while a group with coih exists
            mk(containers=c, texts={VG_OB: BPUT_OB})
        p = mk(containers=c, texts={VG_OB: BPUT_OB}, choice={"vgid": VG_OB})
        self.assertEqual(p.mode, "update")
        self.assertFalse(any(a.cmd[:2] == ("diskutil", "addPartition") for a in p.actions))
        self.assertFalse(any(a.cmd[0] == "bputil" for a in p.actions))  # already Permissive

    def test_resume_after_partition(self):
        parts = BASE_PARTS + [("disk0s4", "Apple_APFS", 2_500_000_000), ("disk0s5", "EFI", 500_000_000)]
        p = mk(parts=parts, size=1000 * GB, state={"partitioned": True, "stub_disk": "disk0s4"})
        self.assertFalse(any(a.cmd[:2] == ("diskutil", "addPartition") for a in p.actions))
        self.assertTrue(any(a.cmd[0] == "ob:build-stub" for a in p.actions))
        # state claims partitioning, disk disagrees: refuse, never partition again
        with self.assertRaises(sysinfo.Refused):
            mk(state={"partitioned": True, "stub_disk": "disk0s9"})

    def test_legacy_group_rules(self):
        c = MAC + [OB("m1n1boot", VG_LEG)]
        texts = {VG_LEG: BPUT_OB}
        g = groups_for(c, texts)
        self.assertTrue(osenum.find_openboot(g, VG_LEG).legacy)
        p = mk(containers=c, texts=texts, choice={"vgid": VG_LEG})
        self.assertTrue(p.manual_step2)
        flat = [" ".join(a.cmd) for a in p.actions]
        self.assertFalse(any("bputil" in x or "IAPhysicalMedia" in x or "SystemVersion" in x or "kmutil" in x for x in flat))
        self.assertFalse(any("addPartition" in x for x in flat))
        # non-permissive new-label group does get bputil -nc
        c2 = MAC + [OB()]
        p2 = mk(containers=c2, texts={VG_OB: "Paired: yes\ncoih: 1\nSecurity Mode: Full\n"}, choice={"vgid": VG_OB})
        self.assertTrue(any(a.cmd[:2] == ("bputil", "-nc") for a in p2.actions))

    # --- main.py: the runner, never a real tool ---
    def runner(self):
        d = disk_plist(BASE_PARTS)
        ap = apfs_plist(MAC)
        chosen = b'"chip-id" = <50600000>\n"board-id" = <0c000000>\n"apfs-preboot-uuid" = <"' + VG_MAC.encode() + b'">\n'
        return Runner({
            ("sysctl", "-n", "hw.model"): b"Mac17,8\n",
            ("sw_vers", "-productVersion"): b"27.0\n",
            ("sw_vers", "-productVersionExtra"): b"\n",
            ("ioreg", "-p", "IODeviceTree", "-l", "-n", "chosen"): chosen,
            ("stat", "-f", "%Su", "/dev/console"): b"user\n",
            ("pmset", "-g", "batt"): b"Now drawing from 'AC Power'\n",
            ("fdesetup", "status"): b"FileVault is Off.\n",
            ("diskutil", "list", "-plist"): d,
            ("diskutil", "apfs", "list", "-plist"): ap,
            ("bputil", "-d", "-v", VG_MAC): BPUT_MAC.encode(),
        })

    def devfile(self):
        return os.path.join(ROOT, "devices", "t6050", "j716s.toml")

    def test_dry_run_runs_nothing(self):
        r = self.runner()
        lines = []
        rc = obmain.main(["--dry-run", "--device", self.devfile()], run=r, ask=lambda _: self.fail("prompted"),
                         out=lines.append)
        self.assertEqual(rc, 0)
        self.assertTrue(any("addPartition" in x for x in lines))
        for argv in r.log:
            self.assertIn(argv[0], ("sysctl", "sw_vers", "ioreg", "stat", "pmset", "fdesetup", "diskutil", "bputil"))
            if argv[0] == "diskutil":
                self.assertIn(argv[1], ("list", "apfs"))
                self.assertIn("list", argv)
            if argv[0] == "bputil":
                self.assertEqual(argv[1], "-d")

    def test_no_write_before_confirm(self):
        r = self.runner()
        lines = []
        rc = obmain.main(["--backup-ack", "--device", self.devfile()], run=r, ask=lambda _: "no", out=lines.append)
        self.assertEqual(rc, 1)
        self.assertFalse(any(a[0] in ("newfs_msdos",) or a[:2] == ("diskutil", "addPartition") for a in r.log))
        # without --backup-ack: refused before the prompt
        rc = obmain.main(["--device", self.devfile()], run=self.runner(), ask=lambda _: self.fail("prompted"),
                         out=lines.append)
        self.assertEqual(rc, 2)

    def test_confirmed_run_refuses_unresolved_placeholders(self):
        r = self.runner()
        rc = obmain.main(["--backup-ack", "--device", self.devfile()], run=r, ask=lambda _: "install", out=lambda x: None)
        self.assertEqual(rc, 3)
        self.assertFalse(any(a[:2] == ("diskutil", "addPartition") for a in r.log))

    def test_real_device_descriptor_gate(self):
        d = sysinfo.load_device(self.devfile())
        sysinfo.check_device(SI, d)
        with self.assertRaises(sysinfo.Refused):
            sysinfo.check_device(sysinfo.SysInfo("Mac17,9", 0x6050, 0x0C, "", "", "", True, False, ""), d)


if __name__ == "__main__":
    unittest.main()
