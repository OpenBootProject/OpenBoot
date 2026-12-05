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
import gptread  # noqa: E402
import main as obmain  # noqa: E402
import osenum  # noqa: E402
import planner  # noqa: E402
import sysinfo  # noqa: E402
from fakes import (BASE_PARTS, GB, MAC, VG_LEG, VG_MAC, VG_MAC2, VG_OB, Runner, apfs_plist, disk_plist,  # noqa: E402
                   volume)

DEVICE = {"device": {"chip_ids": [0x6050], "board_ids": [0x0C]}}
SI = sysinfo.SysInfo("Mac17,8", 0x6050, 0x0C, "27.0", "", "user", True, False, VG_MAC)
BPUT_OB = "Paired: yes\ncoih: 12ab34cd56ef\nSecurity Mode: Permissive\n"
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


def raw_disk_answers():
    """What preflight and the backup read: block size, console user, raw GPT (synthetic geometry)."""
    import plistlib
    from fakes import gptfake as F
    g = F.gpt()
    raw = gptread.encode(g)
    return {("id", "-un"): b"user\n", ("id", "-Gn", "user"): b"staff admin\n",
            ("diskutil", "info", "-plist", "disk0"): plistlib.dumps({"DeviceBlockSize": 4096, "TotalSize": g.nsze * 4096}),
            ("tmutil", "listlocalsnapshots", "/"): b"",
            ("nvram", "-p"): b"ob-x\t1\n",
            ("dd", "if=/dev/rdisk0", "bs=4096", "count=6"): raw[:6 * 4096],
            ("dd", "if=/dev/rdisk0", "bs=4096", "skip=%d" % (g.nsze - 5), "count=5"): raw[6 * 4096:]}


def stub_hooks():
    names = ("ob:partition", "ob:build-stub", "ob:fill-slot", "ob:winprep", "ob:write-step2", "ob:update-object")
    from fakes import gptfake as F
    import stage1
    h = {n: (lambda ac: None) for n in names}
    h["ob:partition"] = stage1.Env(lambda: F.gpt(), lambda: [])
    return h


def OB(label="OpenBoot", vg=VG_OB):
    return ("disk4", [volume("disk4s1", label, ["System"], vg)])


class T(unittest.TestCase):
    def test_find_by_vgid_not_label(self):
        g = groups_for(MAC + [OB(), ("disk5", [volume("disk5s1", "OpenBoot", ["System"], VG_MAC2)])])
        self.assertEqual(osenum.find_openboot(g, VG_OB).container, "disk4")
        self.assertEqual(osenum.find_openboot(g, VG_MAC2.lower()).container, "disk5")
        self.assertIsNone(osenum.find_openboot(g, "EEEEEEEE-0000-0000-0000-000000000009"))

    def test_new_install_plan_has_one_partition_step_no_diskutil_writes(self):
        p = mk()
        self.assertEqual(p.mode, "new")
        self.assertEqual(p.actions[0].cmd, ("ob:partition",))
        self.assertEqual(p.partition_opts["stub_bytes"], 2_500_000_000)
        for a in p.actions:
            self.assertNotIn(a.cmd[0], ("diskutil", "newfs_msdos"), a.cmd)  # partitioning goes through partition.py only
            self.assertFalse(any(v in " ".join(a.cmd) for v in planner.FORBIDDEN_VERBS), a.cmd)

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
            **raw_disk_answers(),
        })

    def devfile(self):
        return os.path.join(ROOT, "devices", "t6050", "j716s.toml")

    def test_dry_run_runs_nothing(self):
        r = self.runner()
        lines = []
        rc = obmain.main(["--dry-run", "--stub-only", "--no-log", "--device", self.devfile()], run=r, ask=lambda _: self.fail("prompted"),
                         out=lines.append)
        self.assertEqual(rc, 0)
        self.assertTrue(any("ob:partition" in x for x in lines))
        for argv in r.log:
            self.assertIn(argv[0], ("sysctl", "sw_vers", "ioreg", "stat", "pmset", "fdesetup", "diskutil", "bputil", "id", "tmutil", "dd", "softwareupdate"))
            if argv[0] == "softwareupdate":
                self.assertEqual(list(argv), ["softwareupdate", "-l", "--no-scan"])  # offline, read-only; the plain -l contacts Apple
            if argv[0] == "diskutil":
                self.assertIn(argv[1], ("list", "apfs", "info"))
                self.assertTrue("list" in argv or "info" in argv)
            if argv[0] == "dd":
                self.assertTrue(argv[1].startswith("if=/dev/r"))  # a read, never of=
            if argv[0] == "bputil":
                self.assertEqual(argv[1], "-d")

    def test_no_write_before_confirm(self):
        r = self.runner()
        lines = []
        rc = obmain.main(["--backup-ack", "--stub-only", "--no-log", "--device", self.devfile()], run=r, ask=lambda _: "no", out=lines.append, hooks=stub_hooks())
        self.assertEqual(rc, 1)
        self.assertFalse(any(a[0] in ("newfs_msdos",) or a[:2] == ("diskutil", "addPartition") for a in r.log))
        # no flag is needed for the backup any more: the installer takes its own (or --no-backup is typed for); the prompt comes
        r2 = self.runner()
        rc = obmain.main(["--stub-only", "--no-log", "--device", self.devfile()], run=r2, ask=lambda _: "no", out=lines.append, hooks=stub_hooks())
        self.assertEqual(rc, 1)
        self.assertFalse(any(a[:2] == ("diskutil", "addPartition") for a in r2.log))

    def test_confirmed_run_without_partition_support_refuses_before_any_write(self):
        import entry
        r = self.runner()
        # an entry table that has only `ob:partition` (no ctx): the other steps have no hook, so nothing may start
        rc = obmain.main(["--stub-only", "--no-log", "--device", self.devfile()], run=r, ask=lambda _: "install", out=lambda x: None,
                         hooks=entry.default_hooks(r, [], "disk0"))
        self.assertEqual(rc, 3)
        self.assertFalse(any(a[:2] == ("diskutil", "addPartition") for a in r.log))

    def test_real_hooks_without_a_release_dir_refuse_before_any_write(self):
        r = self.runner()
        lines = []
        rc = obmain.main(["--stub-only", "--no-log", "--device", self.devfile()], run=r, ask=lambda _: "install", out=lines.append, env={})
        self.assertEqual(rc, 2, lines)
        self.assertTrue(any("nothing was written" in x for x in lines), lines)
        self.assertFalse(any(a[:2] == ("diskutil", "addPartition") for a in r.log))

    def test_real_device_descriptor_gate(self):
        d = sysinfo.load_device(self.devfile())
        sysinfo.check_device(SI, d)
        with self.assertRaises(sysinfo.Refused):
            sysinfo.check_device(sysinfo.SysInfo("Mac17,9", 0x6050, 0x0C, "", "", "", True, False, ""), d)


if __name__ == "__main__":
    unittest.main()
