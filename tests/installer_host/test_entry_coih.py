# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""entry: the installed object is chosen by the boot policy's coih; the group's own Preboot (read-only mount when needed)."""
import hashlib
import os
import plistlib
import subprocess
import sys
import tempfile
import unittest
import uuid
from types import SimpleNamespace
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(HERE)), "tools", "obinstall", "src"))
import accept  # noqa: E402
import diskutil  # noqa: E402
import entry  # noqa: E402
import osenum  # noqa: E402
import verify  # noqa: E402

VG_RUN = "A1A1A1A1-0000-4000-8000-000000000001"
VG_OTHER = "B1B1B1B1-0000-4000-8000-000000000002"
COIH = "55AD19C8E0F14A2B"  # synthetic
POLICY = "Paired: yes\ncoih: %s\nSecurity Mode: Permissive\n" % COIH
KCSUB = os.path.join("boot", "h", "System", "Library", "Caches", "com.apple.kernelcaches")


def plant(pre, vgid, names, body=b"x"):
    d = os.path.join(pre, vgid, KCSUB)
    os.makedirs(d, exist_ok=True)
    for n in names:
        with open(os.path.join(d, "kernelcache.custom." + n), "wb") as f:
            f.write(body)


def group(vgid, container, words=(COIH,)):
    return osenum.Group(vgid, container, ("System", "Data"), "x", True, True, True, False, tuple(words))


def conts():
    v = diskutil.Volume
    return [diskutil.Container("disk3", "disk0s2", 0, 0, (v("disk3s1", "u1", "Mac", ("System",), ""), v("disk3s2", "u2", "Preboot", ("Preboot",), ""))),
            diskutil.Container("disk5", "disk0s9", 0, 0, (v("disk5s1", "u3", "OpenBoot", ("System",), ""), v("disk5s2", "u4", "Preboot", ("Preboot",), "")))]


