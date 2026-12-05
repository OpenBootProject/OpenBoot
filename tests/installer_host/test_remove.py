# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""remove / remove --stub-only against a stateful fake diskutil that renumbers devices like the real one."""
import os
import plistlib
import sys
import unittest
import uuid
from types import SimpleNamespace

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(HERE)), "tools", "obinstall", "src"))

import gptread  # noqa: E402
import remove  # noqa: E402
from fakes import gptfake as F  # noqa: E402

VG_MAC = "AAAAAAAA-0000-0000-0000-000000000001"
VG_LEG = "CCCCCCCC-0000-0000-0000-000000000003"
VG_NEW = "EEEEEEEE-0000-0000-0000-000000000005"
G = lambda n: "00000000-0000-0000-0000-%012d" % n  # noqa: E731
APFS = "Apple_APFS"
ESP = "EFI"
WIN = "Microsoft Basic Data"


class FakeSystem:
    """Ordered partitions; dev names are re-assigned from the order after every deletion."""

    def __init__(self, entries, boot="disk3s1", sip_blocks_rm=False, fail_bless=False, bless_sets=True):
        self.entries = [dict(e) for e in entries]
        self.log = []
        self.boot = boot
        self.sip = sip_blocks_rm
        self.fail_bless = fail_bless
        self.bless_sets = bless_sets
        self.nvram = {}
        self.groups = {VG_MAC: "disk3", VG_LEG: "disk4", VG_NEW: "disk9"}  # vgid -> container ref
        self.decoy_name = {}
        self.booted_group = VG_MAC
        self.measured_delete = False  # False = a diskutil that leaves a Free store (also handled); True = measured on images and on the 4096-byte Mac17,8
        self.refuse_bare_apfs = False  # measured on the real Mac: eraseVolume refuses an APFS-typed partition with no container
        self.extra_group = None  # a volume of another group inside the new container

    def dev(self, i):
        return "disk0s%d" % (i + 1)

    def index_of_dev(self, d):
        for i in range(len(self.entries)):
            if self.dev(i) == d:
                return i
        return None

    def __call__(self, argv, capture_output=False, **kw):
        argv = list(argv)
        self.log.append(tuple(argv))
        ok = lambda out=b"": SimpleNamespace(returncode=0, stdout=out)  # noqa: E731
        bad = SimpleNamespace(returncode=1, stdout=b"")
        if argv[:3] == ["diskutil", "list", "-plist"]:
            parts = [{"DeviceIdentifier": self.dev(i), "Content": e["content"], "Size": e["size"],
                      "VolumeName": e.get("name", "")} for i, e in enumerate(self.entries)]
            return ok(plistlib.dumps({"AllDisksAndPartitions": [
                {"DeviceIdentifier": "disk0", "Size": 10 ** 12, "Partitions": parts}]}))
        if argv[:5] == ["ioreg", "-p", "IODeviceTree", "-l", "-n"]:
            if not self.booted_group:
                return ok(b'"chip-id" = <50600000>\n')
            return ok(('"apfs-preboot-uuid" = <"%s">\n"boot-uuid" = <"%s">\n' % (self.booted_group, self.booted_group)).encode())
        if argv[:3] == ["diskutil", "info", "-plist"]:
            i = self.index_of_dev(argv[3])
            if i is None:
                return bad
            return ok(plistlib.dumps({"DiskUUID": self.entries[i]["guid"]}))
        if argv[:3] == ["diskutil", "apfs", "list"]:
            cs = []
            for vg, ref in self.groups.items():
                store = next((self.dev(i) for i, e in enumerate(self.entries) if e.get("vgid") == vg), None)
                if store is None:
                    continue
                vols = [{"DeviceIdentifier": ref + "s1", "Name": "V", "Roles": ["System"], "APFSVolumeGroupID": vg,
                         "APFSVolumeUUID": vg}]
                if self.extra_group and vg == VG_NEW:
                    vols.append({"DeviceIdentifier": ref + "s9", "Name": "X", "Roles": ["System"],
                                 "APFSVolumeGroupID": self.extra_group, "APFSVolumeUUID": self.extra_group})
                cs.append({"ContainerReference": ref, "DesignatedPhysicalStore": store, "CapacityCeiling": 1,
                           "CapacityFree": 1, "Volumes": vols})
            return ok(plistlib.dumps({"Containers": cs}))
        if argv[:3] == ["diskutil", "apfs", "deleteContainer"]:
            ref = argv[3]
            vg = next((v for v, r in self.groups.items() if r == ref), None)
            if vg is None:
                return bad
            for e in list(self.entries):
                if e.get("vgid") == vg:
                    if self.measured_delete:
                        self.entries.remove(e)  # measured: deleteContainer removes the entry from the partition map
                    else:
                        e["content"] = "Free"  # the store stays as a partition until freed
            self.groups.pop(vg)
            return ok()
        if argv[:4] == ["diskutil", "eraseVolume", "free", "free"]:
            i = self.index_of_dev(argv[4])
            if i is None:
                return bad
            if self.refuse_bare_apfs and self.entries[i]["content"] == APFS and not self.entries[i].get("vgid"):
                return bad
            del self.entries[i]
            return ok()
        if argv[:2] == ["bless", "--setBoot"]:
            if self.fail_bless:
                return bad
            if self.bless_sets:
                self.boot = "disk3s1"
            return ok()
        if argv[:2] == ["bless", "--getBoot"]:
            return ok(("/dev/%s\n" % self.boot).encode())
        if argv[0] == "nvram":
            if argv[1] == "-d":
                self.nvram.pop(argv[2], None)
            else:
                k, v = argv[1].split("=", 1)
                self.nvram[k] = v
            return ok()
        if argv[0] == "rm":
            return bad if self.sip else ok()
        raise AssertionError("unexpected command %r" % (argv,))

    def guids(self):
        return [e["guid"] for e in self.entries]


