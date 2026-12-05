# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""IC2 host tests: the in-container stub group. `local_source.member_list` (digests, no copies), `stub.build_system` (D and S only, by
VolumeUUID set difference, nothing under Preboot or Recovery), the hooks' container branch (record shape, resume, refusals) and the
1TR kit writer. Synthetic data only; the shared Preboot and Recovery are directories that are made read-only where it matters."""
import contextlib
import hashlib
import json
import os
import plistlib
import stat
import sys
import tempfile
import unittest
import uuid
from types import SimpleNamespace

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tools", "obinstall", "src"))
sys.path.insert(0, HERE)

import fillgen  # noqa: E402
import hooks as hk  # noqa: E402
import local_source as LS  # noqa: E402
import osenum  # noqa: E402
import partition  # noqa: E402
import remove  # noqa: E402
import state  # noqa: E402
import stub  # noqa: E402
import test_hooks_adopt as THA  # noqa: E402
import test_local_source as TL  # noqa: E402
import test_stub as TS  # noqa: E402
from fakes import gptfake as F  # noqa: E402

CONT = "disk9"
RUN_VG = TL.VG                           # the running macOS group (its Preboot is the Tree's)
LEG_VG = "CCCCCCCC-0000-4000-8000-000000000003"
KCSUB = THA.KCSUB


def rd(path, mode="r"):
    with open(path, mode) as f:
        return f.read()


def wr(path, data, mode=None):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb" if isinstance(data, bytes) else "w") as f:
        f.write(data)


def tree_snapshot(root):
    out = {}
    for r, ds, fs in os.walk(root):
        for n in ds + fs:
            p = os.path.join(r, n)
            rel = os.path.relpath(p, root)
            if os.path.islink(p):
                out[rel] = ("l", os.readlink(p))
            elif os.path.isdir(p):
                out[rel] = ("d",)
            else:
                out[rel] = ("f", hashlib.md5(rd(p, "rb")).hexdigest())
    return out


class MemberList(TL.Base):
    def setUp(self):
        super().setUp()
        self.out = os.path.join(self.tmp.name, "list")
        wr(os.path.join(self.t.vg, "restore", "apticket.j999ap.0123456789.im4m"), b"per-group ticket", "w")
        wr(os.path.join(self.t.vg, "var/db/AdminUserRecoveryInfo.plist"), "secret admin content")

    def ml(self, **kw):
        a = dict(vgid=TL.VG, preboot=self.t.pre, recovery_dir=self.t.rec, bootcaches=self.t.bootcaches, out=self.out, chip_id=TL.CHIP,
                 board_id=TL.BOARD, board="j999", running_build=TL.BUILD, love="26.3.1.2.3,0", nsih=TL.NSIH)
        a.update(kw)
        return LS.member_list(**a)

    def test_ticket_is_required_and_must_belong_to_the_build(self):
        os.unlink(self.t.path("apticket.j999ap.im4m"))
        self.refuses("local-source-ticket", self.ml)
        wr(self.t.path("apticket.j999ap.im4m"), TL.ticket_bytes(drop="KernelCache"))     # a ticket of another build: a trusted digest missing
        self.refuses("local-source-ticket", self.ml, out=self.out + "b")
        wr(self.t.path("apticket.j999ap.im4m"), b"not a ticket")
        self.refuses("local-source-ticket", self.ml, out=self.out + "c")
        wr(self.t.path("apticket.j999ap.im4m"), b"")
        self.refuses("local-source-ticket", self.ml, out=self.out + "d")
        os.unlink(self.t.path("apticket.j999ap.im4m"))
        wr(self.t.path("apticket.j999ap.0123456789.im4m"), TL.ticket_bytes())              # the per-install one is never a substitute
        self.refuses("local-source-ticket", self.ml, out=self.out + "e")

    def test_digests_match_hashlib_and_nothing_large_is_copied(self):
        rec = self.ml()
        self.assertEqual(rec["placement"], "container")
        self.assertEqual(rec["source"], "local:" + TL.VG)
        d = rec["member_digests"]["kernelcache.release.t1"]
        self.assertEqual(d, {"size": 200, "md5": hashlib.md5(b"kc" * 100).hexdigest(), "sha256": hashlib.sha256(b"kc" * 100).hexdigest()})
        self.assertEqual(rec["base"]["md5"], hashlib.md5(b"BASE" * 100).hexdigest())
        self.assertEqual(rec["base"]["src"], "usr/standalone/firmware/arm64eBaseSystem.dmg")
        self.assertEqual(sorted(os.listdir(self.out)), ["BuildManifest.plist", "RestoreVersion.plist", "SystemVersion.plist", "stub-bundle.json", "usr"])
        self.assertFalse(os.path.exists(os.path.join(self.out, "kernelcache.release.t1")))
        self.assertFalse(os.path.exists(os.path.join(self.out, "BaseSystem")))

    def test_only_the_boards_global_ticket_is_listed_and_admin_content_is_not_recorded(self):
        rec = self.ml()
        self.assertEqual([k for k in rec["member_digests"] if "apticket" in k], ["apticket.j999ap.im4m"])   # not the per-install one, nor other boards'
        self.assertNotIn("BuildManifest.plist", rec["member_digests"])
        self.assertEqual(rec["ticket"]["rel"], "apticket.j999ap.im4m")
        self.assertGreaterEqual(rec["ticket"]["hit"], rec["ticket"]["need"])
        wr(os.path.join(self.t.vg, "restore", "apticket.j123ap.im4m"), TL.ticket_bytes())
        self.assertEqual([k for k in self.ml(out=self.out + "2")["member_digests"] if "apticket" in k], ["apticket.j999ap.im4m"])
        self.assertEqual(rec["admin"]["md5"], hashlib.md5(b"secret admin content").hexdigest())
        self.assertNotIn("secret", json.dumps(rec))
        for root, _, files in os.walk(self.out):
            for f in files:
                self.assertNotIn(b"secret admin", rd(os.path.join(root, f), "rb"))
        self.assertEqual(rec["bm_md5"], hashlib.md5(rd(self.t.path("BuildManifest.plist"), "rb")).hexdigest())

    def test_refuses_names_the_fill_list_cannot_carry(self):
        for bad in ("tab\tname", "new\nline", "x.part"):
            self.setUp()
            wr(self.t.path(bad), b"x")
            self.refuses("local-source-member-name", self.ml)

    def test_refuses_a_non_empty_output_and_a_missing_admin_plist(self):
        os.makedirs(self.out)
        wr(os.path.join(self.out, "x"), "y")
        self.refuses("local-source-output", self.ml)
        os.remove(os.path.join(self.out, "x"))
        os.remove(os.path.join(self.t.vg, "var/db/AdminUserRecoveryInfo.plist"))
        self.refuses("local-source-incomplete", self.ml)

    def test_is_read_only_on_the_source(self):
        before = tree_snapshot(self.t.pre)
        self.ml()
        self.assertEqual(before, tree_snapshot(self.t.pre))

    def test_cli(self):
        rc = LS.main(["--member-list", self.out, "--vgid", TL.VG, "--preboot", self.t.pre, "--recovery", self.t.rec,
                      "--bootcaches", self.t.bootcaches, "--chip", hex(TL.CHIP), "--board-id", hex(TL.BOARD), "--board", "j999",
                      "--running-build", TL.BUILD, "--love", "26.3.1.2.3,0", "--nsih", TL.NSIH])
        self.assertEqual(rc, 0)
        self.assertTrue(os.path.isfile(os.path.join(self.out, "stub-bundle.json")))


class ContainerOps:
    """stub.MacOps stand-in for the running container `disk9` (Macintosh HD group, the shared Preboot and Recovery, the legacy group):
    new volumes get a VolumeUUID and a directory; Preboot and Recovery are directories under `root` that nothing may write."""

    def __init__(self, root):
        self.root = root
        self.vols = []
        self.calls = []
        self.bootable = []
        self.n = 0
        for dev, name, roles, group in (("disk9s1", "Macintosh HD", ["System"], RUN_VG), ("disk9s2", "Preboot", ["Preboot"], ""),
                                        ("disk9s3", "Recovery", ["Recovery"], ""), ("disk9s7", "Macintosh HD - Data", ["Data"], RUN_VG),
                                        ("disk9s8", "m1n1boot", ["System"], LEG_VG)):
            self.vols.append(dict(dev=dev, name=name, roles=roles, group=group, uuid=str(uuid.uuid4()).upper()))

    def container_volumes(self, container):
        return [{"DeviceIdentifier": v["dev"], "Name": v["name"], "Roles": v["roles"], "APFSVolumeGroupID": v["group"],
                 "APFSVolumeUUID": v["uuid"]} for v in self.vols]

    def add_volume(self, container, name, role, group_with=None):
        self.calls.append((container, name, role, group_with))
        self.n += 1
        v = dict(dev="disk9s%d" % (20 + self.n), name=name, roles=[stub.role_name(role)], group="", uuid=str(uuid.uuid4()).upper())
        if group_with:
            peer = next(x for x in self.vols if x["dev"] == group_with)
            v["group"] = peer["group"] = peer["uuid"]
        self.vols.append(v)
        return self.volume(v["dev"])

    def volume(self, dev):
        v = next(x for x in self.vols if x["dev"] == dev)
        p = os.path.join(self.root, "vol-" + dev)
        os.makedirs(p, exist_ok=True)
        return stub.Vol(dev, v["group"], p, v["uuid"])

    def role_volume_uuid(self, container, role):
        return next(v["uuid"] for v in self.vols if role in v["roles"])

    def set_bootable(self, path):
        self.bootable.append(path)

    def immutable(self, path):
        raise AssertionError("the container branch must not set schg")

    def run(self, argv, capture_output=False, **kw):
        argv = tuple(argv)
        if argv[:4] == ("diskutil", "apfs", "list", "-plist"):
            vols = [{"DeviceIdentifier": v["dev"], "Name": v["name"], "Roles": v["roles"], "APFSVolumeGroupID": v["group"],
                     "APFSVolumeUUID": v["uuid"]} for v in self.vols]
            return SimpleNamespace(returncode=0, stdout=plistlib.dumps({"Containers": [
                {"ContainerReference": CONT, "DesignatedPhysicalStore": "disk0s2", "CapacityCeiling": 1, "CapacityFree": 1, "Volumes": vols}]}))
        return SimpleNamespace(returncode=1, stdout=b"")


def admin_plist():
    return plistlib.dumps({"alice": {"UserName": "alice"}})


class Base(unittest.TestCase):
    """A running group's Preboot tree (test_local_source.Tree), its member list, a fake container."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.t = TL.Tree(self.tmp.name)
        self.admin = admin_plist()
        wr(os.path.join(self.t.vg, "var/db/AdminUserRecoveryInfo.plist"), self.admin, "wb")
        self.list = os.path.join(self.tmp.name, "list")
        self.rec = LS.member_list(TL.VG, self.t.pre, self.t.rec, self.t.bootcaches, self.list, TL.CHIP, TL.BOARD, "j999", TL.BUILD, "26.3.1.2.3,0", TL.NSIH)
        self.ops = ContainerOps(os.path.join(self.tmp.name, "vols"))
        self.out = []
        # the installed legacy object (what the kit pins by md5) in the same Preboot
        self.kc = os.path.join(self.t.pre, LEG_VG, KCSUB, "kernelcache.custom.1A2B3C4D5E")
        wr(self.kc, b"legacy installed object", "wb")

    def ro(self, path):
        """Make a tree read-only: any write by the code under test fails with EACCES (skipped when running as root)."""
        for r, ds, fs in os.walk(path):
            for n in ds + fs:
                p = os.path.join(r, n)
                if not os.path.islink(p):
                    os.chmod(p, stat.S_IMODE(os.lstat(p).st_mode) & ~0o222)
        os.chmod(path, 0o555)

    def build_system(self, **kw):
        a = dict(container=CONT, bundle=self.list, admin=stub.AdminInfo("alice", self.admin), ops=self.ops, out=self.out.append,
                 chip_id=TL.CHIP, board_id=TL.BOARD, forbid_groups=[RUN_VG, LEG_VG])
        a.update(kw)
        return stub.build_system(**a)