class Select(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.pre = self.tmp.name

    def test_coih_words_rule(self):
        self.assertEqual(osenum.coih_words(POLICY), (COIH,))
        self.assertEqual(osenum.coih_words("coih: 1\ncoih: abcd1234 zz\nother: 12345678"), ("ABCD1234",))
        self.assertEqual(osenum.coih_words("nothing"), ())

    def test_59_historic_files_and_the_coih_one(self):
        names = ["%08X%08X" % (i, i * 7) for i in range(1, 60)]
        plant(self.pre, VG_RUN, names + [COIH])
        p = entry.installed_object(VG_RUN, (COIH,), self.pre)
        self.assertTrue(p.endswith("kernelcache.custom." + COIH))

    def test_prefix_either_way_like_the_shell_rule(self):
        plant(self.pre, VG_RUN, [COIH[:10]])  # file suffix shorter than the policy word
        self.assertTrue(entry.installed_object(VG_RUN, (COIH,), self.pre).endswith(COIH[:10]))
        plant(self.pre, VG_OTHER, [COIH + "FF"])  # file suffix longer
        self.assertTrue(entry.installed_object(VG_OTHER, (COIH,), self.pre).endswith(COIH + "FF"))

    def test_no_match_refuses(self):
        plant(self.pre, VG_RUN, ["1111111122222222", "short"])
        with self.assertRaises(entry.EntryError):
            entry.installed_object(VG_RUN, (COIH,), self.pre)
        with self.assertRaises(entry.EntryError):
            entry.installed_object(VG_RUN, (), self.pre)

    def test_two_matches_refuse(self):
        plant(self.pre, VG_RUN, [COIH, COIH[:12]])
        with self.assertRaises(entry.EntryError):
            entry.installed_object(VG_RUN, (COIH,), self.pre)

    def test_group_carries_coih_words_from_the_policy(self):
        c = diskutil.Container("disk3", "s", 0, 0, (diskutil.Volume("disk3s1", "u", "m1n1boot", ("System",), VG_RUN),))
        g = osenum.groups([c], {VG_RUN: POLICY})[0]
        self.assertEqual(g.coih_words, (COIH,))


class Mounts(unittest.TestCase):
    def fake(self, mounted=False, mount_rc=0, mp="/Volumes/Preboot"):
        calls = []
        state = {"mounted": mounted}

        def run(argv, capture_output=False, **kw):
            argv = list(argv)
            calls.append(argv)
            if argv[:3] == ["diskutil", "info", "-plist"]:
                return SimpleNamespace(returncode=0, stdout=plistlib.dumps({"MountPoint": mp if state["mounted"] else ""}))
            if argv[:3] == ["diskutil", "mount", "readOnly"]:
                if mount_rc == 0:
                    state["mounted"] = True
                return SimpleNamespace(returncode=mount_rc, stdout=b"")
            if argv[:2] == ["diskutil", "unmount"]:
                state["mounted"] = False
                return SimpleNamespace(returncode=0, stdout=b"")
            raise AssertionError(argv)
        run.calls = calls
        return run

    def test_running_container_uses_the_system_preboot(self):
        run = self.fake()
        with entry.preboot_of(group(VG_RUN, "disk3"), run, conts(), "disk3") as p:
            self.assertEqual(p, entry.PREBOOT)
        self.assertEqual(run.calls, [])

    def test_other_container_is_mounted_read_only_and_unmounted(self):
        run = self.fake()
        with entry.preboot_of(group(VG_OTHER, "disk5"), run, conts(), "disk3") as p:
            self.assertEqual(p, "/Volumes/Preboot")
            self.assertIn(["diskutil", "mount", "readOnly", "disk5s2"], run.calls)
        self.assertEqual(run.calls[-1], ["diskutil", "unmount", "disk5s2"])
        self.assertFalse([c for c in run.calls if c[:2] == ["diskutil", "mount"] and c[2] != "readOnly"])

    def test_unmounted_even_when_the_body_raises(self):
        run = self.fake()
        with self.assertRaises(RuntimeError):
            with entry.preboot_of(group(VG_OTHER, "disk5"), run, conts(), "disk3"):
                raise RuntimeError("x")
        self.assertEqual(run.calls[-1], ["diskutil", "unmount", "disk5s2"])

    def test_already_mounted_is_left_mounted(self):
        run = self.fake(mounted=True)
        with entry.preboot_of(group(VG_OTHER, "disk5"), run, conts(), "disk3"):
            pass
        self.assertFalse([c for c in run.calls if c[1] in ("mount", "unmount")])

    def test_mount_failure_and_unknown_container_refuse(self):
        with self.assertRaises(entry.EntryError):
            with entry.preboot_of(group(VG_OTHER, "disk5"), self.fake(mount_rc=1), conts(), "disk3"):
                pass
        with self.assertRaises(entry.EntryError):
            with entry.preboot_of(group(VG_OTHER, "disk9"), self.fake(), conts(), "disk3"):
                pass

    def test_mount_timeout_refuses(self):
        def run(argv, capture_output=False, **kw):
            raise subprocess.TimeoutExpired(argv, 1)
        with self.assertRaises(entry.EntryError):
            with entry.preboot_of(group(VG_OTHER, "disk5"), run, conts(), "disk3"):
                pass

    def test_existing_slots_reads_each_group_in_its_own_preboot(self):
        t = tempfile.TemporaryDirectory()
        self.addCleanup(t.cleanup)
        plant(t.name, VG_OTHER, ["1111111122222222", COIH])
        opened = []
        slot = {"vgid": uuid.UUID(VG_OTHER).bytes_le}
        run = self.fake(mp=t.name)
        out = entry.existing_slots([group(VG_OTHER, "disk5")], reader=lambda p: (opened.append(p), slot)[1],
                                   preboot_for=lambda g: entry.preboot_of(g, run, conts(), "disk3"))
        self.assertEqual([v for v, _ in out], [VG_OTHER])
        self.assertTrue(opened[0].endswith("kernelcache.custom." + COIH))
        self.assertEqual(run.calls[-1], ["diskutil", "unmount", "disk5s2"])


class Users(unittest.TestCase):
    """accept.main without --object and verify.installed_payload_md5 find the object by coih in the group's own Preboot."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.pre = self.tmp.name
        plant(self.pre, VG_OTHER, ["1111111122222222"] + [COIH], b"hist")
        body = bytes(verify.WRAP) + bytes(range(256)) * (verify.PAYLOAD // 256)
        plant(self.pre, VG_OTHER, [COIH], body)
        self.md5 = hashlib.md5(body[verify.WRAP:verify.WRAP + verify.PAYLOAD]).hexdigest()
        self.calls = []

    def fakerun(self, argv, capture_output=False, **kw):
        argv = list(argv)
        self.calls.append(argv)
        if argv[:2] == ["bputil", "-d"]:
            return SimpleNamespace(returncode=0, stdout=POLICY.encode())
        if argv[:4] == ["diskutil", "apfs", "list", "-plist"]:
            vols = [("disk5s1", "OpenBoot", ["System"]), ("disk5s2", "Preboot", ["Preboot"])]
            return SimpleNamespace(returncode=0, stdout=plistlib.dumps({"Containers": [{"ContainerReference": "disk5", "Volumes": [
                {"DeviceIdentifier": d, "Name": n, "Roles": r, "APFSVolumeUUID": "U" + d} for d, n, r in vols]}]}))
        if argv[:3] == ["diskutil", "info", "-plist"]:
            if argv[3] == "disk5s1":
                return SimpleNamespace(returncode=0, stdout=plistlib.dumps({"APFSVolumeGroupID": VG_OTHER}))
            return SimpleNamespace(returncode=0, stdout=plistlib.dumps({"MountPoint": self.pre}))
        if argv[0] == "ioreg":
            return SimpleNamespace(returncode=0, stdout=b'"apfs-preboot-uuid" = <"' + VG_RUN.encode() + b'">')
        raise AssertionError(argv)

    def test_verify_md5_from_the_groups_preboot(self):
        self.assertEqual(verify.installed_payload_md5(VG_OTHER, (COIH,), self.fakerun), self.md5)

    def test_accept_main_without_object_finds_the_file(self):
        seen = []
        slot = {"vgid": uuid.UUID(VG_OTHER).bytes_le}
        with mock.patch.object(accept, "run_accept", lambda run, ask, out, s, g: (seen.append(s), 0)[1]):
            rc = accept.main(["--vgid", VG_OTHER], run=self.fakerun, slot_reader=lambda p: (self.calls.append(["read", p]), slot)[1],
                             gpt_reader=lambda r, d: object(), out=lambda s: None)
        self.assertEqual(rc, 0)
        self.assertTrue([c for c in self.calls if c[0] == "read"][0][1].endswith("kernelcache.custom." + COIH))

    def test_accept_main_without_coih_refuses(self):
        out = []
        run = lambda argv, **kw: SimpleNamespace(returncode=0, stdout=b"Paired\n")  # noqa: E731
        rc = accept.main(["--vgid", VG_OTHER], run=run, slot_reader=lambda p: None, gpt_reader=lambda r, d: None, out=out.append)
        self.assertEqual(rc, 2)
        self.assertIn("REFUSED", out[0])


if __name__ == "__main__":
    unittest.main()