def entries(with_decoy=False):
    e = [
        {"guid": G(1), "content": "Apple_APFS_ISC", "size": 5},
        {"guid": G(2), "content": APFS, "size": 400, "vgid": VG_MAC},
        {"guid": G(3), "content": APFS, "size": 100, "vgid": VG_LEG},
        {"guid": G(10), "content": APFS, "size": 2400, "vgid": VG_NEW},   # new stub store
        {"guid": G(11), "content": ESP, "size": 500},                      # new ESP
        {"guid": G(12), "content": "Microsoft Reserved", "size": 16, "name": "OBLLLOG"},  # log
        {"guid": G(13), "content": WIN, "size": 900},                      # Windows
        {"guid": G(4), "content": "Apple_APFS_Recovery", "size": 5},
    ]
    if with_decoy:
        e.insert(4, {"guid": G(99), "content": ESP, "size": 500, "name": "OpenBoot"})
    return e


def install(**kw):
    d = {"install_id": "i1", "vgid": VG_NEW, "stub_store_guid": G(10), "esp_guid": G(11), "log_guid": G(12),
         "windows_guids": [G(13)], "nvram_set": {"ob-default": None, "ob-autoboot": "1"}}
    d.update(kw)
    return d


OTHER = {"mount": "/Volumes/Mac", "dev": "disk3s1"}


class Ask:
    def __init__(self, *answers):
        self.a = list(answers)
        self.asked = []

    def __call__(self, prompt):
        self.asked.append(prompt)
        return self.a.pop(0) if self.a else ""


def go(sysm, ask, inst=None, **kw):
    out = []
    kw.setdefault("other", OTHER)
    rc = remove.run_remove(sysm, ask, out.append, inst or install(), **kw)
    return rc, out


def writes(sysm):
    return [c for c in sysm.log if c[0] in ("bless", "nvram", "rm") and c[1:2] != ["--getBoot"] or
            c[:3] in (("diskutil", "apfs", "deleteContainer"),) or c[:2] == ("diskutil", "eraseVolume")]