class BuildSystem(Base):
    def test_only_data_and_system_are_created_by_volume_uuid(self):
        s = self.build_system()
        self.assertEqual([(c[1], c[2]) for c in self.ops.calls], [("OpenBoot - Data", "D"), ("OpenBoot", "S")])
        self.assertEqual(self.ops.calls[1][3], "disk9s21")      # grouped with the new Data volume
        self.assertEqual({v["roles"][0] for v in self.ops.vols[5:]}, {"Data", "System"})
        self.assertTrue(stub.GUID_RE.match(s.vgid))
        self.assertEqual(s.vgid, s.data_uuid)                  # a new group's id is the Data volume's UUID
        self.assertEqual(len(s.system_uuid), 36)

    def test_nothing_is_written_under_preboot_or_recovery(self):
        pre = os.path.join(self.tmp.name, "fakepre")
        os.makedirs(os.path.join(pre, RUN_VG))
        wr(os.path.join(pre, RUN_VG, "restore/x"), "x")
        before = tree_snapshot(self.t.pre)
        self.ro(self.t.pre)
        self.ro(self.t.rec)
        try:
            self.build_system()
        finally:
            for r, ds, fs in os.walk(self.t.pre):
                os.chmod(r, 0o755)
        self.assertEqual(before, tree_snapshot(self.t.pre))
        self.assertFalse(any(c[2] in ("B", "R") for c in self.ops.calls))

    def test_system_content_equals_what_stub_build_writes(self):
        s = self.build_system(icon=b"icns", finish_app={"Contents/Info.plist": b"x", "Contents/Resources/step2.sh": b"#!/bin/sh\n"})
        got = tree_snapshot(self.ops.volume(s.system_dev).path)
        # the same bundle through the gap-placement builder (a fake with its own S/D/B/R directories)
        root2 = os.path.join(self.tmp.name, "gap")
        fo = TS.FakeOps(root2, group="AAAAAAAA-1111-2222-3333-BBBBBBBBBBBB")
        gb = os.path.join(self.tmp.name, "gapbundle")
        for r, ds, fs in os.walk(self.list):
            for f in fs:
                rel = os.path.relpath(os.path.join(r, f), self.list)
                wr(os.path.join(gb, rel), rd(os.path.join(r, f), "rb"), "wb")
        wr(os.path.join(gb, "BaseSystem/arm64eBaseSystem.dmg"), b"b", "wb")
        with open(os.path.join(gb, "stub-bundle.json")) as f:
            rec = json.load(f)
        rec["members"] = {"BaseSystem/arm64eBaseSystem.dmg": "x"}
        wr(os.path.join(gb, "stub-bundle.json"), json.dumps(rec))
        stub.build("disk8", gb, stub.AdminInfo("alice", self.admin), fo, out=lambda *_: None, icon=b"icns", chip_id=TL.CHIP, board_id=TL.BOARD,
                   finish_app={"Contents/Info.plist": b"x", "Contents/Resources/step2.sh": b"#!/bin/sh\n"})
        want = tree_snapshot(os.path.join(root2, "S"))
        link = "restore"
        self.assertEqual(got.pop(link)[0], "l")
        want.pop(link)
        # bootcaches.plist names each group's own restore directory (the VGIDs differ here): compare it apart, then the rest
        bcrel = "usr/standalone/bootcaches.plist"
        for tree, vg in ((got, s.vgid), (want, "AAAAAAAA-1111-2222-3333-BBBBBBBBBBBB")):
            tree.pop(bcrel)
            self.assertEqual(plistlib.loads(rd(os.path.join(os.path.join(root2, "S") if tree is want else self.ops.volume(s.system_dev).path, bcrel), "rb"))
                             ["bless2"]["RestoreBundlePath"], "/System/Volumes/Preboot/%s/restore" % vg.upper())
        self.assertEqual(got, want)
        self.assertEqual(os.readlink(os.path.join(self.ops.volume(s.system_dev).path, link)),
                         "%s/%s/restore" % (stub.PREBOOT_MACOS, s.vgid))
        self.assertEqual(os.listdir(os.path.join(self.ops.volume(s.data_dev).path)), ["private"])

    def test_data_volume_gets_private_var_db_dslocal_at_its_mount_point_as_it_is_after_the_group_exists(self):
        # measured on the M5: the stub's Data volume was empty. Adding S with -groupWith may remount D, so the mount point read when D was
        # created can be stale: dslocal is created at the mount point read again after S exists, and is checked there.
        class Moving(ContainerOps):
            def add_volume(self, container, name, role, group_with=None):
                v = super().add_volume(container, name, role, group_with)
                if role == "D":                       # the path D is created with ...
                    return stub.Vol(v.dev, v.group, os.path.join(self.root, "stale-" + v.dev), v.uuid)
                return v
        self.ops = Moving(os.path.join(self.tmp.name, "vols"))
        s = self.build_system()
        real = self.ops.volume(s.data_dev).path
        self.assertTrue(os.path.isdir(os.path.join(real, "private/var/db/dslocal")))
        self.assertFalse(os.path.exists(os.path.join(self.tmp.name, "vols", "stale-" + s.data_dev)))

    def test_a_data_volume_that_cannot_take_dslocal_refuses_instead_of_staying_empty(self):
        blocker = os.path.join(self.tmp.name, "blocker")
        wr(blocker, "a file where the mount point should be")

        class Lost(ContainerOps):
            def volume(self, dev):
                v = super().volume(dev)
                if "Data" in next(x for x in self.vols if x["dev"] == dev)["roles"] and dev.startswith("disk9s2"):
                    return stub.Vol(v.dev, v.group, blocker, v.uuid)
                return v
        self.ops = Lost(os.path.join(self.tmp.name, "vols"))
        with self.assertRaises(stub.StubError) as c:
            self.build_system()
        self.assertIn("dslocal", str(c.exception))

    def test_record_callback_order(self):
        ev = []
        self.build_system(record=lambda e, **kw: ev.append((e, kw.get("name") or kw.get("role"))))
        self.assertEqual(ev, [("creating", "OpenBoot - Data"), ("created", "D"), ("creating", "OpenBoot"), ("created", "S")])

    def test_refusals_before_anything_is_created(self):
        for name, kw in (("admin", dict(admin=stub.AdminInfo("mallory", self.admin))), ("name", dict(name="a/b")),
                         ("bundle", dict(bundle=os.path.join(self.tmp.name, "nowhere")))):
            with self.assertRaises(stub.StubError, msg=name):
                self.build_system(**kw)
        self.assertEqual(self.ops.calls, [])
        for nm, roles in (("OpenBoot", ["System"]), ("OpenBoot - Data", []), ("OpenBoot - Data", ["Data"])):   # a role-less leftover is not reused either
            self.ops.vols.append(dict(dev="disk9s30", name=nm, roles=roles, group="", uuid=str(uuid.uuid4()).upper()))
            with self.assertRaises(stub.StubError) as c:
                self.build_system()
            self.assertIn("already has a volume named", str(c.exception))
            self.assertEqual(self.ops.calls, [])
            self.ops.vols.pop()

    def test_group_equal_to_an_existing_one_refuses_after_recording(self):
        ev = []
        data_uuid = []
        orig = self.ops.add_volume

        def clash(container, name, role, group_with=None):
            v = orig(container, name, role, group_with)
            if role == "S":
                self.ops.vols[-1]["group"] = LEG_VG
                return stub.Vol(v.dev, LEG_VG, v.path, v.uuid)
            return v
        self.ops.add_volume = clash
        with self.assertRaises(stub.StubError) as c:
            self.build_system(record=lambda e, **kw: ev.append(e))
        self.assertIn("existing group", str(c.exception))
        self.assertEqual(ev, ["creating", "created", "creating", "created"])

    def test_a_volume_without_an_uuid_is_refused(self):
        orig = self.ops.add_volume
        def no_uuid(*a, **k):
            v = orig(*a, **k)
            return stub.Vol(v.dev, v.group, v.path)
        self.ops.add_volume = no_uuid
        with self.assertRaises(stub.StubError):
            self.build_system()

    def test_no_schg_in_the_container_branch(self):
        self.build_system()    # ContainerOps.immutable raises if it is called


