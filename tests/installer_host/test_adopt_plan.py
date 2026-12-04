# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""`install --adopt <vgid>`: the stub is the only thing created, the area and the log are the existing install's.
Planner, partition plan, preflight and main on the synthetic two-gap disk. Synthetic data only."""
import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from fakes import MAC, VG_LEG, VG_MAC, VG_OB, Runner, apfs_plist, volume  # noqa: E402
from fakes import gptfake as F  # noqa: E402
import entry  # noqa: E402
import gptread  # noqa: E402
import osenum  # noqa: E402
import partition  # noqa: E402
import planner  # noqa: E402
import preflight  # noqa: E402
import stage1  # noqa: E402
import state  # noqa: E402
import sysinfo  # noqa: E402
import ui  # noqa: E402
from sysinfo import Refused  # noqa: E402
from test_stage1_main import Base, DEVICE, SI, table  # noqa: E402

COIH = b"Paired: yes\ncoih: 1a2b3c4d5e\nSecurity Mode: Permissive\n"
LEGACY = [("disk4", [volume("disk4s1", "m1n1boot", ["System"], VG_LEG)])]
OPTS = {"stub_bytes": 2_500_000_000, "esp_bytes": 500_000_000, "basic_bytes": 64_000_000_000}
ADOPT = {"area": F.AREA, "log": F.LOG}


def legacy_table(extra_groups=(), texts=None):
    c = MAC + LEGACY + list(extra_groups)
    t = {("diskutil", "apfs", "list", "-plist"): apfs_plist(c), ("bputil", "-d", "-v", VG_LEG): COIH}
    t.update(texts or {})
    return table(t)


def groups(containers, texts):
    import diskutil
    return osenum.groups(diskutil.parse_containers(apfs_plist(containers)), texts)


class Part(unittest.TestCase):
    def test_adopt_stub_alone_in_gap_a(self):
        pp = partition.plan(F.gpt(), [F.legacy_slot()], dict(OPTS, adopt=ADOPT))
        self.assertEqual([p.name for p in pp.parts], ["stub"])
        self.assertEqual([s.id for s in pp.steps], ["add-stub"])
        self.assertEqual(pp.parts[0].first, F.GAP_A[0])
        self.assertLessEqual(pp.parts[0].last, F.GAP_A[1])
        self.assertEqual(pp.area, F.AREA)
        self.assertEqual(pp.log, F.LOG)

    def test_adopt_creates_no_esp_msr_basic_winre_or_log(self):
        pp = partition.plan(F.gpt(), [F.legacy_slot()], dict(OPTS, adopt=ADOPT))
        for step in pp.steps:
            self.assertNotIn("%c12ccc" % "%", " ".join(step.cmd))
            self.assertNotEqual(step.kind, "format")
        self.assertEqual({p.name for p in pp.parts} & {"esp", "msr", "basic", "winre", "log"}, set())

    def test_adopt_without_a_log(self):
        slot = dict(F.legacy_slot(), mode=1, log_first=0, log_last=0)
        pp = partition.plan(F.gpt(), [slot], dict(OPTS, adopt={"area": F.AREA, "log": None}))
        self.assertIsNone(pp.log)
        self.assertEqual([p.name for p in pp.parts], ["stub"])

    def test_adopt_must_match_an_existing_slot(self):
        for ad in ({"area": (F.AREA[0], F.AREA[1] - 1), "log": F.LOG}, {"area": F.AREA, "log": (1, 2)}, {"area": None, "log": None}):
            with self.assertRaises(partition.PlanRefused, msg=ad):
                partition.plan(F.gpt(), [F.legacy_slot()], dict(OPTS, adopt=ad))
        with self.assertRaises(partition.PlanRefused):
            partition.plan(F.gpt(), [], dict(OPTS, adopt=ADOPT))

    def test_adopt_stub_that_fits_no_gap_refuses_and_creates_nothing_else(self):
        with self.assertRaises(partition.PlanRefused) as c:
            partition.plan(F.gpt(), [F.legacy_slot()], dict(OPTS, adopt=ADOPT, stub_bytes=2_700_000_000))
        self.assertIn("no-fit", str(c.exception))

    def test_adopt_with_resize_refused(self):
        with self.assertRaises(partition.PlanRefused):
            partition.plan(F.gpt(), [F.legacy_slot()], dict(OPTS, adopt=ADOPT, resize={"container_guid": "00", "new_bytes": 1 << 30, "min_bytes": 1 << 20}))


class Plan(unittest.TestCase):
    CH = {"backup_ack": True, "adopt": {"vgid": VG_LEG, "area": F.AREA, "log": F.LOG, "mode": 2}}

    def go(self, cont, choice=None, texts=None):
        import diskutil
        ap = apfs_plist(cont)
        g = osenum.groups(diskutil.parse_containers(ap), texts if texts is not None else {VG_LEG: COIH.decode()})
        return planner.plan(SI, b"", ap, g, choice or self.CH, DEVICE, {})

    def test_the_coih_refusal_skips_exactly_the_adopt_group(self):
        p = self.go(MAC + LEGACY)
        self.assertEqual(p.mode, "new")
        self.assertEqual(p.adopt["vgid"], VG_LEG)
        self.assertEqual(p.partition_opts["adopt"], {"area": F.AREA, "log": F.LOG})
        self.assertTrue(p.partition_opts["stub_only"])
        self.assertEqual([a.cmd[0] for a in p.actions if a.stage == 1][0], "ob:partition")
        self.assertIn(("bputil", "-n", "-k", "-v", "{vgid}"), [a.cmd for a in p.actions])

    def test_without_adopt_the_existing_group_still_refuses(self):
        with self.assertRaises(Refused):
            self.go(MAC + LEGACY, {"backup_ack": True})

    def test_adopt_refuses_other_coih_group(self):
        other = [("disk5", [volume("disk5s1", "OpenBoot", ["System"], VG_OB)])]
        with self.assertRaises(Refused) as c:
            self.go(MAC + LEGACY + other, texts={VG_LEG: COIH.decode(), VG_OB: COIH.decode()})
        self.assertIn("already exists", str(c.exception))
        with self.assertRaises(Refused):  # an OpenBoot-labelled group without coih also counts
            self.go(MAC + LEGACY + other, texts={VG_LEG: COIH.decode()})

    def test_adopt_refuses_unknown_group_no_coih_mode0_and_update(self):
        with self.assertRaises(Refused):
            self.go(MAC + LEGACY, dict(self.CH, adopt=dict(self.CH["adopt"], vgid=VG_OB)))
        with self.assertRaises(Refused):
            self.go(MAC + LEGACY, texts={VG_LEG: "Paired: yes\n"})
        with self.assertRaises(Refused):
            self.go(MAC + LEGACY, dict(self.CH, adopt=dict(self.CH["adopt"], mode=0)))
        with self.assertRaises(Refused):
            self.go(MAC + LEGACY, dict(self.CH, vgid=VG_LEG))


class Pre(unittest.TestCase):
    def facts(self, **kw):
        f = dict(invoker="user", console_is_admin=True, block_size=4096, raw_gpt=F.gpt(), tm_snapshots=False, pending_update=False,
                 adopt={"slot": F.legacy_slot(), "error": ""})
        f.update(kw)
        return f

    def g(self):
        return groups(MAC + LEGACY, {VG_LEG: COIH.decode()})

    def test_clean(self):
        r = preflight.run(SI, DEVICE, self.facts(), self.g(), {"adopt": VG_LEG})
        self.assertEqual(r.refusals, [])
        self.assertTrue(any("other-install-present" in w for w in r.warnings))

    def test_adopt_source_unreadable(self):
        r = preflight.run(SI, DEVICE, self.facts(adopt={"slot": None, "error": "two objects"}), self.g(), {"adopt": VG_LEG},
                          lambda g: self.fail("space check must not run"))
        self.assertEqual(r.refusals, ["adopt-source-unreadable"])
        self.assertIn("two objects", r.messages["adopt-source-unreadable"])
        self.assertIn("adopt-source-unreadable", preflight.run(SI, DEVICE, self.facts(adopt=None), self.g(), {"adopt": VG_LEG}).refusals)

    def test_adopt_mode0(self):
        r = preflight.run(SI, DEVICE, self.facts(adopt={"slot": dict(F.legacy_slot(), mode=0), "error": ""}), self.g(), {"adopt": VG_LEG})
        self.assertEqual(r.refusals, ["adopt-mode0"])

    def test_other_coih_group_still_refuses(self):
        other = [("disk5", [volume("disk5s1", "x", ["System"], VG_OB)])]
        g = groups(MAC + LEGACY + other, {VG_LEG: COIH.decode(), VG_OB: COIH.decode()})
        g = [x if x.vgid != VG_LEG else osenum.Group(**dict(x.__dict__, legacy=False)) for x in g]
        r = preflight.run(SI, DEVICE, self.facts(), g, {"adopt": VG_LEG})
        self.assertEqual(r.refusals, ["existing-openboot-%s" % VG_OB])

    def test_dry_run_continues_past_the_console_refusal(self):
        f = self.facts(console_is_admin=False)
        self.assertIn("not-admin-console", preflight.run(SI, DEVICE, f, self.g(), {"adopt": VG_LEG}).refusals)
        r = preflight.run(SI, DEVICE, f, self.g(), {"adopt": VG_LEG, "dry_run": True})
        self.assertEqual(r.refusals, [])
        self.assertTrue(any(w.startswith("would refuse (not-admin-console)") for w in r.warnings))
        # no other refusal is softened by --dry-run
        r = preflight.run(SI, DEVICE, self.facts(block_size=512), self.g(), {"adopt": VG_LEG, "dry_run": True})
        self.assertEqual(r.refusals, ["no-4096-lba"])


class Main(Base):
    ARGS_ADOPT = ["--adopt", VG_LEG]
    BASE = ["--device", os.path.join(os.path.dirname(os.path.dirname(HERE)), "devices", "t6050", "j716s.toml")]

    def hooks(self, slot=None, slots_error=None):
        h = super().hooks()
        disk = self.disk

        def slots():
            if slots_error:
                raise entry.EntryError(slots_error)
            return [(VG_LEG, slot if slot is not None else F.legacy_slot())]
        h["ob:partition"] = stage1.Env(disk.read_gpt, slots, entry.new_slot_ids, whole="disk0")
        return h

    def go(self, extra=(), t=None, **kw):
        kw.setdefault("hooks", self.hooks())
        return self.run_main(self.ARGS_ADOPT + list(extra), runner=Runner(t or legacy_table()), base=self.BASE, **kw)

    def test_adopt_prediction_source_apple_entries_new_window(self):
        rc = self.go(["--dry-run"])
        text = "\n".join(self.out)
        self.assertEqual(rc, 0, text)
        self.assertIn("prediction: %s -> apple-entries" % VG_LEG, text)
        self.assertIn("prediction: new -> window", text)
        self.assertIn("plan: stub", text)
        for n in ("esp ", "msr ", "basic", "winre", "log  "):
            self.assertNotIn("plan: %s" % n, text)
        self.assertIn("add-stub", text)
        self.assertNotIn("add-esp", text)
        self.assertEqual(self.disk.writes, 0)

    def test_adopt_creates_no_esp_end_to_end(self):
        before = F.gpt()
        rc = self.go(["--stop-before-handoff", "--no-backup"], ask=lambda p: ui.NO_BACKUP_WORD if "backup" in p else "install")
        self.assertEqual(rc, 0, self.out)
        after = self.disk.g
        self.assertEqual(len(after.entries), len(before.entries) + 1)
        old = {e.unique.hex(): e.raw for e in before.entries}
        new = [e for e in after.entries if e.unique.hex() not in old]
        self.assertEqual(len(new), 1)
        self.assertEqual(new[0].first, F.GAP_A[0])
        for e in after.entries:  # every old entry is byte-identical
            if e.unique.hex() in old:
                self.assertEqual(e.raw, old[e.unique.hex()])
        st = state.load(self.state)
        self.assertEqual(list(st["partition"]["created"]), ["stub"])
        self.assertEqual(st["partition"]["plan"]["area"], list(F.AREA))
        self.assertEqual(st["partition"]["plan"]["log"], list(F.LOG))
        self.assertEqual(self.calls, ["ob:build-stub", "ob:fill-slot", "ob:winprep", "ob:write-step2"])

    def test_adopt_refuses_mode0_slot(self):
        rc = self.go(["--dry-run"], hooks=self.hooks(slot=dict(F.legacy_slot(), mode=0)))
        self.assertEqual(rc, 2)
        self.assertTrue(any("REFUSED (adopt-mode0)" in x for x in self.out), self.out)
        self.assertEqual(self.disk.writes, 0)

    def test_adopt_refuses_unreadable_source(self):
        rc = self.go(["--dry-run"], hooks=self.hooks(slots_error="59 files, none matches"))
        self.assertEqual(rc, 2)
        text = "\n".join(self.out)
        self.assertIn("REFUSED (adopt-source-unreadable)", text)
        self.assertIn("59 files", text)

    def test_adopt_refuses_other_coih_group(self):
        other = [("disk5", [volume("disk5s1", "OpenBoot", ["System"], VG_OB)])]
        t = legacy_table(other, {("bputil", "-d", "-v", VG_OB): COIH})
        rc = self.go(["--dry-run"], t=t)
        self.assertEqual(rc, 2, self.out)
        self.assertTrue(any("existing-openboot-%s" % VG_OB in x for x in self.out), self.out)
        self.assertEqual(self.disk.writes, 0)

    def test_adopt_refuses_unknown_group_and_bad_combinations(self):
        self.assertEqual(self.go(["--dry-run"], t=table()), 2)  # no such group in this table
        self.assertTrue(any("to adopt" in x for x in self.out), self.out)
        for extra, cmd in ((["--vgid", VG_LEG], ()), (["--legacy-vgid", VG_LEG], ()), (["--stub-only"], ()), (["--shrink-to", "300GB"], ()),
                           ([], ("update",))):
            self.out.clear()
            self.assertEqual(self.go(["--dry-run"] + extra, cmd=cmd), 2, extra)
            self.assertTrue(any("--adopt belongs to" in x or "update needs" in x for x in self.out), (extra, self.out))

    def test_dry_run_past_console_refusal(self):
        t = legacy_table(texts={("stat", "-f", "%Su", "/dev/console"): b"root\n"})
        rc = self.go(["--dry-run"], t=t)
        text = "\n".join(self.out)
        self.assertEqual(rc, 0, text)
        self.assertIn("would refuse (not-admin-console)", text)
        self.assertIn("prediction: new -> window", text)
        # without --dry-run the same state refuses
        self.out.clear()
        rc = self.go([], t=t, ask=lambda _: self.fail("prompted"))
        self.assertEqual(rc, 2)
        self.assertTrue(any("REFUSED (not-admin-console)" in x for x in self.out))
        self.assertEqual(self.disk.writes, 0)

    def test_no_write_before_the_typed_word(self):
        rc = self.go([], ask=lambda _: "no")
        self.assertEqual(rc, 1)
        self.assertEqual(self.disk.writes, 0)


if __name__ == "__main__":
    unittest.main()