class TestRemove(unittest.TestCase):
    def test_bless_before_delete(self):
        s = FakeSystem(entries(), boot="disk9s1")
        rc, _ = go(s, Ask("remove", ""))
        self.assertEqual(rc, 0)
        verbs = [c[1] if c[0] == "bless" else c[2] if c[:2] == ("diskutil", "apfs") else c[1] for c in s.log
                 if c[0] == "bless" or c[:3] == ("diskutil", "apfs", "deleteContainer")]
        self.assertEqual(verbs, ["--setBoot", "--getBoot", "deleteContainer"])

    def test_no_delete_when_boot_volume_wrong(self):
        s = FakeSystem(entries(), boot="disk9s1", bless_sets=False)
        rc, out = go(s, Ask("remove", ""))
        self.assertEqual(rc, 3)
        self.assertFalse([c for c in s.log if c[0] == "diskutil" and c[1] in ("eraseVolume",) or
                          c[:3] == ("diskutil", "apfs", "deleteContainer")])
        self.assertEqual(s.guids(), [e["guid"] for e in entries()])

    def test_never_by_pattern(self):
        # a decoy ESP labelled OpenBoot sits next to the real one; a record without GUIDs selects nothing
        s = FakeSystem(entries(with_decoy=True), boot="disk9s1")
        rc, _ = go(s, Ask("remove", ""), inst={"vgid": VG_NEW})
        self.assertEqual(rc, 2)
        self.assertEqual(len(s.entries), 9)
        s = FakeSystem(entries(with_decoy=True), boot="disk9s1")
        rc, _ = go(s, Ask("remove", ""))
        self.assertEqual(rc, 0)
        self.assertIn(G(99), s.guids())

    def test_windows_only_with_second_typed(self):
        s = FakeSystem(entries(), boot="disk9s1")
        rc, out = go(s, Ask("remove", "yes"))
        self.assertEqual(rc, 0)
        self.assertIn(G(13), s.guids())
        s = FakeSystem(entries(), boot="disk9s1")
        rc, _ = go(s, Ask("remove", "remove-windows"))
        self.assertEqual(rc, 0)
        self.assertNotIn(G(13), s.guids())

    def test_legacy_refused(self):
        s = FakeSystem(entries(), boot="disk9s1")
        rc, out = go(s, Ask("remove"), legacy_vgid=VG_NEW)
        self.assertEqual(rc, 2)
        rc, out = go(s, Ask("remove"), inst=install(legacy=True))
        self.assertEqual(rc, 2)
        self.assertEqual(writes(s), [])

    def test_restores_only_own_nvram(self):
        s = FakeSystem(entries(), boot="disk9s1")
        g = "FD403708-AA82-4678-8ABD-058176114E5A:"
        s.nvram = {g + "ob-default": "legacy-thing", g + "ob-autoboot": "0", g + "ob-apple-accept": "keep", "other": "x"}
        rc, _ = go(s, Ask("remove", ""))
        self.assertEqual(rc, 0)
        self.assertEqual(s.nvram, {g + "ob-autoboot": "1", g + "ob-apple-accept": "keep", "other": "x"})

    def test_stub_only_rollback_returns_legacy_to_window(self):
        s = FakeSystem(entries(), boot="disk3s1")
        rc, _ = go(s, Ask("remove"), stub_only=True, other=None, predict=lambda: "window")
        self.assertEqual(rc, 0)
        self.assertEqual(s.guids(), [G(1), G(2), G(3), G(12), G(13), G(4)])
        self.assertFalse([c for c in s.log if c[0] in ("bless", "nvram", "rm") and c[1:] != ("--getBoot",)])
        s = FakeSystem(entries(), boot="disk3s1")
        rc, _ = go(s, Ask("remove"), stub_only=True, other=None, predict=lambda: "apple-entries")
        self.assertEqual(rc, 5)
        s = FakeSystem(entries())
        rc, _ = go(s, Ask("remove"), stub_only=True, other=None)
        self.assertEqual(rc, 2)

    def test_device_renumbering(self):
        s = FakeSystem(entries(), boot="disk9s1")
        rc, _ = go(s, Ask("remove", "remove-windows"))
        self.assertEqual(rc, 0)
        erased = [c[4] for c in s.log if c[:2] == ("diskutil", "eraseVolume")]
        # every erase targets the device that held the GUID at that moment: ESP, log, Windows shift down
        self.assertEqual(erased[0], "disk0s4")   # stub store
        self.assertEqual(erased[1], "disk0s4")   # ESP moved into its slot
        self.assertEqual(erased[2], "disk0s4")
        self.assertEqual(erased[3], "disk0s4")
        self.assertEqual(s.guids(), [G(1), G(2), G(3), G(4)])

    def test_iscpreboot_sip_blocked_reported(self):
        s = FakeSystem(entries(), boot="disk9s1", sip_blocks_rm=True)
        rc, out = go(s, Ask("remove", ""))
        self.assertEqual(rc, 0)
        self.assertTrue([o for o in out if "iSCPreboot" in o and "SIP" in o])

    def test_post_compare(self):
        class Tamper(FakeSystem):
            def __call__(self, argv, **kw):
                r = super().__call__(argv, **kw)
                if list(argv[:2]) == ["diskutil", "eraseVolume"]:
                    self.entries[0]["size"] += 1  # an unrelated entry changes behind our back
                return r
        s = Tamper(entries(), boot="disk9s1")
        rc, out = go(s, Ask("remove", ""))
        self.assertEqual(rc, 5)
        self.assertTrue([o for o in out if "VERIFY FAILED" in o])

    def test_not_confirmed_changes_nothing(self):
        s = FakeSystem(entries(), boot="disk9s1")
        rc, _ = go(s, Ask("no"))
        self.assertEqual(rc, 1)
        self.assertEqual(writes(s), [])

    def test_stale_record_refused(self):
        s = FakeSystem(entries(), boot="disk9s1")
        rc, _ = go(s, Ask("remove"), inst=install(stub_store_guid=G(2)))
        self.assertEqual(rc, 3)
        self.assertEqual(writes(s), [])

    def test_bless_check_compares_the_exact_device(self):
        s = FakeSystem(entries(), boot="disk3s11", bless_sets=False)  # disk3s11 contains "disk3s1"
        s.boot = "disk3s11"
        rc, _ = go(s, Ask("remove", ""))
        self.assertEqual(rc, 3)
        self.assertFalse([c for c in s.log if c[:3] == ("diskutil", "apfs", "deleteContainer") or c[:2] == ("diskutil", "eraseVolume")])

    def test_vgid_must_be_a_uuid(self):
        s = FakeSystem(entries(), boot="disk9s1")
        rc, _ = go(s, Ask("remove", ""), inst=install(vgid="../../Volumes/Mac"))
        self.assertEqual(rc, 2)
        self.assertEqual(writes(s), [])


