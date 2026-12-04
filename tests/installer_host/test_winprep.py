# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Task 4.9: ESP content (digest-named N1, install dir) and NVRAM scoping, on a temporary directory standing in for the ESP."""
import hashlib
import os
import stat
import sys
import tempfile
import unittest
from types import SimpleNamespace

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from fakes import gptfake as F  # noqa: E402
import fwrefresh  # noqa: E402
import winprep  # noqa: E402

N1 = b"synthetic n1 firmware"
OLD = b"synthetic older n1 firmware"
H = lambda b: hashlib.sha256(b).hexdigest()  # noqa: E731
ESP = F.G.uid(1)


class FakeOps:
    def __init__(self, root):
        self.root = root
        self.events = []
        self.readonly = []

    def mount(self, dev, readonly=False):
        self.events.append(("mount", dev))
        self.readonly.append(readonly)
        return self.root

    def unmount(self, mp):
        self.events.append(("unmount", mp))


class Runner:
    """diskutil answers come from the fake disk; everything else is recorded."""

    def __init__(self, disk):
        self.disk = disk
        self.calls = []

    def __call__(self, argv, **kw):
        self.calls.append(list(argv))
        if argv[0] == "diskutil":
            return self.disk(argv, **kw)
        return SimpleNamespace(returncode=0, stdout=b"")


def listing(root):
    out = []
    for d, _, fs in os.walk(root):
        for f in fs:
            out.append(os.path.relpath(os.path.join(d, f), root))
    return sorted(out)


class T(unittest.TestCase):
    def setUp(self):
        self.t = tempfile.TemporaryDirectory()
        self.addCleanup(self.t.cleanup)
        self.esp = os.path.join(self.t.name, "esp")
        os.makedirs(self.esp)
        self.ops = FakeOps(self.esp)
        self.run = Runner(F.FakeDisk(F.gpt()))
        self.out = []

    def go(self, n1=N1, rollback=None, files=None, other=None, repair=None):
        return winprep.run(ESP, n1, rollback, files if files is not None else {"seal.json": b"{}"}, self.ops, other, self.run,
                           repair, out=self.out.append)

    def test_only_listed_files_on_esp(self):
        self.go(files={"seal.json": b"{}", "backup-gpt.bin": b"x", "install.log": b"y"})
        self.assertEqual(listing(self.esp), sorted([
            os.path.join("EFI", "OpenBoot", "fw", "n1-%s.bin" % H(N1)[:16]),
            os.path.join("EFI", "OpenBoot", "install", "seal.json"),
            os.path.join("EFI", "OpenBoot", "install", "backup-gpt.bin"),
            os.path.join("EFI", "OpenBoot", "install", "install.log")]))

    def test_n1_name_from_pin(self):
        self.go()
        p = os.path.join(self.esp, "EFI", "OpenBoot", "fw", "n1-%s.bin" % H(N1)[:16])
        self.assertEqual(open(p, "rb").read(), N1)
        self.assertEqual(fwrefresh.sha256_file(p), H(N1))

    def test_rollback_keeps_previous_n1(self):
        fw = os.path.join(self.esp, "EFI", "OpenBoot", "fw")
        os.makedirs(fw)
        with open(os.path.join(fw, fwrefresh.name_for(H(OLD))), "wb") as f:
            f.write(OLD)
        self.go(rollback=H(OLD))
        self.assertEqual(sorted(os.listdir(fw)), sorted([fwrefresh.name_for(H(OLD)), fwrefresh.name_for(H(N1))]))

    def test_missing_rollback_file_stops_instead_of_dropping_it(self):
        with self.assertRaises(winprep.WinprepError):
            self.go(rollback=H(OLD))
        self.assertEqual(self.ops.events[-1][0], "unmount")  # unmounted even on failure

    def test_gc_keeps_pinned_only(self):
        fw = os.path.join(self.esp, "EFI", "OpenBoot", "fw")
        os.makedirs(fw)
        with open(os.path.join(fw, "n1-0123456789abcdef.bin"), "wb") as f:
            f.write(b"stale")
        self.go()
        self.assertEqual(os.listdir(fw), [fwrefresh.name_for(H(N1))])

    def test_mount_by_guid(self):
        self.go()
        self.assertEqual(self.run.calls[0][:3], ["diskutil", "info", "-plist"])
        self.assertIn(str(__import__("uuid").UUID(bytes_le=ESP)).upper(), self.run.calls[0])
        self.assertEqual(self.ops.events[0][0], "mount")
        self.assertRegex(self.ops.events[0][1], r"^disk0s\d+$")
        self.assertEqual(self.ops.events[-1][0], "unmount")

    def test_bad_install_file_names_refused_before_mount(self):
        for bad in ("../x", "a/b", ".hidden", "", "x" * 80):
            with self.assertRaises(winprep.WinprepError):
                self.go(files={bad: b"x"})
        self.assertEqual(self.ops.events, [])

    def test_nvram_calls_exact_single_install(self):
        self.go()
        nv = [c for c in self.run.calls if c[0] == "nvram"]
        self.assertEqual(nv, [["nvram", "FD403708-AA82-4678-8ABD-058176114E5A:ob-default=internal"],
                              ["nvram", "FD403708-AA82-4678-8ABD-058176114E5A:ob-autoboot=0"]])

    def test_pin_must_match_the_bytes(self):
        with self.assertRaises(winprep.WinprepError):
            winprep.run(ESP, N1, None, {"seal.json": b"{}"}, self.ops, None, self.run, None, out=self.out.append, pin=H(OLD))
        self.assertEqual(self.ops.events, [])  # nothing mounted, nothing written
        winprep.run(ESP, N1, None, {"seal.json": b"{}"}, self.ops, None, self.run, None, out=self.out.append, pin=H(N1))

    def test_an_explicit_obnvram_writer_is_still_possible(self):
        winprep.run(ESP, N1, None, {}, self.ops, None, self.run, None, obnvram="obnvram", out=self.out.append)
        nv = [c for c in self.run.calls if c[0] == "obnvram"]
        self.assertEqual(nv, [["obnvram", "set", "default", "internal"], ["obnvram", "set", "autoboot", "off"]])

    def test_winprep_no_nvram_when_other_install(self):
        self.go(other="31313131-3131-3131-3131-313131313131")
        self.assertFalse([c for c in self.run.calls if c[0] in ("obnvram", "nvram")])
        self.assertIn("nvram: skipped (other install 31313131 owns the ob-* settings)", self.out)

    def test_repair_copy_is_root_only(self):
        rep = os.path.join(self.t.name, "repair")
        self.go(repair=rep)
        p = os.path.join(rep, fwrefresh.name_for(H(N1)))
        self.assertEqual(stat.S_IMODE(os.stat(p).st_mode), 0o600)
        self.assertEqual(stat.S_IMODE(os.stat(rep).st_mode), 0o700)

    def test_unknown_esp_guid_refused_before_mount(self):
        with self.assertRaises(Exception):
            winprep.run(b"\x99" * 16, N1, None, {}, self.ops, None, self.run, None, out=self.out.append)
        self.assertEqual(self.ops.events, [])


if __name__ == "__main__":
    unittest.main()
