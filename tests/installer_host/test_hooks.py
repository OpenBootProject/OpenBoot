# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The real stage 1 hooks (hooks.py) end to end through main.main on the fake disk: build-stub, fill-slot, winprep, write-step2,
the read-only prepare step, the shrink, `--no-backup`, resume. Synthetic data only; the volumes live in temporary directories."""
import hashlib
import json
import os
import plistlib
import sys
import tempfile
import unittest
import uuid
from types import SimpleNamespace

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from fakes import MAC, VG_MAC, Runner, apfs_plist  # noqa: E402
from fakes import gptfake as F  # noqa: E402
import accept  # noqa: E402
import hooks as hk  # noqa: E402
import main as obmain  # noqa: E402
import partition  # noqa: E402
import state  # noqa: E402
import step2gen  # noqa: E402
import stub  # noqa: E402
import test_stage1_main as T1  # noqa: E402
import test_stub as TS  # noqa: E402
import test_winprep as TW  # noqa: E402

BOARD = "tboard"
KEYSET = "synthetic-keyset-1"
_OBJ = []


def release_object():
    if not _OBJ:
        b = bytearray(step2gen.KC_SIZE)
        b[step2gen.PKG_OFF:step2gen.PKG_OFF + 8] = b"OBFDPKG1"
        _OBJ.append(bytes(b))
    return _OBJ[0]


def cont_plist(containers):
    return plistlib.dumps({"Containers": containers})


class FakeMac:
    """The volumes side of diskutil, chflags and the VolBootable call for the new stub container. Mount points are directories."""

    def __init__(self, root, disk, base_runner):
        self.root, self.disk, self.base = root, disk, base_runner
        self.vols = []           # dicts: dev, name, roles, group, uuid
        self.calls = []
        self.bootable = []
        self.chflags = []
        self.fail = set()
        self.n = 0

    def _stub_store(self):
        """The slice of the APFS partition the plan created (the entry that was not in the base table)."""
        base = {e.unique for e in F.gpt().entries}
        for e in self.disk.g.entries:
            if e.type_guid == F.G.T_APFS and e.unique not in base:
                return self.disk._dev(e)
        return None

    def container(self):
        st = self._stub_store()
        if st is None:
            return None
        if not self.vols and "no-default-volume" not in self.fail:
            self.vols.append(dict(dev="disk9s1", name="OpenBoot", roles=[], group="", uuid=str(uuid.uuid4()).upper(), used=5_000_000))
        return {"ContainerReference": "disk9", "DesignatedPhysicalStore": st, "CapacityCeiling": 2_000_000_000, "CapacityFree": 1_000_000_000,
                "Volumes": [{"DeviceIdentifier": v["dev"], "Name": v["name"], "Roles": v["roles"], "APFSVolumeGroupID": v["group"],
                             "APFSVolumeUUID": v["uuid"], "CapacityInUse": v["used"]} for v in self.vols]}

    def vol(self, dev):
        return next((v for v in self.vols if v["dev"] == dev), None)

    def path(self, v):
        p = os.path.join(self.root, "vol-" + v["dev"])
        os.makedirs(p, exist_ok=True)
        return p

    def __call__(self, argv, capture_output=False, **kw):
        argv = tuple(argv)
        ok = SimpleNamespace(returncode=0, stdout=b"")
        bad = SimpleNamespace(returncode=1, stdout=b"")
        if argv[:4] == ("diskutil", "apfs", "list", "-plist"):
            c = self.container()
            conts = plistlib.loads(apfs_plist(MAC))["Containers"] + ([c] if c else [])
            if len(argv) == 5:
                conts = [x for x in conts if x["ContainerReference"] == argv[4]]
            return SimpleNamespace(returncode=0, stdout=cont_plist(conts))
        if argv[:3] == ("diskutil", "apfs", "changeVolumeRole"):
            self.calls.append(argv)
            self.vol(argv[3])["roles"] = [stub.ROLE_NAMES[argv[4]]]
            return ok
        if argv[:2] == ("diskutil", "rename"):
            self.calls.append(argv)
            self.vol(argv[2])["name"] = argv[3]
            return ok
        if argv[:3] == ("diskutil", "apfs", "addVolume"):
            self.calls.append(argv)
            if "addvolume" in self.fail:
                return bad
            self.n += 1
            v = dict(dev="disk9s%d" % (10 + self.n), name=argv[5], roles=[stub.ROLE_NAMES[argv[7]]], group="", uuid=str(uuid.uuid4()).upper(), used=1)
            if "-groupWith" in argv:
                peer = self.vol(argv[argv.index("-groupWith") + 1])
                peer["group"] = v["group"] = peer["uuid"]
            self.vols.append(v)
            return ok
        if argv[:3] == ("diskutil", "info", "-plist") and self.vol(argv[3]):
            v = self.vol(argv[3])
            d = {"DeviceIdentifier": v["dev"], "MountPoint": self.path(v), "VolumeUUID": v["uuid"]}
            if v["group"]:
                d["APFSVolumeGroupID"] = v["group"]
            return SimpleNamespace(returncode=0, stdout=plistlib.dumps(d))
        if argv[:2] == ("diskutil", "mount"):
            return ok
        if argv[0] == "chflags":
            self.chflags.append(argv)
            return ok
        return self.base(argv, capture_output=capture_output, **kw)


class Flow(T1.Base):
    """main.main with the real hooks; the disk commands go to the fake disk, the volume commands to FakeMac."""

    def setUp(self):
        super().setUp()
        self.rel = os.path.join(self.tmp.name, "release")
        self.bundle_dir = os.path.join(self.tmp.name, "bundle")
        self.pre = os.path.join(self.tmp.name, "preboot")
        self.esp = os.path.join(self.tmp.name, "esp")
        self.work = os.path.join(self.tmp.name, "work")
        for d in (self.rel, self.esp, os.path.join(self.pre, VG_MAC, "var", "db")):
            os.makedirs(d)
        with open(os.path.join(self.pre, VG_MAC, "var", "db", "AdminUserRecoveryInfo.plist"), "wb") as f:
            f.write(plistlib.dumps({"user": {"UserName": "user", "GeneratedUID": "X"}}))
        with open(os.path.join(self.rel, "openboot.bin"), "wb") as f:
            f.write(release_object())
        devs = [dict(TS.devices()[0], model="Mac17,8")]
        man = {"devices": devs, "firmware_allow": TS.ALLOW, "secureboot_keyset": KEYSET}
        with open(os.path.join(self.rel, "manifest.json"), "w") as f:
            json.dump(man, f)
        self.disk = F.FakeDisk(F.gpt())
        self.mac = FakeMac(self.tmp.name, self.disk, Runner(T1.table({("sw_vers", "-productVersionExtra"): b"26.3\n"})))
        self.nv = []
        self.esp_ops = TW.FakeOps(self.esp)
        files = dict(TS.FILES, **{"BuildManifest.plist": plistlib.dumps(TS.build_manifest(0x6050, 0x0C))})
        self.transport = TS.FakeTransport(TS.make_zip(files))

    def make_runner(self):
        disk, mac = self.disk, self.mac

        def run(argv, **kw):
            argv = tuple(argv)
            if argv[:3] == ("diskutil", "apfs", "resizeContainer") and argv[4] == "limits":
                return SimpleNamespace(returncode=0, stdout=plistlib.dumps(
                    {"CurrentSize": 122_880_000_000, "MinimumSizePreferred": 30_000_000_000, "MaximumSize": 200_000_000_000}))
            if argv[:4] == ("diskutil", "info", "-plist", "disk0s2"):
                return SimpleNamespace(returncode=0, stdout=plistlib.dumps({"DiskUUID": str(uuid.UUID(bytes_le=F.G.uid(11))).upper()}))
            if argv[0] == "nvram" and argv[1] != "-p":
                self.nv.append(argv)
                return SimpleNamespace(returncode=0 if "=" in argv[1] else 1, stdout=b"")  # a write works, a read finds nothing
            if argv[0] == "newfs_msdos" or argv[:2] == ("diskutil", "addPartition") or argv[:3] == ("diskutil", "apfs", "resizeContainer") \
                    or (argv[:3] == ("diskutil", "info", "-plist") and len(argv[3]) == 36):
                return disk(argv, **kw)
            return mac(argv, **kw)
        return run

    def go(self, extra=(), sealer=None, stub_only=True, **ctx):
        run = self.make_runner()
        mi = TS.si("26.3", "Mac17,8")
        args = (["--stub-only"] if stub_only else []) + ["--no-log", "--device", os.path.join(T1.ROOT, "devices", "t6050", "j716s.toml"), "--state", self.state,
                "--backup-dir", self.bdir, "--local", self.rel, "--stop-before-handoff"] + list(extra)
        ca = dict(board=BOARD, ops=stub.MacOps(run, fsctl=lambda p, v: self.mac.bootable.append(p)), esp_ops=self.esp_ops, transport=self.transport,
                  preboot=self.pre, repair_dir=os.path.join(self.tmp.name, "repair"), work_dir=self.work,
                  read_gpt=lambda: self.disk.read_gpt())
        ca.update(ctx)
        self.handoffs = []
        return obmain.main(args, run=run, ask=lambda _: "install", out=self.out.append, env={}, ctx_args=ca,
                           handoff_fn=lambda *a, **k: (self.handoffs.append(a[0]), 0)[1])

    def text(self):
        return "\n".join(self.out)


class HappyPath(Flow):
    def test_full_stage_1_with_the_real_hooks(self):
        # the bundle is fetched through the injected transport from the manifest's pinned build
        rc = self.go()
        self.assertEqual(rc, 0, self.text())
        st = state.load(self.state)
        for stage in state.STAGES:
            self.assertTrue(st.get(stage), stage)
        vgid = st["install"]["vgid"]
        self.assertEqual(st["stub"]["vgid"], vgid)
        # D/S/B/R exist, the default volume became Data, S is grouped with it
        roles = sorted(r for v in self.mac.vols for r in v["roles"])
        self.assertEqual(roles, ["Data", "Preboot", "Recovery", "System"])
        self.assertEqual(len(self.mac.vols), 4)
        d = [v for v in self.mac.vols if v["roles"] == ["Data"]][0]
        self.assertEqual(d["name"], "OpenBoot - Data")
        self.assertTrue(any(c[:3] == ("diskutil", "apfs", "changeVolumeRole") for c in self.mac.calls))
        # chflags schg on AdminUserRecoveryInfo.plist only, VolBootable on the System volume
        self.assertEqual(len(self.mac.chflags), 1)
        self.assertTrue(self.mac.chflags[0][-1].endswith(os.path.join(vgid, "var", "db", "AdminUserRecoveryInfo.plist")))
        self.assertEqual(len(self.mac.bootable), 1)
        # the sealed object is staged on the System volume, step2.sh carries its digests
        sysvol = [v for v in self.mac.vols if v["roles"] == ["System"]][0]
        sp = self.mac.path(sysvol)
        obj = os.path.join(sp, "OpenBoot", step2gen.OBJ)
        md5, _ = step2gen.check_object(obj)
        self.assertEqual(md5, st["object_md5"])
        s2 = open(os.path.join(sp, "Finish Installation.app", "Contents", "Resources", "step2.sh")).read()
        self.assertIn(md5, s2)
        self.assertIn(vgid.upper(), s2)
        # the slot in the staged object is the real VGID and window of the new install, v2 with the pinned N1
        slot = accept.read_slot(obj)
        self.assertEqual(accept._guid(slot["vgid"]).upper(), vgid.upper())
        self.assertEqual(slot["version"], 2)
        self.assertTrue(slot["n1_size"] > 0)
        # ESP: digest-named N1 file and the install record; no nvram dump on the Windows-writable ESP
        fw = os.listdir(os.path.join(self.esp, "EFI", "OpenBoot", "fw"))
        self.assertEqual(len(fw), 1)
        self.assertEqual(fw[0], "n1-%s.bin" % slot["n1_sha256"].hex()[:16])
        inst = sorted(os.listdir(os.path.join(self.esp, "EFI", "OpenBoot", "install")))
        self.assertIn("seal.json", inst)
        self.assertNotIn("backup-nvram.txt", inst)
        self.assertTrue(any(n.startswith("backup-gpt-head") for n in inst))
        # NVRAM defaults written (only install) and recorded for `remove`
        writes = [a for a in self.nv if len(a) == 2 and "=" in a[1]]
        self.assertEqual([a[1].split(":", 1)[1] for a in writes], ["ob-default=internal", "ob-autoboot=0"])
        self.assertEqual(sorted(st["install"]["nvram_set"]), ["ob-autoboot", "ob-default"])
        with open(os.path.join(self.work, "seal.json")) as f:
            seal = json.load(f)
        self.assertEqual(seal["nvram"], {"ob-autoboot": "0", "ob-default": "internal"})
        self.assertEqual(seal["keyset_line"], "sb: keyset " + KEYSET)
        self.assertEqual(seal["vgid"], vgid.upper())
        # firmware does not stay in the work directory
        self.assertFalse(os.path.exists(os.path.join(self.work, "fw")))
        # ready for the hand-off
        self.assertTrue(st["ready_for_handoff"])

    def test_resume_after_a_crash_in_winprep_does_not_rebuild_or_reseal(self):
        orig = hk.winprep.run
        calls = []

        def boom(*a, **k):
            calls.append(1)
            raise hk.winprep.WinprepError("simulated failure")
        hk.winprep.run = boom
        try:
            rc = self.go()
        finally:
            hk.winprep.run = orig
        self.assertEqual(rc, 4, self.text())
        self.assertIn("STOPPED at ob:winprep", self.text())
        st = state.load(self.state)
        self.assertTrue(st["stub_built"] and st["slot_filled"] and not st.get("esp_prepared"))
        n_vols, md5 = len(self.mac.vols), json.load(open(os.path.join(self.work, "seal.json")))["md5"]
        self.out.clear()
        rc = self.go()
        self.assertEqual(rc, 0, self.text())
        self.assertEqual(len(self.mac.vols), n_vols)  # no second stub
        self.assertEqual(json.load(open(os.path.join(self.work, "seal.json")))["md5"], md5)  # not sealed again
        self.assertIn("already built", self.text())
        self.assertIn("already sealed", self.text())


class Shrink(Flow):
    def test_shrink_then_stub_esp_and_windows_area_then_the_rest(self):
        rc = self.go(["--shrink-to", "40GB"], stub_only=False)
        self.assertEqual(rc, 0, self.text())
        t = self.text()
        self.assertIn("shrink: shrink the macOS container disk3", t)
        self.assertIn("plan: shrink the macOS container: last LBA 30000000 ->", t)
        self.assertEqual(self.disk.log[[i for i, a in enumerate(self.disk.log) if a[:3] == ("diskutil", "apfs", "resizeContainer")][0]][4][-1], "B")
        st = state.load(self.state)
        self.assertEqual(sorted(st["partition"]["created"]), ["basic", "esp", "msr", "stub", "winre"])
        rz = st["partition"]["plan"]["resize"]
        self.assertEqual(rz["old_last"], 30_000_000)
        # exact bytes, 4096-byte LBAs, rounded up to 1 MiB: the new container is a whole number of MiB
        self.assertEqual((rz["new_last"] - 128_006 + 1) * 4096 % (1 << 20), 0)
        self.assertGreaterEqual((rz["new_last"] - 128_006 + 1) * 4096, 40_000_000_000)
        self.assertEqual(len(st["install"]["windows_guids"]), 3)
        self.assertTrue(st["step2_written"])

    def test_below_the_minimum_refused_before_anything(self):
        rc = self.go(["--shrink-to", "10GB"], stub_only=False)
        self.assertEqual(rc, 2, self.text())
        self.assertIn("below the smallest size", self.text())
        self.assertEqual(self.disk.writes, 0)

    def test_not_a_shrink_refused(self):
        rc = self.go(["--shrink-to", "500GB"], stub_only=False)
        self.assertEqual(rc, 2)
        self.assertIn("does not shrink", self.text())

    def test_bad_size_text_refused(self):
        rc = self.go(["--shrink-to", "lots"], stub_only=False)
        self.assertEqual(rc, 2)
        self.assertIn("give a size such as", self.text())

    def test_shrink_with_stub_only_refused(self):
        rc = self.go(["--shrink-to", "40GB"])
        self.assertEqual(rc, 2)
        self.assertEqual(self.disk.writes, 0)

    def test_shrink_plan_is_persisted_before_the_first_command(self):
        self.disk.stop_at_write = 0  # the first write command is interrupted before it runs
        rc = self.go(["--shrink-to", "40GB"], stub_only=False)
        self.assertEqual(rc, 6, self.text())
        self.assertEqual(self.disk.writes, 0)
        p = state.load(self.state)["partition"]
        self.assertEqual(p["status"], "applying")
        self.assertEqual(p["plan"]["resize"]["old_last"], 30_000_000)
        self.assertEqual(p["plan"]["steps"][0][1], "resize")


class Refusals(Flow):
    def refused(self, needle, extra=(), **ctx):
        rc = self.go(extra, **ctx)
        self.assertEqual(rc, 2, self.text())
        self.assertIn(needle, self.text())
        self.assertIn("nothing was written", self.text())
        self.assertEqual(self.disk.writes, 0)
        self.assertFalse(os.path.exists(self.state))
        self.assertFalse(os.path.exists(self.bdir))

    def test_no_release_dir(self):
        os.remove(os.path.join(self.rel, "openboot.bin"))
        self.refused("openboot.bin is not readable")

    def test_object_with_a_filled_slot_refused(self):
        b = bytearray(release_object())
        b[accept.OBJECT_SLOT_OFF + 5] = 1
        with open(os.path.join(self.rel, "openboot.bin"), "wb") as f:
            f.write(b)
        self.refused("slot region is not all zero")

    def test_wrong_size_refused(self):
        with open(os.path.join(self.rel, "openboot.bin"), "wb") as f:
            f.write(b"x" * 100)
        self.refused("expected %d" % step2gen.KC_SIZE)

    def test_unknown_keyset_refused(self):
        man = json.load(open(os.path.join(self.rel, "manifest.json")))
        del man["secureboot_keyset"]
        json.dump(man, open(os.path.join(self.rel, "manifest.json"), "w"))
        self.refused("key-set id is unknown")

    def test_keyset_flag_replaces_the_missing_manifest_field(self):
        man = json.load(open(os.path.join(self.rel, "manifest.json")))
        del man["secureboot_keyset"]
        json.dump(man, open(os.path.join(self.rel, "manifest.json"), "w"))
        self.assertEqual(self.go(["--keyset", "from-flag"]), 0, self.text())

    def test_firmware_not_on_the_allow_list_refused(self):
        man = json.load(open(os.path.join(self.rel, "manifest.json")))
        man["firmware_allow"] = {TS.BUILD: {"tp-src-sha256": ["0" * 64], "n1-src-sha256": ["0" * 64]}}
        json.dump(man, open(os.path.join(self.rel, "manifest.json"), "w"))
        self.refused("pinned restore bundle is not available")

    def test_console_user_not_an_admin_of_the_stub_refused(self):
        with open(os.path.join(self.pre, VG_MAC, "var", "db", "AdminUserRecoveryInfo.plist"), "wb") as f:
            f.write(plistlib.dumps({"someone": {"UserName": "someone"}}))
        self.refused("not among the admin users")

    def test_bundle_unreachable_refused(self):
        self.refused("pinned restore bundle is not available", transport=TS.FakeTransport(TS.make_zip(), fail_after=0))


class Modes(Flow):
    def test_no_backup_needs_the_loud_words(self):
        asked = []
        run = self.make_runner()

        def ask(p):
            asked.append(p)
            return "install" if "install" in p else "yes"
        rc = obmain.main(["--stub-only", "--no-log", "--device", os.path.join(T1.ROOT, "devices", "t6050", "j716s.toml"), "--state", self.state,
                          "--backup-dir", self.bdir, "--local", self.rel, "--no-backup"], run=run, ask=ask, out=self.out.append, env={},
                         ctx_args=dict(board=BOARD, preboot=self.pre, work_dir=self.work, read_gpt=lambda: self.disk.read_gpt()))
        self.assertEqual(rc, 1, self.text())
        self.assertIn("I HAVE NO BACKUP", asked[-1])
        self.assertEqual(self.disk.writes, 0)
        self.assertFalse(os.path.exists(self.bdir))

    def test_no_backup_confirmed_skips_the_backup_and_runs(self):
        def ask(p):
            return "I HAVE NO BACKUP" if "NO BACKUP" in p else "install"
        run = self.make_runner()
        ca = dict(board=BOARD, ops=stub.MacOps(run, fsctl=lambda p, v: None), esp_ops=self.esp_ops, transport=self.transport, preboot=self.pre,
                  repair_dir=os.path.join(self.tmp.name, "repair"), work_dir=self.work, read_gpt=lambda: self.disk.read_gpt())
        rc = obmain.main(["--stub-only", "--no-log", "--device", os.path.join(T1.ROOT, "devices", "t6050", "j716s.toml"), "--state", self.state,
                          "--backup-dir", self.bdir, "--local", self.rel, "--no-backup", "--stop-before-handoff"], run=run, ask=ask,
                         out=self.out.append, env={}, ctx_args=ca)
        self.assertEqual(rc, 0, self.text())
        self.assertFalse(os.path.exists(self.bdir))
        st = state.load(self.state)
        self.assertEqual(st["backup"], {"skipped": True, "verified": False})
        self.assertIn("no backup taken", self.text())
        # the ESP gets no backup files
        inst = os.listdir(os.path.join(self.esp, "EFI", "OpenBoot", "install"))
        self.assertEqual(inst, ["seal.json"])

    def test_backup_ack_is_accepted_and_ignored(self):
        self.assertEqual(self.go(["--backup-ack"]), 0, self.text())
        self.assertTrue(state.load(self.state)["backup"]["verified"])

    def test_preview_prints_the_commands_before_the_typed_word(self):
        rc = obmain.main(["--stub-only", "--no-log", "--device", os.path.join(T1.ROOT, "devices", "t6050", "j716s.toml"), "--state", self.state,
                          "--backup-dir", self.bdir, "--local", self.rel], run=self.make_runner(), ask=lambda _: "no", out=self.out.append, env={},
                         ctx_args=dict(board=BOARD, read_gpt=lambda: self.disk.read_gpt()))
        self.assertEqual(rc, 1)
        t = self.text()
        self.assertIn("plan: step add-stub", t)
        self.assertIn("plan: step add-esp", t)
        self.assertIn("prediction:", t)
        self.assertEqual(self.disk.writes, 0)


if __name__ == "__main__":
    unittest.main()