def raw_table(sysm, mutate=None):
    """The raw whole-disk GPT of a FakeSystem: one entry per partition, unique GUID from its text GUID."""
    ents = []
    for i, e in enumerate(sysm.entries):
        first = 100_000 * int(e["guid"][-12:])  # a stable position per partition, whatever its index
        raw = F.G.entry(F.G.T_APFS if e["content"] == APFS else F.G.T_BASIC, uuid.UUID(e["guid"]).bytes_le, first,
                        first + e["size"] - 1, e.get("attr", 0))
        ents.append(raw)
    if mutate:
        ents = mutate(ents)
    return gptread.Gpt(10 ** 9, b"\x5a" * 16, tuple(gptread.Entry(i, r) for i, r in enumerate(ents)))


def created_install(sysm, parts=("stub", "esp", "log"), **kw):
    """The record stage 1 leaves: the raw entries of what it created and the unique GUIDs of the table before."""
    ids = {"stub": G(10), "esp": G(11), "log": G(12), "basic": G(13)}
    t = raw_table(sysm)
    created = {}
    for n in parts:
        e = next((x for x in t.entries if x.unique == uuid.UUID(ids[n]).bytes_le), None)
        if e is None:
            e = next(x for x in raw_table(FakeSystem(entries())).entries if x.unique == uuid.UUID(ids[n]).bytes_le)
        created[n] = {"guid": e.unique.hex(), "raw": e.raw.hex()}
    before = {uuid.UUID(G(n)).bytes_le.hex(): "" for n in (1, 2, 3, 4)}
    d = {"vgid": VG_NEW, "created": created, "before": before, "protected": [], "nvram_set": {}}
    d.update(kw)
    return d


