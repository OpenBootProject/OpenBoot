# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""handoff: bless argv and retry, password source, boot-volume check, shutdown only after Enter, legacy, resume."""
import inspect
import os
import re
import sys
import tempfile
import unittest
from types import SimpleNamespace

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(HERE)), "tools", "obinstall", "src"))
import plistlib  # noqa: E402
import handoff  # noqa: E402
import state as state_mod  # noqa: E402

VG = "11111111-2222-3333-4444-555555555555"
NV_STUB = "EF57347C-0000-AA11-AA11-00306543ECAC:DDCCBBAA-FFEE-0100-0102-030405060708:" + VG
NV_OTHER = NV_STUB[:-36] + "99999999-2222-3333-4444-555555555555"
STUB = {"vgid": VG, "system_dev": "disk9s1", "admin": "alice"}


class Fake:
    def __init__(self, bless_rc=(0,), boot="/dev/disk9s1", nvram_boot="", live_dev="disk9s1", groups=None, dup=False):
        self.calls, self.inputs = [], []
        self.live_dev, self.dup = live_dev, dup  # where the stub System volume is right now (APFS renumbers across reboots)
        self.groups = groups or {}  # extra device -> group id for `diskutil info`
        self.bless_rc = list(bless_rc)
        self.boot, self.nvram_boot = boot, nvram_boot
        self._t = tempfile.TemporaryDirectory()   # the stub System volume as a plain directory (SystemVersion and marker for the renames)
        self.mp = self._t.name
        os.makedirs(os.path.join(self.mp, "System/Library/CoreServices"))
        open(os.path.join(self.mp, "System/Library/CoreServices/SystemVersion.plist"), "w").close()
        open(os.path.join(self.mp, ".IAPhysicalMedia"), "w").close()

    def __call__(self, argv, capture_output=False, input=None, **kw):
        self.calls.append(list(argv))
        self.inputs.append(input)
        o = b""
        rc = 0
        if argv[:2] == ["bless", "--setBoot"]:
            rc = self.bless_rc.pop(0) if self.bless_rc else 0
        elif argv[:3] == ["diskutil", "apfs", "list"]:
            vols = [{"DeviceIdentifier": self.live_dev, "Name": "OpenBoot", "Roles": ["System"], "APFSVolumeGroupID": VG,
                     "APFSVolumeUUID": "A" * 8 + "-0000-0000-0000-000000000001"},
                    {"DeviceIdentifier": "disk3s1", "Name": "Mac", "Roles": ["System"], "APFSVolumeGroupID": "OTHER-GROUP",
                     "APFSVolumeUUID": "B" * 8 + "-0000-0000-0000-000000000002"}]
            if self.dup:
                vols.append(dict(vols[0], DeviceIdentifier="disk8s1"))
            o = plistlib.dumps({"Containers": [{"ContainerReference": "disk9", "DesignatedPhysicalStore": "disk0s2",
                                                "CapacityCeiling": 1, "CapacityFree": 1, "Volumes": vols}]})
        elif argv[:3] == ["diskutil", "info", "-plist"]:
            dev = argv[3].replace("/dev/", "")
            grp = {self.live_dev: VG, "disk3s1": "OTHER-GROUP"}.get(dev, self.groups.get(dev))
            if grp is None:
                rc = 1
            else:
                o = plistlib.dumps({"APFSVolumeGroupID": grp, "MountPoint": self.mp if dev == self.live_dev else ""})
        elif argv == ["bless", "--getBoot"]:
            o = self.boot.encode()
        elif argv == ["nvram", "-p"]:  # `nvram boot-volume` by name is not served on macOS 27.3 (data was not found)
            o = ("other-var\tx\nboot-volume\t" + self.nvram_boot + "\nupgrade-boot-volume\t" + self.nvram_boot + "\n").encode()
        elif argv == ["nvram", "boot-volume"]:
            rc = 1
        return SimpleNamespace(returncode=rc, stdout=o, stderr=b"")