class MacOpsSetDifference(unittest.TestCase):
    """The real MacOps.add_volume with a fake `diskutil`: the new volume is the VolumeUUID set difference."""

    def make(self, extra_new=False):
        self.vols = [dict(DeviceIdentifier="disk9s1", Name="Macintosh HD", Roles=["System"], APFSVolumeUUID="AAAAAAAA-0000-4000-8000-000000000001")]
        calls = []

        def run(argv, capture_output=False, **kw):
            argv = tuple(argv)
            calls.append(argv)
            if argv[:4] == ("diskutil", "apfs", "list", "-plist"):
                return SimpleNamespace(returncode=0, stdout=plistlib.dumps({"Containers": [{"ContainerReference": "disk9", "Volumes": self.vols}]}))
            if argv[:3] == ("diskutil", "apfs", "addVolume"):
                self.vols.append(dict(DeviceIdentifier="disk9s9", Name=argv[5], Roles=[stub.role_name(argv[7])], APFSVolumeUUID="CCCCCCCC-0000-4000-8000-000000000009"))
                if extra_new:
                    self.vols.append(dict(DeviceIdentifier="disk9s10", Name="other", Roles=[], APFSVolumeUUID="DDDDDDDD-0000-4000-8000-000000000010"))
                return SimpleNamespace(returncode=0, stdout=b"")
            if argv[:3] == ("diskutil", "info", "-plist"):
                return SimpleNamespace(returncode=0, stdout=plistlib.dumps({"MountPoint": "/x", "VolumeUUID": "CCCCCCCC-0000-4000-8000-000000000009", "APFSVolumeGroupID": "CCCCCCCC-0000-4000-8000-000000000009"}))
            return SimpleNamespace(returncode=1, stdout=b"")
        return stub.MacOps(run), calls

    def test_one_new_volume_is_found_and_its_uuid_returned(self):
        ops, _ = self.make()
        v = ops.add_volume("disk9", "OpenBoot - Data", "D")
        self.assertEqual(v.uuid, "CCCCCCCC-0000-4000-8000-000000000009")
        self.assertEqual(v.dev, "disk9s9")

    def test_two_new_volumes_refuse(self):
        ops, _ = self.make(extra_new=True)
        with self.assertRaises(stub.StubError) as c:
            ops.add_volume("disk9", "OpenBoot - Data", "D")
        self.assertIn("2 new volumes", str(c.exception))

    def test_role_volume_uuid(self):
        ops, _ = self.make()
        self.vols.append(dict(DeviceIdentifier="disk9s2", Name="Preboot", Roles=["Preboot"], APFSVolumeUUID="EEEEEEEE-0000-4000-8000-000000000002"))
        self.assertEqual(ops.role_volume_uuid("disk9", "Preboot"), "EEEEEEEE-0000-4000-8000-000000000002")
        with self.assertRaises(stub.StubError):
            ops.role_volume_uuid("disk9", "Recovery")