class TestRemoveCreated(unittest.TestCase):
    """The record stage 1 wrote (F3/F6): delete the recorded subset, only byte-identical entries, nothing else."""

    def go(self, s, ask, inst, **kw):
        out = []
        kw.setdefault("other", OTHER)
        s.measured_delete = True  # measured (image and 4096-byte internal disk): deleteContainer removes the store's entry
        kw.setdefault("raw_reader", lambda: raw_table(s))
        rc = remove.run_remove(s, ask, out.append, inst, **kw)
        return rc, out

    def test_stub_only_deletes_stub_esp_and_log(self):
        s = FakeSystem(entries(), boot="disk3s1")
        s.measured_delete = True
        rc, out = self.go(s, Ask("remove"), created_install(s), stub_only=True, other=None, predict=lambda: "window")
        self.assertEqual(rc, 0, out)
        self.assertEqual(s.guids(), [G(1), G(2), G(3), G(13), G(4)])  # Windows partition untouched in --stub-only

    def test_stub_only_with_the_esp_missing_deletes_what_exists(self):
        ents = [e for e in entries() if e["guid"] != G(11)]  # interrupted between the stub and the ESP
        s = FakeSystem(ents, boot="disk3s1")
        inst = created_install(s, parts=("stub",))
        rc, out = self.go(s, Ask("remove"), inst, stub_only=True, other=None, predict=lambda: "window")
        self.assertEqual(rc, 0, out)
        self.assertEqual(s.guids(), [G(1), G(2), G(3), G(12), G(13), G(4)])

    def test_stub_only_with_a_recorded_esp_but_no_stub_container(self):
        ents = [e for e in entries() if e["guid"] not in (G(10),)]
        s = FakeSystem(ents, boot="disk3s1")
        inst = created_install(s, parts=("esp",))
        rc, out = self.go(s, Ask("remove"), inst, stub_only=True, other=None, predict=lambda: "window")
        self.assertEqual(rc, 0, out)
        self.assertNotIn(G(11), s.guids())

    def test_bare_apfs_typed_partition_is_reported_not_forced(self):
        ents = [dict(e, vgid=None) if e["guid"] == G(10) else e for e in entries()]  # stage 1 stopped before the container
        s = FakeSystem(ents, boot="disk3s1")
        s.refuse_bare_apfs = True
        rc, out = self.go(s, Ask("remove"), created_install(s, parts=("stub", "esp", "log")), stub_only=True, other=None,
                          predict=lambda: "window")
        self.assertEqual(rc, 4, out)
        self.assertTrue(any("no APFS container is on it" in l for l in out), out)
        self.assertIn(G(10), s.guids())
        self.assertFalse([c for c in s.log if c[:3] == ("diskutil", "apfs", "deleteContainer")])
        self.assertEqual(len([c for c in s.log if c[:2] == ("diskutil", "eraseVolume")]), 1)  # nothing else was tried

    def test_works_when_deletecontainer_removes_the_entry(self):
        s = FakeSystem(entries(), boot="disk3s1")
        s.measured_delete = True
        rc, _ = self.go(s, Ask("remove", ""), created_install(s, parts=("stub", "esp", "log")), predict=None)
        self.assertEqual(rc, 0)

    def test_guid_of_the_table_before_is_refused(self):
        s = FakeSystem(entries(), boot="disk3s1")
        inst = created_install(s)
        e = next(x for x in raw_table(s).entries if x.unique == uuid.UUID(G(2)).bytes_le)
        inst["created"]["esp"] = {"guid": e.unique.hex(), "raw": e.raw.hex()}  # an edited record naming a legacy entry
        rc, out = self.go(s, Ask("remove"), inst, stub_only=True, other=None, predict=lambda: "window")
        self.assertEqual(rc, 3)
        self.assertEqual(writes(s), [])
        self.assertIn(G(2), s.guids())

    def test_entry_that_is_not_byte_identical_is_refused(self):
        s = FakeSystem(entries(), boot="disk3s1")
        inst = created_install(s)
        s.entries[4]["attr"] = 1  # the ESP entry changed since it was recorded
        rc, out = self.go(s, Ask("remove"), inst, stub_only=True, other=None, predict=lambda: "window")
        self.assertEqual(rc, 3)
        self.assertEqual(writes(s), [])

    def test_stub_only_refused_when_boot_volume_is_in_the_stub_container(self):
        s = FakeSystem(entries(), boot="disk9s1")
        rc, _ = self.go(s, Ask("remove"), created_install(s), stub_only=True, other=None, predict=lambda: "window")
        self.assertEqual(rc, 3)
        self.assertFalse([c for c in s.log if c[:3] == ("diskutil", "apfs", "deleteContainer")])

    def test_overlap_with_another_installs_area_is_refused(self):
        s = FakeSystem(entries(), boot="disk3s1")
        inst = created_install(s, protected=[[1, 10 ** 8]])
        rc, _ = self.go(s, Ask("remove"), inst, stub_only=True, other=None, predict=lambda: "window")
        self.assertEqual(rc, 3)
        self.assertEqual(writes(s), [])

    def test_container_of_the_running_system_is_refused(self):
        s = FakeSystem(entries(), boot="disk3s1")
        s.booted_group = VG_NEW
        rc, _ = self.go(s, Ask("remove"), created_install(s), stub_only=True, other=None, predict=lambda: "window")
        self.assertEqual(rc, 3)
        self.assertEqual(writes(s), [])

    def test_unknown_running_group_is_refused(self):
        s = FakeSystem(entries(), boot="disk3s1")
        s.booted_group = ""  # /chosen has no apfs-preboot-uuid: fail closed
        rc, _ = self.go(s, Ask("remove"), created_install(s), stub_only=True, other=None, predict=lambda: "window")
        self.assertEqual(rc, 3)
        self.assertEqual(writes(s), [])

    def test_container_holding_another_group_is_refused(self):
        s = FakeSystem(entries(), boot="disk3s1")
        s.extra_group = VG_LEG
        rc, _ = self.go(s, Ask("remove"), created_install(s), stub_only=True, other=None, predict=lambda: "window")
        self.assertEqual(rc, 3)
        self.assertEqual(writes(s), [])

    def test_raw_remainder_is_compared_byte_for_byte(self):
        class Tamper(FakeSystem):
            def __call__(self, argv, **kw):
                r = super().__call__(argv, **kw)
                if list(argv[:2]) == ["diskutil", "eraseVolume"]:
                    self.entries[0]["attr"] = 7  # same Content and Size, different raw entry
                return r
        s = Tamper(entries(), boot="disk3s1")
        rc, out = self.go(s, Ask("remove"), created_install(s), stub_only=True, other=None, predict=lambda: "window")
        self.assertEqual(rc, 5)

    def test_record_without_a_raw_reader_is_refused(self):
        s = FakeSystem(entries(), boot="disk3s1")
        out = []
        rc = remove.run_remove(s, Ask("remove"), out.append, created_install(s), stub_only=True, predict=lambda: "window")
        self.assertEqual(rc, 2)
        self.assertEqual(writes(s), [])

    def test_state_is_retired_after_a_successful_remove_only(self):
        import json
        import tempfile
        import state as state_mod
        with tempfile.TemporaryDirectory() as d:
            sp = os.path.join(d, "state.json")
            full = {"partition": {"status": "complete"}, "partitioned": True, "ready_for_handoff": True, "stub": {"vgid": VG_NEW},
                    "keep": 1}
            state_mod.save(sp, dict(full))
            s = FakeSystem(entries(), boot="disk3s1")
            rc, out = self.go(s, Ask(""), created_install(s), stub_only=True, other=None, predict=lambda: "window", state_path=sp)
            self.assertEqual(rc, 1)                                   # not confirmed: nothing changed, state kept
            self.assertEqual(state_mod.load(sp), full)
            rc, out = self.go(s, Ask("remove"), created_install(s), stub_only=True, other=None, predict=lambda: "window", state_path=sp)
            self.assertEqual(rc, 0, out)
            st = state_mod.load(sp)
            self.assertEqual(st["keep"], 1)
            for k in ("partition", "partitioned", "ready_for_handoff", "stub"):
                self.assertNotIn(k, st)
            self.assertEqual(st["history"][0]["partition"], {"status": "complete"})

    def test_state_record_is_assembled_from_the_stage1_state(self):
        st = {"partition": {"plan": {"before": {"aa": "bb"}, "protected": [[1, 2]]},
                            "created": {"stub": {"guid": "cc", "raw": "dd"}}}}
        inst = remove.install_record(st)
        self.assertEqual((inst["created"], inst["before"], inst["protected"]), (st["partition"]["created"], {"aa": "bb"}, [[1, 2]]))