class Prompts:
    def __init__(self, *lines):
        self.lines = list(lines)
        self.asked = []

    def __call__(self, prompt):
        self.asked.append(prompt)
        if not self.lines:
            raise EOFError
        return self.lines.pop(0)


def pw_seq(*pws):
    it = iter(pws)
    return lambda prompt: next(it)


class T(unittest.TestCase):
    def go(self, run, ask, pw=("s3cret",), stub=STUB, **kw):
        self.out = []
        return handoff.run_handoff(stub, run, ask, pw_seq(*pw), self.out.append, **kw)

    def names(self, run):
        return [c[0] for c in run.calls]

    def test_bless_argv_and_retry(self):
        r = Fake(bless_rc=(1, 1, 0))
        rc = self.go(r, Prompts("bless", ""), pw=("a", "b", "c"))
        self.assertEqual(rc, 0)
        b = [c for c in r.calls if c[:2] == ["bless", "--setBoot"]]
        self.assertEqual(len(b), 3)
        self.assertEqual(b[0], ["bless", "--setBoot", "--device", "/dev/disk9s1", "--user", "alice", "--stdinpass"])
        self.assertEqual([i for c, i in zip(r.calls, r.inputs) if c[:2] == ["bless", "--setBoot"]], [b"a\n", b"b\n", b"c\n"])
        self.assertEqual(r.calls[-1], ["shutdown", "-h", "now"])

    def test_gives_up_after_three_wrong_passwords(self):
        r = Fake(bless_rc=(1, 1, 1))
        rc = self.go(r, Prompts("bless", ""), pw=("a", "b", "c"))
        self.assertEqual(rc, 3)
        self.assertNotIn("shutdown", self.names(r))

    def test_password_never_from_file(self):
        src = inspect.getsource(handoff)
        self.assertEqual(re.findall(r"(?<![\w.])open\(", src), [])                       # no file is opened here
        self.assertEqual(re.findall(r"os\.open\(([^,]+),", src), ['"/dev/tty"'])   # the terminal is the only source
        self.assertNotIn("os.environ", src)
        self.assertNotIn("getpass", src)
        # the password is not echoed or logged
        r = Fake()
        self.go(r, Prompts("bless", ""), pw=("topsecret",))
        self.assertFalse(any("topsecret" in l for l in self.out))
        self.assertFalse(any("topsecret" in " ".join(c) for c in r.calls))

    def test_bless_wrong_boot_volume_stops(self):
        r = Fake(boot="/dev/disk3s1", nvram_boot="OTHER")
        rc = self.go(r, Prompts("bless", ""))
        self.assertEqual(rc, 4)
        self.assertNotIn("shutdown", self.names(r))
        self.assertTrue(any("Not shutting down" in l for l in self.out))

    def test_boot_volume_named_by_nvram_is_enough(self):
        r = Fake(boot="", nvram_boot=NV_STUB)
        self.assertEqual(self.go(r, Prompts("bless", "")), 0)
        self.assertNotIn(["nvram", "boot-volume"], r.calls)

    def test_nvram_other_group_or_garbage_is_not_enough(self):
        for nv in (NV_OTHER, "xxxx:" + VG.lower(), ""):
            r = Fake(boot="", nvram_boot=nv)
            self.assertEqual(self.go(r, Prompts("bless", "")), 4, nv)

    def test_shutdown_only_after_enter(self):
        r = Fake()
        rc = self.go(r, Prompts("bless"))          # EOF at the shutdown prompt
        self.assertEqual(rc, 1)
        self.assertNotIn("shutdown", self.names(r))
        r = Fake()
        self.assertEqual(self.go(r, Prompts("no")), 1)
        self.assertEqual(r.calls, [])               # nothing at all before the typed word

    def test_power_button_and_network_text(self):
        self.go(Fake(), Prompts("bless", ""), net_note=True)
        txt = "\n".join(self.out)
        self.assertIn("power button", txt)
        self.assertIn("network", txt)
        self.go(Fake(), Prompts("bless", ""))
        self.assertNotIn("network", "\n".join(self.out))

    def test_legacy_prints_procedure_only(self):
        r = Fake()
        rc = self.go(r, Prompts(), stub={"legacy": True})
        self.assertEqual(rc, 0)
        self.assertEqual(r.calls, [])
        self.assertIn("carrier", "\n".join(self.out))

    def test_bad_stub_refused(self):
        r = Fake()
        for bad in ({"vgid": "x", "system_dev": "disk9s1", "admin": "a"}, {"vgid": VG, "system_dev": "disk9", "admin": "a"},
                    {"vgid": VG, "system_dev": "disk9s1", "admin": "a;rm"}):
            self.assertEqual(self.go(r, Prompts("bless", ""), stub=bad), 2)
        self.assertEqual(r.calls, [])

    def test_resume_at_handoff(self):
        with tempfile.TemporaryDirectory() as d:
            sp = os.path.join(d, "state.json")
            r = Fake()
            out = []
            self.assertEqual(handoff.main(["--state", sp], r, Prompts("bless", ""), pw_seq("p"), out.append), 2)   # not ready
            state_mod.save(sp, {"ready_for_handoff": True, "stub": STUB})
            self.assertEqual(handoff.main(["--state", sp], r, Prompts("bless", ""), pw_seq("p"), out.append), 0)
            self.assertTrue(state_mod.load(sp)["handoff_done"])
            self.assertEqual(handoff.main(["--state", sp], r, Prompts("bless", ""), pw_seq("p"), out.append), 2)   # already done
            self.assertEqual(handoff.main(["--state", sp, "--again"], r, Prompts("bless", ""), pw_seq("p"), out.append), 0)