class Hooks(Base):
    def setUp(self):
        super().setUp()
        self.state = os.path.join(self.tmp.name, "state", "state.json")
        os.makedirs(os.path.dirname(self.state), mode=0o700)
        state.save(self.state, {"partition": {"status": "complete", "placement": "container", "container_ref": CONT, "plan": {}},
                                "partitioned": True})
        os.chmod(self.state, 0o600)
        slot = THA.source_slot()
        g = F.gpt()
        self.groups = [osenum.Group(RUN_VG, CONT, ("System", "Data"), "Macintosh HD", False, True, False, False),
                       osenum.Group(LEG_VG, CONT, ("System",), "m1n1boot", True, False, True, False, ("1a2b3c4d5e",))]
        si = TS.si("26.3", "Mac17,8")
        si = SimpleNamespace(**{**si.__dict__, "chosen_preboot_uuid": RUN_VG, "chip_id": TL.CHIP, "board_id": TL.BOARD})
        import obslot
        self.prep = hk.Prepared(b"obj", b"tp", b"n1", self.list, TL.BUILD, "26.3", stub.AdminInfo("alice", self.admin), "ks", {}, b"",
                                obslot.parse(slot), slot, None, "local:" + RUN_VG, None)
        self.ctx = hk.Ctx(run=self.ops.run, state_path=self.state, out=self.out.append, si=si, groups=self.groups, ops=self.ops,
                          prepared=self.prep, preboot=self.t.pre, adopt=LEG_VG, read_gpt=lambda: g, work_dir=os.path.join(self.tmp.name, "work"),
                          kit_test=True)

    def build(self):
        return hk.build_stub(self.ctx)(None)

    def test_record_has_the_container_shape_remove_accepts(self):
        s = self.build()
        inst = state.load(self.state)["install"]
        self.assertEqual(remove._container_record_problem(inst), "")
        for k in ("created", "stub_store_guid", "esp_guid", "log_guid", "windows_guids"):
            self.assertNotIn(k, inst)
        self.assertEqual(inst["placement"], "container")
        self.assertEqual(inst["container_ref"], CONT)
        self.assertEqual(inst["vgid"], s.vgid)
        self.assertEqual(inst["stub_volume_uuids"], [s.data_uuid, s.system_uuid])
        self.assertEqual(inst["adopted"]["from_vgid"], LEG_VG)
        self.assertNotIn("pending_volume", inst)
        self.assertNotIn("partial", inst)
        self.assertTrue(state.load(self.state)["stub_built"])

    def test_resume_creates_nothing_more(self):
        s = self.build()
        n = len(self.ops.calls)
        s2 = self.build()
        self.assertEqual(len(self.ops.calls), n)
        self.assertEqual((s2.vgid, s2.system_dev, s2.data_dev), (s.vgid, s.system_dev, s.data_dev))

    def test_a_half_made_group_blocks_a_second_run(self):
        def boom(container, name, role, group_with=None):
            if role == "S":
                raise stub.StubError("addVolume S failed")
            return orig(container, name, role, group_with)
        orig = self.ops.add_volume
        self.ops.add_volume = boom
        with self.assertRaises(hk.HookError):
            self.build()
        inst = state.load(self.state)["install"]
        self.assertEqual(len(inst["stub_volume_uuids"]), 1)           # Data recorded before the next command
        self.assertEqual(inst["pending_volume"], "OpenBoot")
        self.assertTrue(inst["partial"])                              # M6: remove can act on this record
        self.assertTrue(inst["adopted"]["from_vgid"])                 # known before the first addVolume
        self.assertNotIn("vgid", inst)
        self.ops.add_volume = orig
        n = len(self.ops.calls)
        with self.assertRaises(hk.HookError) as c:
            self.build()
        self.assertIn("without a complete group", str(c.exception))
        self.assertEqual(len(self.ops.calls), n)

    def test_needs_adopt_and_a_valid_container_ref(self):
        self.ctx.adopt = None
        with self.assertRaises(hk.HookError):
            self.build()
        self.assertEqual(self.ops.calls, [])
        st = state.load(self.state)
        st["partition"]["container_ref"] = "../etc"
        state.save(self.state, st)
        with self.assertRaises(hk.HookError):
            self.build()

    def test_gap_placement_is_untouched(self):
        self.assertIsNone(hk.container_placement({"status": "complete", "created": {}}))
        self.assertEqual(hk._stub_container(self.ctx, {"placement": "container", "container_ref": "disk3"}), "disk3")

    def test_seal_gets_no_created_partition_in_container_placement(self):
        self.build()
        state.mark(self.state, "stub_built")
        st = state.load(self.state)
        st["partition"]["plan"] = {"steps": [], "parts": [], "stub_gap": None, "area": [THA.F.AREA[0], THA.F.AREA[1]], "log": None, "resize": None,
                                   "before": {}, "warnings": []}
        state.save(self.state, st)
        seen = {}

        def spy(*a, **k):
            seen.update(k)
            raise hk.seal.SealError("stop here")
        orig = hk.seal.build_adopt
        hk.seal.build_adopt = spy
        try:
            with self.assertRaises(hk.HookError):
                hk.fill_slot(self.ctx)(None)
        finally:
            hk.seal.build_adopt = orig
        self.assertEqual(seen["expect_added"], [])

    # -- the kit ---------------------------------------------------------------------------------------------------------------------
    def kit(self):
        self.build()
        state.mark(self.state, "step2_written")
        return hk.write_1tr_kit_hook(self.ctx)(None)

    def test_kit_is_written_only_under_the_stub_system_volume(self):
        pre_before, rec_before = tree_snapshot(self.t.pre), tree_snapshot(self.t.rec)
        self.ro(self.t.pre)
        self.ro(self.t.rec)
        try:
            r = self.kit()
        finally:
            for rr, ds, fs in os.walk(self.t.pre):
                os.chmod(rr, 0o755)
        self.assertEqual(pre_before, tree_snapshot(self.t.pre))
        self.assertEqual(rec_before, tree_snapshot(self.t.rec))
        sysdir = self.ops.volume(state.load(self.state)["install"]["stub_system_uuid"] and "disk9s22").path
        self.assertEqual(r["kit"], os.path.join(sysdir, "OpenBoot", "1tr"))
        self.assertEqual(sorted(os.listdir(r["kit"])), ["BuildManifest.plist", "fill.list", "fill.sh", "kit.md5", "ob1tr.sh", "stub-bundle.json"])
        self.assertTrue(state.load(self.state)["kit_written"])
        self.assertIn("ob1tr.sh", "\n".join(self.out))
        self.assertIn("visit 1", "\n".join(self.out))
        self.assertTrue(os.access(os.path.join(r["kit"], "fill.sh"), os.X_OK))
        self.assertFalse([n for n in os.listdir(r["kit"]) if n.endswith(".part")])

    def test_kit_pins_the_ids_and_digests_it_was_given(self):
        r = self.kit()
        inst = state.load(self.state)["install"]
        sh = rd(os.path.join(r["kit"], "fill.sh"))
        for v in (inst["vgid"], RUN_VG, LEG_VG, inst["stub_system_uuid"], inst["stub_data_uuid"], self.ops.role_volume_uuid(CONT, "Preboot"),
                  self.ops.role_volume_uuid(CONT, "Recovery"), self.rec["bm_md5"], hashlib.md5(b"legacy installed object").hexdigest()):
            self.assertIn(v.upper() if "-" in v else v, sh)
        lst = rd(os.path.join(r["kit"], "fill.list"))
        self.assertEqual([l.split("\t")[3] for l in lst.splitlines() if "apticket" in l], ["apticket.j999ap.im4m"])
        self.assertNotIn("0123456789", lst)
        self.assertIn("var/db/AdminUserRecoveryInfo.plist", lst)
        self.assertEqual(r["fill_list_md5"], hashlib.md5(lst.encode()).hexdigest())
        # the reduced manifest has exactly one identity
        self.assertEqual(len(plistlib.loads(rd(os.path.join(r["kit"], "BuildManifest.plist"), "rb"))["BuildIdentities"]), 1)
        self.assertLess(sum(os.path.getsize(os.path.join(r["kit"], n)) for n in os.listdir(r["kit"])), 1 << 20)

    def test_same_kit_is_kept_and_a_started_fill_blocks_a_rewrite(self):
        r = self.kit()
        self.assertIn("1tr kit written", self.out[-3])
        hk.write_1tr_kit_hook(self.ctx)(None)
        self.assertIn("1tr kit kept", self.out[-3])
        wr(os.path.join(r["kit"], "fill.list"), "changed\n")
        hk.write_1tr_kit_hook(self.ctx)(None)             # not started: replaced
        self.assertIn("1tr kit written", self.out[-3])
        wr(os.path.join(r["kit"], "state.txt"), "fill.preboot=ok\n")
        wr(os.path.join(r["kit"], "fill.list"), "changed again\n")
        with self.assertRaises(hk.HookError) as c:
            hk.write_1tr_kit_hook(self.ctx)(None)
        self.assertIn("--undo", str(c.exception))
        self.assertEqual(rd(os.path.join(r["kit"], "fill.list")), "changed again\n")

    def test_kit_refusals(self):
        self.build()
        with self.assertRaises(hk.HookError):                           # step 2 first
            hk.write_1tr_kit_hook(self.ctx)(None)
        state.mark(self.state, "step2_written")
        self.ctx.prepared.admin = stub.AdminInfo("alice", self.admin + b" ")     # the admin plist changed since the list
        with self.assertRaises(hk.HookError) as c:
            hk.write_1tr_kit_hook(self.ctx)(None)
        self.assertIn("changed since the member list", str(c.exception))
        self.ctx.prepared.admin = stub.AdminInfo("alice", self.admin)
        os.remove(self.kc)                                                # no legacy installed object
        with self.assertRaises(hk.HookError):
            hk.write_1tr_kit_hook(self.ctx)(None)

    def test_kit_refuses_an_exported_bundle_and_a_foreign_list(self):
        self.build()
        state.mark(self.state, "step2_written")
        rec = json.loads(rd(os.path.join(self.list, "stub-bundle.json")))
        for key, val in (("placement", "gap"), ("source", "local:" + LEG_VG)):
            r2 = dict(rec, **{key: val})
            wr(os.path.join(self.list, "stub-bundle.json"), json.dumps(r2))
            with self.assertRaises(hk.HookError, msg=key):
                hk.write_1tr_kit_hook(self.ctx)(None)

    def test_kit_hook_is_registered_and_gap_placement_refuses_it(self):
        self.assertIn("ob:write-1tr-kit", hk.make_hooks(self.ctx))
        st = state.load(self.state)
        st["partition"] = {"status": "complete", "created": {}}
        state.save(self.state, st)
        with self.assertRaises(hk.HookError):
            hk.write_1tr_kit_hook(self.ctx)(None)


if __name__ == "__main__":
    unittest.main()
