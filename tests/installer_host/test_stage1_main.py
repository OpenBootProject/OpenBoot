# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Task 4.3 and the entry wiring: subcommands, preflight refusals, typed confirmation, verified backup, resume, and the real
`ob:partition` hook (slot reader, new-slot ids) end to end on the fake disk. Synthetic data only."""
import hashlib
import os
import plistlib
import sys
import tempfile
import unittest
from types import SimpleNamespace

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)

from fakes import (MAC, VG_LEG, VG_MAC, Runner, apfs_plist, disk_plist, BASE_PARTS)  # noqa: E402
from fakes import gptfake as F  # noqa: E402
import accept  # noqa: E402
import backup  # noqa: E402
import entry  # noqa: E402
import gptread  # noqa: E402
import main as obmain  # noqa: E402
import obslot  # noqa: E402
import osenum  # noqa: E402
import preflight  # noqa: E402
import seal  # noqa: E402
import stage1  # noqa: E402
import state  # noqa: E402
import sysinfo  # noqa: E402
import diskutil  # noqa: E402
VGL = accept._guid(F.VG_LEG)
VG_NEW_STUB = "EEEEEEEE-0000-0000-0000-000000000005"
from test_planner import BPUT_MAC, raw_disk_answers  # noqa: E402

ARGS = ["--stub-only", "--no-log", "--device", os.path.join(ROOT, "devices", "t6050", "j716s.toml")]
HOOKS = ("ob:build-stub", "ob:fill-slot", "ob:winprep", "ob:write-step2", "ob:update-object")
SI = sysinfo.SysInfo("Mac17,8", 0x6050, 0x0C, "27.0", "", "user", True, False, VG_MAC)
DEVICE = {"device": {"chip_ids": [0x6050], "board_ids": [0x0C]}, "installer": {"min_macos": "26.0"}}


def table(over=None):
    chosen = b'"chip-id" = <50600000>\n"board-id" = <0c000000>\n"apfs-preboot-uuid" = <"' + VG_MAC.encode() + b'">\n'
    t = {("sysctl", "-n", "hw.model"): b"Mac17,8\n", ("sw_vers", "-productVersion"): b"27.0\n",
         ("sw_vers", "-productVersionExtra"): b"\n", ("ioreg", "-p", "IODeviceTree", "-l", "-n", "chosen"): chosen,
         ("stat", "-f", "%Su", "/dev/console"): b"user\n", ("pmset", "-g", "batt"): b"Now drawing from 'AC Power'\n",
         ("fdesetup", "status"): b"FileVault is Off.\n", ("diskutil", "list", "-plist"): disk_plist(BASE_PARTS),
         ("diskutil", "apfs", "list", "-plist"): apfs_plist(MAC), ("bputil", "-d", "-v", VG_MAC): BPUT_MAC.encode(),
         **raw_disk_answers()}
    t.update(over or {})
    return t


class Base(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.state = os.path.join(self.tmp.name, "state.json")
        self.bdir = os.path.join(self.tmp.name, "bk")
        self.out = []
        self.calls = []

    def hooks(self, record=None):
        h = {n: (lambda ac, n=n: self.calls.append(n)) for n in HOOKS}
        h["ob:build-stub"] = lambda ac: (self.calls.append("ob:build-stub"), SimpleNamespace(vgid=VG_NEW_STUB, system_dev="disk5s1"))[1]
        disk = F.FakeDisk(F.gpt())
        self.disk = disk
        h["ob:partition"] = stage1.Env(disk.read_gpt, lambda: [], lambda: entry.new_slot_ids(), whole="disk0")
        return h

    def run_main(self, extra=(), runner=None, ask=lambda _: "install", hooks=None, cmd=(), env=None, base=ARGS):
        r = runner or Runner(table())
        self.runner = r
        # the fake disk answers the partitioning commands; the static table the reads
        disk = self.disk if hasattr(self, "disk") else None

        def run(argv, **kw):
            argv = tuple(argv)
            if disk is not None and (argv[0] == "newfs_msdos" or argv[:2] == ("diskutil", "addPartition")
                                     or argv[:3] in (("diskutil", "info", "-plist"), ("diskutil", "apfs", "resizeContainer"))
                                     and argv != ("diskutil", "info", "-plist", "disk0")):
                return disk(argv, **kw)
            return r(argv, **kw)
        args = list(cmd) + list(base) + ["--state", self.state, "--backup-dir", self.bdir] + list(extra)
        self.handoffs = []
        return obmain.main(args, run=run, ask=ask, out=self.out.append, hooks=hooks, env=env or {},
                           handoff_fn=lambda *a, **k: (self.handoffs.append(a[0]), 0)[1])


class Flow(Base):
    def test_no_write_before_typed_install(self):
        h = self.hooks()
        rc = self.run_main(["--backup-ack"], ask=lambda _: "yes", hooks=h)
        self.assertEqual(rc, 1)
        self.assertFalse(os.path.exists(self.bdir))
        self.assertFalse(os.path.exists(self.state))
        self.assertEqual(self.disk.writes, 0)
        self.assertEqual(self.calls, [])

    def test_backup_verified_before_partition(self):
        h = self.hooks()
        rc = self.run_main(["--backup-ack"], hooks=h)
        self.assertEqual(rc, 0, self.out)
        st = state.load(self.state)
        self.assertTrue(st["backup"]["verified"])
        self.assertEqual(backup.verify(self.bdir, st["backup"]["files"]), [])
        # the backup was taken first: the files exist and hold the raw GPT bytes read from the disk
        with open(os.path.join(self.bdir, "gpt-head.bin"), "rb") as f:
            self.assertEqual(f.read(), gptread.encode(F.gpt())[:6 * 4096])
        self.assertTrue(st["partition"]["status"] == "complete")
        self.assertIn("backup-verify ok", " ".join(self.out))
        self.assertEqual(oct(os.stat(self.bdir).st_mode & 0o777), "0o700")

    def test_backup_mismatch_stops(self):
        h = self.hooks()
        n = [0]
        base = table()

        class Flip(Runner):  # the second raw head read differs from the first
            def __call__(s, argv, capture_output=False, **kw):
                r = super().__call__(argv, capture_output, **kw)
                if tuple(argv) == ("dd", "if=/dev/rdisk0", "bs=4096", "count=6"):
                    n[0] += 1
                    if n[0] == 3:
                        return SimpleNamespace(returncode=0, stdout=b"\x01" + r.stdout[1:])
                return r
        # head reads: preflight (1st), the backup (2nd) and its repeat read (3rd, differs)
        rc = self.run_main(["--backup-ack"], runner=Flip(base), hooks=h)
        self.assertEqual(rc, 4, self.out)
        self.assertTrue(any("backup-verify FAILED" in x or "STOPPED before any disk write" in x for x in self.out))
        self.assertEqual(self.disk.writes, 0)
        self.assertNotIn("partition", state.load(self.state))

    def test_resume_after_backup(self):
        h = self.hooks()
        self.assertEqual(self.run_main(["--backup-ack"], hooks=h), 0)
        before = sorted(os.listdir(self.bdir))
        self.out.clear()
        self.assertEqual(self.run_main(["--backup-ack"], hooks=self.hooks()), 0)
        self.assertEqual(sorted(os.listdir(self.bdir)), before)
        self.assertTrue(any("resuming: the recorded backup" in x for x in self.out))

    def test_half_done_stage1_without_a_backup_refuses_a_new_one(self):
        state.update(self.state, partition={"status": "applying", "plan": {}})
        rc = self.run_main(["--backup-ack"], hooks=self.hooks())
        self.assertEqual(rc, 2)
        self.assertFalse(os.path.exists(self.bdir))

    def test_stop_before_handoff_state(self):
        rc = self.run_main(["--backup-ack", "--stop-before-handoff"], hooks=self.hooks())
        self.assertEqual(rc, 0)
        st = state.load(self.state)
        self.assertTrue(st["stopped_before_handoff"] and st["ready_for_handoff"])
        self.assertEqual(st["stub"], {"vgid": VG_NEW_STUB, "system_dev": "disk5s1", "admin": "user"})
        self.assertEqual(self.handoffs, [])  # stopped: `obinstall handoff` continues later
        self.assertIn("stopped before the hand-off", " ".join(self.out))
        self.assertEqual(self.calls, ["ob:build-stub", "ob:fill-slot", "ob:winprep", "ob:write-step2"])

    def test_without_stop_flag_the_handoff_runs(self):
        self.assertEqual(self.run_main(["--backup-ack"], hooks=self.hooks()), 0)
        self.assertFalse(state.load(self.state)["stopped_before_handoff"])
        self.assertEqual(self.handoffs, [{"vgid": VG_NEW_STUB, "system_dev": "disk5s1", "admin": "user"}])

    def test_no_stub_reported_stops_instead_of_handing_off(self):
        h = self.hooks()
        h["ob:build-stub"] = lambda ac: None
        self.assertEqual(self.run_main(["--backup-ack"], hooks=h), 4)
        self.assertEqual(self.handoffs, [])

    def test_missing_hook_refuses_before_the_prompt_and_any_write(self):
        h = self.hooks()
        del h["ob:build-stub"]
        rc = self.run_main(["--backup-ack"], hooks=h, ask=lambda _: self.fail("prompted"))
        self.assertEqual(rc, 3)
        self.assertFalse(os.path.exists(self.bdir))

    def test_subcommands(self):
        for c in ("rollback", "fw-refresh", "capture"):
            self.assertEqual(obmain.main([c], out=self.out.append), 3, c)
        self.assertEqual(self.run_main(cmd=["update"], hooks=self.hooks()), 2)  # needs --vgid


class Refusals(Base):
    def refused(self, name, runner=None, extra=(), env=None, dry=True):
        rc = self.run_main((["--dry-run"] if dry else []) + list(extra), runner=runner, hooks=self.hooks(), env=env,
                           ask=lambda _: self.fail("prompted"))
        self.assertEqual(rc, 2, self.out)
        self.assertTrue(any("REFUSED (%s)" % name in x for x in self.out), self.out)
        self.assertFalse(os.path.exists(self.bdir))

    def test_model(self):
        self.refused("model", Runner(table({("sysctl", "-n", "hw.model"): b"Mac15,1\n"})))

    def test_macos_too_old(self):
        dev = os.path.join(self.tmp.name, "dev.toml")  # a descriptor may raise the bound
        with open(dev, "w") as f:
            f.write('[device]\nchip_ids=[0x6050]\nboard_ids=[0x0c]\n[installer]\nmin_macos="28.0"\n')
        rc = obmain.main(["--dry-run", "--stub-only", "--no-log", "--device", dev, "--state", self.state],
                         run=Runner(table()), out=self.out.append, hooks=self.hooks())
        self.assertEqual(rc, 2)
        self.assertTrue(any("REFUSED (macos-too-old)" in x for x in self.out))

    def test_min_macos_equals_the_runtime_lock(self):
        with open(os.path.join(ROOT, "tools", "obinstall", "python.lock")) as f:
            lock = [ln.split()[1] for ln in f if ln.startswith("min_macos")]
        self.assertEqual(lock, [preflight.MIN_MACOS])

    def test_sfr_too_old(self):
        r = preflight.run(SI, {**DEVICE, "installer": {"min_sfr": "28.0"}}, self.facts(), [])
        self.assertIn("sfr-too-old", r.refusals)

    def facts(self, **over):
        f = dict(invoker="user", console_is_admin=True, block_size=4096, raw_gpt=F.gpt(), tm_snapshots=False, pending_update=False)
        f.update(over)
        return f

    def test_not_admin_console(self):
        # a real install refuses; --dry-run goes on and says "would refuse" (test_adopt_plan)
        self.refused("not-admin-console", Runner(table({("id", "-Gn", "user"): b"staff\n"})), dry=False)
        self.out.clear()
        self.refused("not-admin-console", env={"SUDO_USER": "someone"}, runner=Runner(table({("id", "-un"): b"root\n"})), dry=False)
        self.assertIn("not-admin-console", preflight.run(SI, DEVICE, self.facts(invoker="other"), []).refusals)

    # --lab-console-user: owner-run lab sessions over ssh as root; every other refusal stays
    def lab_runner(self, groups=b"staff admin\n", me=b"root\n", console=b"root\n"):
        return Runner(table({("id", "-Gn", "labadmin"): groups, ("id", "-un"): me, ("stat", "-f", "%Su", "/dev/console"): console}))

    def test_lab_console_user_lets_root_over_ssh_through(self):
        rc = self.run_main(["--dry-run", "--lab-console-user", "labadmin"], runner=self.lab_runner(), hooks=self.hooks(),
                           ask=lambda _: self.fail("prompted"))
        self.assertEqual(rc, 0, self.out)
        self.assertTrue(any("lab-console-user" in x for x in self.out), self.out)
        # a real run (no --dry-run) is allowed through the same gate, and the admin of the stub is the named account
        f = self.facts(invoker="root")
        import dataclasses
        si = dataclasses.replace(SI, console_user="labadmin")
        r = preflight.run(si, DEVICE, f, [], {"lab_console_user": "labadmin"})
        self.assertNotIn("not-admin-console", r.refusals)
        self.assertTrue(any(w.startswith("lab-console-user") for w in r.warnings))

    def _captured_ctx(self, extra):
        """Run with the real hook wiring replaced by the fakes, keeping the Ctx the entry built for the hooks."""
        seen = []
        real = obmain.entry.default_hooks

        def spy(run, grps, disk, ctx=None, preboot_for=None):
            seen.append(ctx)
            return self.hooks()
        obmain.entry.default_hooks = spy
        self.addCleanup(setattr, obmain.entry, "default_hooks", real)
        rc = self.run_main(["--dry-run"] + extra, runner=self.lab_runner(), ask=lambda _: self.fail("prompted"))
        return rc, seen

    def test_lab_console_user_reaches_the_hooks_context(self):
        rc, seen = self._captured_ctx(["--lab-console-user", "labadmin"])
        self.assertEqual(rc, 0, self.out)
        self.assertEqual(len(seen), 1)
        self.assertEqual(seen[0].si.console_user, "labadmin")   # the hooks (admin_info, build-stub) see the replaced user

    def test_without_the_flag_the_hooks_context_keeps_the_real_console_user(self):
        rc, seen = self._captured_ctx([])
        self.assertEqual(len(seen), 1) if rc == 0 else None
        for c in seen:
            self.assertEqual(c.si.console_user, "root")

    def test_lab_console_user_must_be_an_administrator(self):
        self.refused("not-admin-console", self.lab_runner(groups=b"staff\n"), extra=["--lab-console-user", "labadmin"], dry=False)

    def test_lab_console_user_refuses_root_and_nobody_names(self):
        for n in ("root", "nobody", "bad/name;x"):
            self.out.clear()
            rc = self.run_main(["--lab-console-user", n], runner=self.lab_runner(), hooks=self.hooks())
            self.assertNotEqual(rc, 0)
            self.assertTrue(any("--lab-console-user" in x for x in self.out), (n, self.out))
        f = self.facts(invoker="root")
        r = preflight.run(SI, DEVICE, f, [], {"lab_console_user": "root"})
        self.assertIn("not-admin-console", r.refusals)

    def test_lab_console_user_not_for_another_invoker(self):
        import dataclasses
        si = dataclasses.replace(SI, console_user="labadmin")
        r = preflight.run(si, DEVICE, self.facts(invoker="someoneelse"), [], {"lab_console_user": "labadmin"})
        self.assertIn("not-admin-console", r.refusals)
        r = preflight.run(si, DEVICE, self.facts(invoker="labadmin"), [], {"lab_console_user": "labadmin"})
        self.assertNotIn("not-admin-console", r.refusals)

    def test_without_the_flag_root_over_ssh_still_refuses(self):
        self.refused("not-admin-console", self.lab_runner(), dry=False)

    def test_sudo_by_the_console_user_is_fine(self):
        f = self.facts(invoker="user")
        self.assertTrue(preflight.run(SI, DEVICE, f, []).ok)

    def test_on_battery(self):
        self.refused("on-battery", Runner(table({("pmset", "-g", "batt"): b"Now drawing from 'Battery Power'\n"})))

    def test_no_4096_lba(self):
        r = Runner(table({("diskutil", "info", "-plist", "disk0"): plistlib.dumps({"DeviceBlockSize": 512, "TotalSize": 4096 * 1000})}))
        rc = self.run_main(["--dry-run"], runner=r, hooks=self.hooks())
        self.assertEqual(rc, 2)
        self.assertTrue(any("REFUSED (no-4096-lba)" in x for x in self.out))

    def test_no_space(self):
        r = preflight.run(SI, DEVICE, self.facts(), [], {}, lambda g: (_ for _ in ()).throw(preflight.NoSpace("no-fit")))
        self.assertEqual(r.refusals, ["no-space"])
        # the default plan wants a 64 GB Windows area; the synthetic disk has about 3 GB free
        rc = self.run_main(["--dry-run"], hooks=self.hooks(), base=ARGS[2:])
        self.assertEqual(rc, 2, self.out)
        self.assertTrue(any("REFUSED (no-space)" in x for x in self.out), self.out)

    def test_existing_openboot(self):
        g = osenum.Group(VG_LEG, "disk4", (), "OpenBoot", True, True, True, False)
        r = preflight.run(SI, DEVICE, self.facts(), [g])
        self.assertEqual(r.refusals, ["existing-openboot-%s" % VG_LEG])
        self.assertTrue(preflight.run(SI, DEVICE, self.facts(), [g], {"vgid": VG_LEG}).ok)  # an update of it is fine

    def test_pending_update_and_unknown(self):
        self.assertIn("pending-macos-update", preflight.run(SI, DEVICE, self.facts(pending_update=True), []).refusals)
        r = preflight.run(SI, DEVICE, self.facts(pending_update=None), [])
        self.assertTrue(r.ok)
        self.assertTrue(any("pending macOS update" in w for w in r.warnings))

    def test_no_raw_read(self):
        d = dict(table())
        del d[("dd", "if=/dev/rdisk0", "bs=4096", "count=6")]
        self.refused("no-raw-read", Runner(d))
        self.assertTrue(any("Full Disk Access" in x for x in self.out))

    def test_warnings(self):
        si = sysinfo.SysInfo("Mac17,8", 0x6050, 0x0C, "27.0", "", "user", True, True, VG_MAC)
        g = osenum.Group(VG_LEG, "disk4", (), "m1n1boot", True, False, True, True)
        r = preflight.run(si, DEVICE, self.facts(tm_snapshots=True), [g])
        txt = " ".join(r.warnings)
        for w in ("filevault-on", "tm-local-snapshots", "other-install-present"):
            self.assertIn(w, txt)
        self.assertTrue(r.ok)

    def test_legacy_vgid_only_update(self):
        c = MAC + [("disk4", [dict(name="x") and {"DeviceIdentifier": "disk4s1", "Name": "m1n1boot", "Roles": ["System"],
                                                   "APFSVolumeGroupID": VG_LEG, "APFSVolumeUUID": VG_LEG}])]
        t = table({("diskutil", "apfs", "list", "-plist"): apfs_plist(c),
                   ("bputil", "-d", "-v", VG_LEG): b"Paired: yes\ncoih: 1\nSecurity Mode: Permissive\n"})
        # by --vgid the legacy group is refused (it must be named with --legacy-vgid) ...
        rc = self.run_main(["--dry-run", "--vgid", VG_LEG], runner=Runner(t), hooks=self.hooks(), cmd=["update"])
        self.assertEqual(rc, 2)
        self.assertTrue(any("--legacy-vgid" in x for x in self.out))
        # ... and both flags together are refused
        self.out.clear()
        self.assertEqual(self.run_main(["--dry-run", "--vgid", VG_LEG, "--legacy-vgid", VG_LEG], runner=Runner(t), hooks=self.hooks(), cmd=["update"]), 2)


    def test_update_keyset_change_needs_the_typed_word(self):
        c = MAC + [("disk4", [{"DeviceIdentifier": "disk4s1", "Name": "m1n1boot", "Roles": ["System"],
                               "APFSVolumeGroupID": VG_LEG, "APFSVolumeUUID": VG_LEG}])]
        t = table({("diskutil", "apfs", "list", "-plist"): apfs_plist(c),
                   ("bputil", "-d", "-v", VG_LEG): b"Paired: yes\ncoih: 1\nSecurity Mode: Permissive\n"})
        extra = ["--legacy-vgid", VG_LEG, "--backup-ack", "--installed-keyset", "prod-1", "--new-keyset", "prod-2"]
        rc = self.run_main(extra, runner=Runner(t), hooks=self.hooks(), cmd=["update"], ask=lambda _: "install")
        self.assertEqual(rc, 2, self.out)
        self.assertTrue(any("Secure Boot key set changes" in x for x in self.out))
        self.assertNotIn("partition", state.load(self.state))

    def test_legacy_vgid_selects_the_legacy_group_for_update(self):
        c = MAC + [("disk4", [{"DeviceIdentifier": "disk4s1", "Name": "m1n1boot", "Roles": ["System"],
                               "APFSVolumeGroupID": VG_LEG, "APFSVolumeUUID": VG_LEG}])]
        t = table({("diskutil", "apfs", "list", "-plist"): apfs_plist(c),
                   ("bputil", "-d", "-v", VG_LEG): b"Paired: yes\ncoih: 1\nSecurity Mode: Permissive\n"})
        rc = self.run_main(["--dry-run", "--legacy-vgid", VG_LEG], runner=Runner(t), hooks=self.hooks(), cmd=["update"])
        self.assertEqual(rc, 0, self.out)
        self.assertIn("step 2 is manual in 1TR for this group", self.out)


class Entry(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.pre = os.path.join(self.tmp.name, "Preboot")

    def plant(self, vgid, slot_fields, coih="a1b2c3d4", off=accept.OBJECT_SLOT_OFF):
        d = os.path.join(self.pre, vgid, "boot", "h", "System", "Library", "Caches", "com.apple.kernelcaches")
        os.makedirs(d, exist_ok=True)
        obj = bytearray(off + obslot.REGION_SIZE + 64)
        obj[off:off + obslot.REGION_SIZE] = obslot.pack(slot_fields)
        p = os.path.join(d, "kernelcache.custom." + coih)
        with open(p, "wb") as f:
            f.write(bytes(obj))
        return p

    def slot(self):
        s = F.legacy_slot()
        return dict(s, install_id=b"\x09" * 16)

    def test_slots_of_every_openboot_group_are_read(self):
        self.plant(VGL, self.slot())
        g = osenum.Group(VGL, "disk4", (), "m1n1boot", True, False, True, True, ("A1B2C3D4",))
        mac = osenum.Group(VG_MAC, "disk3", (), "Macintosh HD", False, True, False, False)
        out = entry.existing_slots([g, mac], self.pre)
        self.assertEqual([n for n, _ in out], [VGL])
        self.assertEqual(out[0][1]["install_id"], b"\x09" * 16)

    def test_missing_double_or_foreign_slot_refuses(self):
        g = osenum.Group(VGL, "disk4", (), "m1n1boot", True, False, True, True, ("A1B2C3D4",))
        with self.assertRaises(entry.EntryError):
            entry.existing_slots([g], self.pre)  # none
        self.plant(VGL, self.slot(), "a1b2c3d4")
        self.plant(VGL, self.slot(), "a1b2c3d4ff")
        with self.assertRaises(entry.EntryError):
            entry.existing_slots([g], self.pre)  # two
        other = osenum.Group(VG_MAC, "disk3", (), "x", True, False, True, False, ("A1B2C3D4",))
        self.plant(VG_MAC, self.slot())  # a slot bound to the legacy group's VGID sits in another group's object
        with self.assertRaises(entry.EntryError):
            entry.existing_slots([other], self.pre)

    def test_slot_unreadable_in_a_wrong_object(self):
        self.plant(VGL, self.slot(), off=100)  # the slot is not where the layout puts it
        g = osenum.Group(VGL, "disk4", (), "m1n1boot", True, False, True, True, ("A1B2C3D4",))
        with self.assertRaises(accept.Refused):
            entry.existing_slots([g], self.pre)

    def test_new_slot_ids_bind_to_no_namespace_identity(self):
        a, b = entry.new_slot_ids(), entry.new_slot_ids()
        self.assertEqual((a["nguid"], a["eui64"]), (bytes(16), bytes(8)))
        self.assertNotEqual(a["vgid"], b["vgid"])
        self.assertEqual(len(a["vgid"]), 16)

    def test_the_real_hook_partitions_and_predicts_with_the_legacy_slot(self):
        """entry.default_env end to end: raw GPT through dd, the legacy install's slot from a planted Preboot object."""
        self.plant(VGL, F.legacy_slot())
        disk = F.FakeDisk(F.gpt())
        g = osenum.Group(VGL, "disk4", (), "m1n1boot", True, False, True, True, ("A1B2C3D4",))

        def run(argv, capture_output=False, **kw):
            argv = tuple(argv)
            if argv[0] == "dd":
                raw = gptread.encode(disk.g)
                return SimpleNamespace(returncode=0, stdout=raw[:6 * 4096] if "count=6" in argv else raw[6 * 4096:])
            if argv[:4] == ("diskutil", "info", "-plist", "disk0"):
                return SimpleNamespace(returncode=0, stdout=plistlib.dumps({"DeviceBlockSize": 4096, "TotalSize": disk.g.nsze * 4096}))
            return disk(argv, capture_output=capture_output, **kw)
        env = entry.default_env(run, [g], "disk0", self.pre)
        path = os.path.join(self.tmp.name, "st.json")
        out = []
        rc = stage1.run_partition(run, env, path, {"stub_bytes": 2_500_000_000, "stub_only": True, "no_log": True}, out.append)
        self.assertEqual(rc, 0, out)
        self.assertTrue(any("prediction: %s -> apple-entries" % VGL in x for x in out), out)
        self.assertTrue(any("prediction: new -> window" in x for x in out), out)
        self.assertGreater(disk.writes, 0)

    def test_the_real_hook_refuses_before_any_write_when_a_slot_is_unreadable(self):
        disk = F.FakeDisk(F.gpt())
        g = osenum.Group(VGL, "disk4", (), "m1n1boot", True, False, True, True, ("A1B2C3D4",))  # no object planted

        def run(argv, capture_output=False, **kw):
            if argv[0] == "dd":
                raw = gptread.encode(disk.g)
                return SimpleNamespace(returncode=0, stdout=raw[:6 * 4096] if "count=6" in argv else raw[6 * 4096:])
            if tuple(argv[:4]) == ("diskutil", "info", "-plist", "disk0"):
                return SimpleNamespace(returncode=0, stdout=plistlib.dumps({"DeviceBlockSize": 4096, "TotalSize": disk.g.nsze * 4096}))
            return disk(argv, capture_output=capture_output, **kw)
        out = []
        rc = stage1.run_partition(run, entry.default_env(run, [g], "disk0", self.pre), os.path.join(self.tmp.name, "s.json"),
                                  {"stub_bytes": 2_500_000_000, "stub_only": True, "no_log": True}, out.append)
        self.assertEqual(rc, 2)
        self.assertEqual(disk.writes, 0)


if __name__ == "__main__":
    unittest.main()