class StaleDevice(unittest.TestCase):
    """Review 2 H3: the System volume is resolved from the VGID at hand-off time; the boot volume is verified by volume group id."""

    def go(self, run, ask, stub=STUB):
        self.out = []
        return handoff.run_handoff(stub, run, ask, pw_seq("p"), self.out.append)

    def test_bless_targets_the_live_device_not_the_recorded_one(self):
        r = Fake(live_dev="disk7s1", boot="/dev/disk7s1")
        self.assertEqual(self.go(r, Prompts("bless", "")), 0, self.out)
        b = [c for c in r.calls if c[:2] == ["bless", "--setBoot"]]
        self.assertEqual(b[0][3], "/dev/disk7s1")

    def test_stale_name_naming_another_group_is_not_accepted(self):
        # the recorded name disk9s1 now belongs to another volume; getBoot (after bless to the live disk7s1) still shows it
        r = Fake(live_dev="disk7s1", boot="/dev/disk9s1", groups={"disk9s1": "SOMETHING-ELSE"}, nvram_boot="")
        self.assertEqual(self.go(r, Prompts("bless", "")), 4)
        self.assertNotIn("shutdown", [c[0] for c in r.calls])

    def test_getboot_same_stale_name_is_not_circular_proof(self):
        # old behaviour: getBoot == recorded name passed. Now the group of that device must be the stub's.
        r = Fake(live_dev="disk7s1", boot="/dev/disk9s1", groups={"disk9s1": "SOMETHING-ELSE"})
        self.assertEqual(self.go(r, Prompts("bless", "")), 4)

    def test_two_system_volumes_in_the_group_refuse(self):
        r = Fake(dup=True)
        self.assertEqual(self.go(r, Prompts("bless", "")), 2)
        self.assertFalse([c for c in r.calls if c[:2] == ["bless", "--setBoot"]])

    def test_no_system_volume_in_the_group_refuses(self):
        r = Fake()
        stub = dict(STUB, vgid="99999999-2222-3333-4444-555555555555")
        self.assertEqual(self.go(r, Prompts("bless", ""), stub=stub), 2)
        self.assertFalse([c for c in r.calls if c[:2] == ["bless", "--setBoot"]])


if __name__ == "__main__":
    unittest.main()
