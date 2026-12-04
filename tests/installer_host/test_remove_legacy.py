# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""`obinstall remove-legacy` against a stateful fake system (synthetic ids only): each precondition refuses alone, the dry run
writes nothing, the argv is by volume group id, a locked refusal stops cleanly, the fallback order and the verb guard hold."""
import json
import os
import plistlib
import re
import sys
import tempfile
import unittest
from types import SimpleNamespace

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(os.path.dirname(os.path.dirname(HERE)), "tools", "obinstall", "src")
sys.path.insert(0, SRC)

import accept  # noqa: E402
import main as obmain  # noqa: E402
import planner  # noqa: E402
import remove_legacy as RL  # noqa: E402
import state as state_mod  # noqa: E402
from nvkey import NV_GUID  # noqa: E402
from sysinfo import Refused  # noqa: E402

VG_MAC = "A1A1A1A1-0000-4000-8000-000000000001"
VG_LEG = "B1B1B1B1-0000-4000-8000-000000000002"
VG_STUB = "C1C1C1C1-0000-4000-8000-000000000003"
U = {"mac_sys": "D1D1D1D1-0000-4000-8000-000000000011", "mac_data": VG_MAC,
     "leg_sys": "D1D1D1D1-0000-4000-8000-000000000012", "leg_data": VG_LEG,
     "stub_sys": "D1D1D1D1-0000-4000-8000-000000000013", "stub_data": VG_STUB}
LEG_IID = bytes(range(0x30, 0x40))
OTHER_IID = bytes(range(0x50, 0x60))
SHA = bytes(32)
PART = "E1E1E1E1-0000-4000-8000-000000000004"
FORBIDDEN_IN_ARGV = ("deleteContainer", "eraseVolume", "eraseDisk", "resizeContainer", "splitPartition")
WRITES = ("deleteVolumeGroup", "deleteVolume", "unlockVolume")


class Sys:
    """Volumes in two containers; devices are numbered from the order and renumber after a deletion, like diskutil."""

    def __init__(self):
        self.vols = [  # (key, container, name, roles, group)
            ["mac_sys", "disk3", "Macintosh HD", ["System"], VG_MAC],
            ["mac_pre", "disk3", "Preboot", ["Preboot"], ""],
            ["mac_data", "disk3", "Data", ["Data"], VG_MAC],
            ["leg_data", "disk3", "m1n1boot - Data", ["Data"], VG_LEG],
            ["leg_sys", "disk3", "m1n1boot", ["System"], VG_LEG],
            ["stub_sys", "disk9", "OpenBoot", ["System"], VG_STUB],
            ["stub_data", "disk9", "OpenBoot - Data", ["Data"], VG_STUB],
        ]
        self.locked = {"leg_sys", "leg_data"}
        self.running = VG_MAC
        self.coih = {VG_STUB, VG_LEG}
        self.boot_vg = VG_STUB
        self.getboot_vg = VG_STUB
        self.alt_boot = False
        self.accept_val = None  # hex text
        self.dvg = "ok"  # deleteVolumeGroup: ok | locked | other
        self.dv_fail = set()  # keys whose deleteVolume fails
        self.unlock_ok = True
        self.log = []
        self.fail_boot_change = False

    def dev(self, key):
        per = {}
        for k, c, *_ in self.vols:
            per[c] = per.get(c, 0) + 1
            if k == key:
                return "%ss%d" % (c, per[c])
        return None

    def key_of(self, ident):
        for v in self.vols:
            if ident in (self.dev(v[0]), U.get(v[0])):
                return v[0]
        return None

    def vol(self, key):
        return next(v for v in self.vols if v[0] == key)

    def remove_key(self, key):
        self.vols = [v for v in self.vols if v[0] != key]

    def info(self, key):
        k, c, name, roles, grp = self.vol(key)
        d = {"DeviceIdentifier": self.dev(k), "VolumeUUID": U.get(k, "F1F1F1F1-0000-4000-8000-0000000000%02d" % len(k)),
             "VolumeName": name, "Locked": k in self.locked, "CapacityInUse": 13_900_000_000 if "System" in roles else 32_800_000_000,
             "APFSPhysicalStores": [{"APFSPhysicalStore": "disk0s2" if c == "disk3" else "disk0s5"}]}
        d["DiskUUID"] = d["VolumeUUID"]
        if grp:
            d["APFSVolumeGroupID"] = grp
        return d

    def writes(self):
        return [a for a in self.log if a[0] == "diskutil" and any(w in a for w in WRITES) or a[:2] == ["nvram", "-d"]]

    def __call__(self, argv, capture_output=False, **kw):
        argv = list(argv)
        self.log.append(argv)
        ok = lambda out=b"": SimpleNamespace(returncode=0, stdout=out, stderr=b"")  # noqa: E731
        bad = lambda msg=b"": SimpleNamespace(returncode=1, stdout=b"", stderr=msg)  # noqa: E731
        if argv[:4] == ["diskutil", "apfs", "list", "-plist"]:
            cs = []
            for ref, store in (("disk3", "disk0s2"), ("disk9", "disk0s5")):
                vs = [{"DeviceIdentifier": self.dev(k), "Name": n, "Roles": r, "VolumeUUID": self.info(k)["VolumeUUID"]}
                      for k, c, n, r, g in self.vols if c == ref]
                cs.append({"ContainerReference": ref, "DesignatedPhysicalStore": store, "CapacityCeiling": 1, "CapacityFree": 1, "Volumes": vs})
            return ok(plistlib.dumps({"Containers": cs}))
        if argv[:3] == ["diskutil", "info", "-plist"]:
            k = self.key_of(argv[3])
            return ok(plistlib.dumps(self.info(k))) if k else bad()
        if argv[:5] == ["ioreg", "-p", "IODeviceTree", "-l", "-n"]:
            return ok(('"apfs-preboot-uuid" = <"%s">\n' % self.running).encode()) if self.running else ok(b"")
        if argv[:2] == ["bputil", "-d"]:
            vg = argv[3]
            return ok(("Security Mode: Permissive\ncoih: 1a2b3c4d5e\n" if vg in self.coih else "Security Mode: Full\n").encode())
        if argv == ["nvram", "-p"]:
            bvg = "FFFFFFFF-0000-4000-8000-00000000000F" if self.fail_boot_change else self.boot_vg
            t = "boot-volume\tEF57347C-0000-AA11-AA11-00306543ECAC:%s:%s\n" % (PART, bvg)
            if self.alt_boot:
                t += "alt-boot-volume\tEF57347C-0000-AA11-AA11-00306543ECAC:%s:%s\n" % (PART, VG_LEG)
            return ok(t.encode())
        if argv[:2] == ["bless", "--getBoot"]:
            k = next((v[0] for v in self.vols if v[4] == self.getboot_vg and "System" in v[3]), None)
            return ok(("/dev/%s\n" % self.dev(k)).encode()) if k else bad()
        if argv[:2] == ["nvram", "-d"]:
            self.accept_val = None
            return ok()
        if len(argv) == 2 and argv[0] == "nvram" and argv[1].endswith(":ob-apple-accept"):
            if self.accept_val is None:
                return bad(b"nvram: Error getting variable - data was not found")
            return ok(("%s\t%s\n" % (argv[1], self.accept_val)).encode())
        if argv[:3] == ["diskutil", "apfs", "deleteVolumeGroup"]:
            if self.dvg == "locked":
                return bad(b"Error: -69582: One or more of the given or implied APFS Volumes are locked")
            if self.dvg == "other":
                return bad(b"Error: -69854: unknown")
            for v in [v for v in self.vols if v[4] == argv[3]]:
                self.remove_key(v[0])
            return ok()
        if argv[:3] == ["diskutil", "apfs", "deleteVolume"]:
            k = self.key_of(argv[3])
            if k is None or k in self.dv_fail:
                return bad(b"Error: no")
            self.remove_key(k)
            return ok()
        if argv[:3] == ["diskutil", "apfs", "unlockVolume"]:
            k = self.key_of(argv[3])
            if not self.unlock_ok:
                return bad()
            self.locked.discard(k)
            return ok()
        raise AssertionError("unexpected command %r" % (argv,))


class Deps(RL.Deps):
    def __init__(self, sysm, **kw):
        self.sysm = sysm
        self.events = []
        self.md5s = [("h" * 32, "t" * 32)]
        self.verdicts = ["window"]
        self.verify_result = (0, [])
        super().__init__(is_root=kw.pop("is_root", lambda: True))
        self.verify = lambda run, p, out, bp=None: self.verify_result
        self.stub_verdict = lambda run, vg, disk: self.verdicts[0] if len(self.verdicts) == 1 else self.verdicts.pop(0)
        self.gpt_md5 = lambda run, disk: self.md5s[0] if len(self.md5s) == 1 else self.md5s.pop(0)
        self.leftovers = lambda run, vg: [("/System/Volumes/Preboot/%s" % vg, "1234")]
        self.shield = self._shield

    def _shield(self):
        deps = self

        class Cm:
            def __enter__(s):
                deps.events.append("shield-on")

            def __exit__(s, *a):
                deps.events.append("shield-off")
        return Cm()


class Ask:
    def __init__(self, *answers):
        self.a, self.asked = list(answers), []

    def __call__(self, prompt):
        self.asked.append(prompt)
        return self.a.pop(0) if self.a else ""


class Base(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.state = os.path.join(self.tmp.name, "state.json")
        self.write_state()
        os.makedirs(os.path.join(self.tmp.name, "work"))
        self.write_seal()
        self.sysm = Sys()
        self.deps = Deps(self.sysm)

    def write_state(self, **over):
        st = {"install": {"vgid": VG_STUB, "adopted": {"from_vgid": VG_LEG, "from_install_id": LEG_IID.hex(), "area": [1, 2]}},
              "handoff_done": True, "stub_built": True}
        st.update(over)
        state_mod.save(self.state, st)

    def write_seal(self, vgid=VG_STUB):
        with open(os.path.join(self.tmp.name, "work", "seal.json"), "w") as f:
            json.dump({"vgid": vgid, "install_id8": "abcdef01"}, f)

    def go(self, *answers, legacy=VG_LEG, **kw):
        ask = Ask(*answers)
        out = []
        rc = RL.run_remove_legacy(self.sysm, ask, out.append, legacy, self.state, deps=kw.pop("deps", self.deps), **kw)
        self.out, self.ask = out, ask
        return rc

    def text(self):
        return "\n".join(self.out)

    def no_forbidden(self):
        for a in self.sysm.log:
            self.assertFalse(set(a) & set(FORBIDDEN_IN_ARGV), a)


class Preconditions(Base):
    def refused(self, why=None):
        self.assertEqual(self.go("delete-legacy"), 2, self.text())
        self.assertEqual(self.sysm.writes(), [])
        self.assertEqual(self.ask.asked, [], "no prompt before every precondition holds")
        if why:
            self.assertIn(why, self.text())
        self.no_forbidden()

    def test_not_root(self):
        self.deps = Deps(self.sysm, is_root=lambda: False)
        self.refused("root")

    def test_legacy_not_a_uuid(self):
        self.assertEqual(self.go(legacy="m1n1boot"), 2)

    def test_1_running_is_legacy(self):
        self.sysm.running = VG_LEG
        self.refused("legacy group itself")

    def test_1_running_unknown(self):
        self.sysm.running = ""
        self.refused("running volume group")

    def test_1_running_is_openboot_group(self):
        self.sysm.running = VG_STUB
        self.refused("OpenBoot group")

    def test_2_no_adopt_record(self):
        self.write_state(install={"vgid": VG_STUB})
        self.refused("no adopt install")

    def test_2_adopted_from_other_group(self):
        self.write_state(install={"vgid": VG_STUB, "adopted": {"from_vgid": VG_MAC}})
        self.refused("no adopt install")

    def test_2_handoff_not_done(self):
        self.write_state(handoff_done=False)
        self.refused("hand-off")

    def test_2_stub_has_no_coih(self):
        self.sysm.coih = {VG_LEG}
        self.refused("no installed OpenBoot object")

    def test_2_seal_missing_or_other_group(self):
        os.unlink(os.path.join(self.tmp.name, "work", "seal.json"))
        self.refused("seal.json")
        self.write_seal(VG_LEG)
        self.refused("belongs to volume group")

    def test_2_boot_proof_is_passed_to_verify_and_never_proven_by_word(self):
        seen = []
        self.deps.verify = lambda run, p, out, bp=None: (seen.append(bp), self.deps.verify_result)[1]
        self.deps.verify_result = (1, [SimpleNamespace(name="boot-proof", status="fail", detail="no PASS")])
        self.assertEqual(self.go("boot-proven", "delete-legacy", boot_proof="/gate/s8"), 2)
        self.assertEqual(seen, ["/gate/s8"])
        self.assertEqual(self.ask.asked, [])
        self.assertEqual(self.sysm.writes(), [])

    def test_2_boot_proof_pass_deletes_without_the_word(self):
        seen = []
        self.deps.verify = lambda run, p, out, bp=None: (seen.append(bp), (0, []))[1]
        self.assertEqual(self.go("delete-legacy", boot_proof="/gate/s8"), 0, self.text())
        self.assertEqual(seen, ["/gate/s8"])
        self.assertEqual(len(self.ask.asked), 1)

    def test_2_verify_fails(self):
        self.deps.verify_result = (1, [SimpleNamespace(name="log-window", status="fail", detail="window=...")])
        self.refused("verify of the stub does not pass")

    def test_2_verify_log_disagrees_never_proven_by_word(self):
        self.deps.verify_result = (1, [SimpleNamespace(name="log-obslot", status="fail", detail="no obslot line in the log (x)")])
        self.assertEqual(self.go("boot-proven", "delete-legacy"), 2)
        self.assertEqual(self.sysm.writes(), [])
        self.assertEqual(self.ask.asked, [])

    def test_2_other_check_failing_with_log_unreadable_still_refuses(self):
        self.deps.verify_result = (1, [SimpleNamespace(name="log-obslot", status="fail", detail="log unreadable: x"),
                                       SimpleNamespace(name="installed-object", status="fail", detail="md5")])
        self.assertEqual(self.go("boot-proven", "delete-legacy"), 2)
        self.assertEqual(self.ask.asked, [])

    def test_3_boot_volume_is_other(self):
        self.sysm.boot_vg = VG_MAC
        self.refused("boot-volume does not name the stub")

    def test_3_getboot_device_other_group(self):
        self.sysm.getboot_vg = VG_MAC
        self.refused("bless --getBoot")

    def test_4_slot_not_window(self):
        self.deps.verdicts = ["apple-entries"]
        self.refused("not 'window'")

    def test_5_two_data_volumes(self):
        self.sysm.vols.append(["leg_data2", "disk3", "x", ["Data"], VG_LEG])
        self.refused("exactly one of each")

    def test_5_no_such_group(self):
        self.assertEqual(self.go(legacy="99999999-0000-4000-8000-000000000009"), 2)
        self.assertEqual(self.sysm.writes(), [])

    def test_6_alt_boot_volume_set(self):
        self.sysm.alt_boot = True
        self.refused("alt-boot-volume")

    def test_unreadable_diskutil_info_hang_refuses(self):
        import subprocess
        real = self.sysm.__call__

        def hang(argv, **kw):
            if argv[:3] == ["diskutil", "info", "-plist"] and argv[3] == self.sysm.dev("leg_data"):
                raise subprocess.TimeoutExpired(argv, 1)
            return real(argv, **kw)
        self.assertEqual(RL.run_remove_legacy(hang, Ask("delete-legacy"), self.out_list(), VG_LEG, self.state, deps=self.deps), 2)
        self.assertEqual(self.sysm.writes(), [])

    def out_list(self):
        self.out = []
        return self.out.append


class DryRun(Base):
    def test_dry_run_runs_nothing_and_prints_the_command(self):
        self.assertEqual(self.go(dry_run=True), 0, self.text())
        self.assertEqual(self.sysm.writes(), [])
        self.assertEqual(self.ask.asked, [])
        t = self.text()
        self.assertIn("command: diskutil apfs deleteVolumeGroup %s" % VG_LEG, t)
        self.assertIn("dry run: nothing changed", t)
        self.assertIn("locked", t)
        self.assertIn("m1n1boot - Data", t)
        self.assertEqual(self.deps.events, [])
        self.assertEqual(state_mod.load(self.state)["install"]["adopted"]["from_vgid"], VG_LEG)

    def test_all_six_precondition_lines_printed(self):
        self.go(dry_run=True)
        t = self.text()
        for s in ("running group %s" % VG_MAC, "verify PASS", "boot-volume -> %s" % VG_STUB, "slot on the live table: window",
                  "raw GPT head md5"):
            self.assertIn(s, t)


class Delete(Base):
    def test_argv_is_by_group_id_and_state_moves_to_history(self):
        self.sysm.accept_val = accept.accept_value(LEG_IID, SHA)
        self.assertEqual(self.go("delete-legacy"), 0, self.text())
        self.assertEqual([a for a in self.sysm.log if "deleteVolumeGroup" in a], [["diskutil", "apfs", "deleteVolumeGroup", VG_LEG]])
        self.assertEqual([a for a in self.sysm.log if a[:3] == ["diskutil", "apfs", "deleteVolume"]], [])
        self.assertFalse([v for v in self.sysm.vols if v[4] == VG_LEG])
        self.assertTrue([v for v in self.sysm.vols if v[4] == VG_MAC])
        self.assertTrue([v for v in self.sysm.vols if v[4] == VG_STUB])
        st = state_mod.load(self.state)
        self.assertEqual(st["nvram_owner"], VG_STUB)
        self.assertNotIn("adopted", st["install"])
        self.assertEqual(st["history"][-1]["legacy_removed"]["vgid"], VG_LEG)
        self.assertEqual(st["history"][-1]["legacy_removed"]["adopted"]["from_install_id"], LEG_IID.hex())
        self.assertIsNone(self.sysm.accept_val)
        self.assertIn("bputil -r %s" % VG_LEG, self.text())
        self.assertIn("leftover: /System/Volumes/Preboot/%s" % VG_LEG, self.text())
        self.assertIn("GPT unchanged", self.text())
        self.no_forbidden()

    def test_confirmation_word_is_exact(self):
        for w in ("", "yes", "delete", "DELETE-LEGACY"):
            self.setUp()
            self.assertEqual(self.go(w), 1)
            self.assertEqual(self.sysm.writes(), [])
            self.assertIn("not confirmed", self.text())

    def test_shield_wraps_only_the_deletion(self):
        self.assertEqual(self.go("delete-legacy"), 0)
        self.assertEqual(self.deps.events, ["shield-on", "shield-off"])

    def test_accept_of_another_install_is_kept(self):
        self.sysm.accept_val = accept.accept_value(OTHER_IID, SHA)
        self.assertEqual(self.go("delete-legacy"), 0)
        self.assertIsNotNone(self.sysm.accept_val)
        self.assertEqual([a for a in self.sysm.log if a[:2] == ["nvram", "-d"]], [])
        self.assertIn("not bound to the legacy install", self.text())

    def test_no_accept_stored_is_fine(self):
        self.assertEqual(self.go("delete-legacy"), 0)
        self.assertIn("none stored", self.text())

    def test_boot_proven_word_when_only_the_log_is_unreadable(self):
        self.deps.verify_result = (1, [SimpleNamespace(name="log-obslot", status="fail", detail="log unreadable: x"),
                                       SimpleNamespace(name="log-window", status="fail", detail="log unreadable: x")])
        self.assertEqual(self.go("boot-proven", "delete-legacy"), 0, self.text())
        self.assertEqual(len(self.ask.asked), 2)

    def test_boot_proven_wrong_word_refuses(self):
        self.deps.verify_result = (1, [SimpleNamespace(name="log-obslot", status="fail", detail="log unreadable: x")])
        self.assertEqual(self.go("yes", "delete-legacy"), 2)
        self.assertEqual(self.sysm.writes(), [])


class Locked(Base):
    def test_locked_refusal_is_a_clean_stop(self):
        self.sysm.dvg = "locked"
        self.assertEqual(self.go("delete-legacy"), 3, self.text())
        self.assertEqual(self.sysm.writes() and [a[2] for a in self.sysm.writes()], ["deleteVolumeGroup"])
        self.assertEqual(len([v for v in self.sysm.vols if v[4] == VG_LEG]), 2, "the group stays")
        self.assertIn("the group stays", self.text())
        self.assertNotIn("unlockVolume", " ".join(" ".join(a) for a in self.sysm.log))
        st = state_mod.load(self.state)
        self.assertEqual(st["install"]["adopted"]["from_vgid"], VG_LEG, "state untouched")
        self.assertNotIn("nvram_owner", st)
        self.no_forbidden()

    def test_locked_detected_by_the_volume_state_without_message(self):
        self.sysm.dvg = "other"  # a refusal whose text says nothing, volumes are locked
        real = self.sysm.__call__

        def silent(argv, **kw):
            r = real(argv, **kw)
            if argv[:3] == ["diskutil", "apfs", "deleteVolumeGroup"]:
                r.stderr = b"Error: -1"
            return r
        out = []
        rc = RL.run_remove_legacy(silent, Ask("delete-legacy"), out.append, VG_LEG, self.state, deps=self.deps)
        self.assertEqual(rc, 3)
        self.assertEqual([a for a in self.sysm.log if a[:3] == ["diskutil", "apfs", "deleteVolume"]], [])

    def test_unlock_only_with_the_flag_then_retry(self):
        self.sysm.dvg = "locked"
        real = self.sysm.__call__
        calls = {"n": 0}

        def retry(argv, **kw):
            if argv[:3] == ["diskutil", "apfs", "deleteVolumeGroup"]:
                calls["n"] += 1
                self.sysm.dvg = "ok" if not self.sysm.locked else "locked"
            return real(argv, **kw)
        out = []
        rc = RL.run_remove_legacy(retry, Ask("delete-legacy"), out.append, VG_LEG, self.state, unlock=True, deps=self.deps)
        self.assertEqual(rc, 0, out)
        self.assertEqual(calls["n"], 2)
        unl = [a[3] for a in self.sysm.log if a[:3] == ["diskutil", "apfs", "unlockVolume"]]
        self.assertEqual(len(unl), 2)
        self.assertFalse([v for v in self.sysm.vols if v[4] == VG_LEG])

    def test_unlock_failure_stops_cleanly(self):
        self.sysm.dvg = "locked"
        self.sysm.unlock_ok = False
        out = []
        rc = RL.run_remove_legacy(self.sysm, Ask("delete-legacy"), out.append, VG_LEG, self.state, unlock=True, deps=self.deps)
        self.assertEqual(rc, 3)
        self.assertEqual(len([v for v in self.sysm.vols if v[4] == VG_LEG]), 2)


class Fallback(Base):
    def setUp(self):
        super().setUp()
        self.sysm.locked = set()  # a refusal that is not about locked volumes

    def test_other_failure_deletes_system_then_data_by_uuid_after_renumbering(self):
        self.sysm.dvg = "other"
        data_dev_before = self.sysm.dev("leg_data")
        self.assertEqual(self.go("delete-legacy"), 0, self.text())
        dv = [a for a in self.sysm.log if a[:3] == ["diskutil", "apfs", "deleteVolume"]]
        self.assertEqual(len(dv), 2)
        self.assertEqual(dv[0][3], "disk3s5", "System first (its device at that moment)")
        self.assertEqual(dv[1][3], "disk3s4", "Data second: renumbered after the System volume went")
        self.assertEqual(data_dev_before, "disk3s4")
        self.assertFalse([v for v in self.sysm.vols if v[4] == VG_LEG])
        self.no_forbidden()

    def test_the_other_group_volumes_are_never_targets(self):
        self.sysm.dvg = "other"
        self.go("delete-legacy")
        targets = [a[3] for a in self.sysm.log if a[:3] == ["diskutil", "apfs", "deleteVolume"]]
        self.assertNotIn(self.sysm.dev("mac_sys"), targets)
        self.assertTrue(self.sysm.vol("mac_sys") and self.sysm.vol("mac_data") and self.sysm.vol("stub_sys"))

    def test_data_failure_after_system_is_reported_as_failed(self):
        self.sysm.dvg = "other"
        self.sysm.dv_fail = {"leg_data"}
        self.assertEqual(self.go("delete-legacy"), 4, self.text())
        self.assertIn("FAILED: deleteVolume", self.text())
        self.assertEqual(state_mod.load(self.state)["install"]["adopted"]["from_vgid"], VG_LEG)

    def test_volume_moved_to_another_group_stops_before_deleting_it(self):
        self.sysm.dvg = "other"
        real = self.sysm.__call__

        def swap(argv, **kw):
            if argv[:3] == ["diskutil", "apfs", "deleteVolumeGroup"]:
                self.sysm.vol("leg_sys")[4] = VG_MAC  # now in another group
            return real(argv, **kw)
        out = []
        rc = RL.run_remove_legacy(swap, Ask("delete-legacy"), out.append, VG_LEG, self.state, deps=self.deps)
        self.assertEqual(rc, 3)
        self.assertEqual([a for a in self.sysm.log if a[:3] == ["diskutil", "apfs", "deleteVolume"]], [])


class AfterChecks(Base):
    def test_gpt_md5_difference_is_verify_failed(self):
        self.deps.md5s = [("a" * 32, "b" * 32), ("a" * 32, "c" * 32)]
        self.assertEqual(self.go("delete-legacy"), 5)
        self.assertIn("VERIFY FAILED", self.text())
        self.assertIn("partition table changed", self.text())

    def test_stub_slot_no_longer_window(self):
        self.deps.verdicts = ["window", "apple-entries"]
        self.assertEqual(self.go("delete-legacy"), 5)
        self.assertIn("derives 'apple-entries'", self.text())

    def test_boot_volume_changed(self):
        real = self.sysm.__call__

        def flip(argv, **kw):
            if argv[:3] == ["diskutil", "apfs", "deleteVolumeGroup"]:
                self.sysm.fail_boot_change = True
            return real(argv, **kw)
        out = []
        self.assertEqual(RL.run_remove_legacy(flip, Ask("delete-legacy"), out.append, VG_LEG, self.state, deps=self.deps), 5)
        self.assertIn("boot-volume changed", "\n".join(out))

    def test_volume_still_there_is_verify_failed(self):
        real = self.sysm.__call__

        def noop(argv, **kw):
            if argv[:3] == ["diskutil", "apfs", "deleteVolumeGroup"]:
                return SimpleNamespace(returncode=0, stdout=b"", stderr=b"")
            return real(argv, **kw)
        out = []
        self.assertEqual(RL.run_remove_legacy(noop, Ask("delete-legacy"), out.append, VG_LEG, self.state, deps=self.deps), 5)
        self.assertIn("still there", "\n".join(out))


class VerbGuard(unittest.TestCase):
    def test_guard_refuses_the_forbidden_verbs(self):
        for argv in (["diskutil", "apfs", "deleteContainer", "disk3"], ["diskutil", "eraseVolume", "free", "free", "disk0s5"],
                     ["diskutil", "apfs", "resizeContainer", "disk0s2", "1"], ["diskutil", "apfs", "deleteVolume", "disk3s5"]):
            with self.assertRaises(Refused):
                planner.guard_argv(argv)

    def test_remove_legacy_exception_is_only_delete_volume(self):
        planner.guard_argv(["diskutil", "apfs", "deleteVolume", "disk3s5"], allow=planner.REMOVE_LEGACY_ALLOW)
        planner.guard_argv(["diskutil", "apfs", "deleteVolumeGroup", VG_LEG])
        for argv in (["diskutil", "apfs", "deleteContainer", "disk3"], ["diskutil", "eraseVolume", "free", "free", "disk0s5"],
                     ["diskutil", "eraseDisk", "APFS", "x", "disk0"]):
            with self.assertRaises(Refused):
                planner.guard_argv(argv, allow=planner.REMOVE_LEGACY_ALLOW)

    def test_the_module_never_names_the_container_or_erase_verbs(self):
        with open(os.path.join(SRC, "remove_legacy.py")) as f:
            src = f.read()
        for w in ("deleteContainer", "eraseVolume", "eraseDisk"):
            self.assertNotIn(w, src)

    def test_deletion_commands_go_through_the_guard(self):
        sysm = Sys()
        sysm.dvg = "other"
        sysm.locked = set()
        seen = []
        orig = planner.guard_argv
        planner.guard_argv = lambda argv, allow=(): (seen.append((list(argv), allow)), orig(argv, allow=allow))[1]
        try:
            tmp = tempfile.TemporaryDirectory()
            self.addCleanup(tmp.cleanup)
            st = os.path.join(tmp.name, "state.json")
            state_mod.save(st, {"install": {"vgid": VG_STUB, "adopted": {"from_vgid": VG_LEG, "from_install_id": LEG_IID.hex()}},
                                "handoff_done": True})
            os.makedirs(os.path.join(tmp.name, "work"))
            with open(os.path.join(tmp.name, "work", "seal.json"), "w") as f:
                json.dump({"vgid": VG_STUB, "install_id8": "abcdef01"}, f)
            RL.run_remove_legacy(sysm, Ask("delete-legacy"), lambda t: None, VG_LEG, st, deps=Deps(sysm))
        finally:
            planner.guard_argv = orig
        cmds = [a[0][1:3] for a in seen]
        self.assertIn(["apfs", "deleteVolumeGroup"], cmds)
        self.assertIn(["apfs", "deleteVolume"], cmds)
        self.assertTrue(all(a[1] == planner.REMOVE_LEGACY_ALLOW for a in seen))

    def test_planner_refuses_a_plan_with_a_forbidden_verb(self):
        p = planner.Plan(mode="new", actions=[planner.Action(("diskutil", "apfs", "deleteContainer", "disk3"), 1, True)])
        with self.assertRaises(Refused):
            planner._guard_plan(p)
        planner._guard_plan(planner.Plan(mode="new", actions=[planner.Action(("bputil", "-n", "-k", "-v", "x"), 2, True)]))


class Routing(unittest.TestCase):
    def test_main_routes_remove_legacy(self):
        out = []
        with self.assertRaises(SystemExit) as c:  # argparse: --legacy-vgid is required, so the parser of remove_legacy answered
            obmain.main(["remove-legacy"], run=lambda *a, **k: None, ask=lambda p: "", out=out.append)
        self.assertEqual(c.exception.code, 2)
        self.assertIn("remove-legacy", obmain.SUBCOMMANDS)


if __name__ == "__main__":
    unittest.main()