class StubOnlyRealGate(unittest.TestCase):
    """Review 2 H1: `obinstall remove --stub-only` driven through main.main with NO injected predict builds the real prediction gate
    (legacy slots read from the remaining OpenBoot groups, the live raw table, the verdict of every one must be window)."""

    def run_main(self, slots, verdict="window"):
        import tempfile
        from unittest import mock
        import main as obmain
        import state as st
        s = FakeSystem(entries(), boot="disk3s1")
        s.measured_delete = True
        inner = s.__call__
        calls = []

        def runner(argv, **kw):
            if list(argv)[:2] == ["bputil", "-d"]:
                calls.append(argv)
                return SimpleNamespace(returncode=0, stdout=b"Paired\ncoih: 55AD19C8D77F\n")
            return inner(argv, **kw)
        c = created_install(s)
        path = os.path.join(tempfile.mkdtemp(), "state.json")
        st.save(path, {"install": {"vgid": VG_NEW, "nvram_set": {}},
                       "partition": {"created": c["created"], "plan": {"before": c["before"], "protected": []}}})
        out = []
        with mock.patch("accept.read_gpt", lambda run, disk="disk0": raw_table(s)), \
                mock.patch("entry.existing_slots", lambda groups, *a, **k: slots(groups)), \
                mock.patch("predict.verdict_for", lambda slot, gpt: verdict):
            rc = obmain.main(["remove", "--stub-only", "--state", path], run=runner, ask=Ask("remove"), out=out.append)
        return rc, out, calls

    def test_real_gate_passes_on_window(self):
        rc, out, calls = self.run_main(lambda groups: [(g.vgid, {}) for g in groups if g.coih])
        self.assertFalse(any("needs the prediction gate" in l for l in out), out)
        self.assertEqual(rc, 0, out)
        self.assertTrue(calls)  # it read the boot policy of the groups

    def test_real_gate_refuses_other_verdict(self):
        rc, out, _ = self.run_main(lambda groups: [(g.vgid, {}) for g in groups if g.coih], verdict="apple-entries")
        self.assertEqual(rc, 5, out)

    def test_real_gate_refuses_when_no_install_is_left_to_check(self):
        rc, out, _ = self.run_main(lambda groups: [])
        self.assertEqual(rc, 5, out)

    def test_real_gate_refuses_unreadable_slot(self):
        import accept

        def bad(groups):
            raise accept.Refused("no object")
        rc, out, _ = self.run_main(bad)
        self.assertEqual(rc, 5, out)


if __name__ == "__main__":
    unittest.main()
