# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""IC1: `--placement container`. The planner (no partition, 1TR kit action), `partition.plan` (container choice, free space, store
checks), the strict prediction (the GPT may not change, `apple-entries` refuses), stage 1's container record, resume, drift refusals,
hostile records, the record shape `remove` accepts, and the main flow on the fake system. Synthetic data only; no command that
changes a disk is ever run (the fake disk counts writes and must stay at zero)."""
import hashlib
import os
import plistlib
import sys
import unittest
import uuid

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from fakes import MAC, VG_LEG, VG_MAC, Runner, apfs_plist, volume  # noqa: E402
from fakes import gptfake as F  # noqa: E402
import gptread  # noqa: E402
import hooks as hk  # noqa: E402
import main as obmain  # noqa: E402
import partition  # noqa: E402
import planner  # noqa: E402
import predict  # noqa: E402
import remove  # noqa: E402
import stage1  # noqa: E402
import state  # noqa: E402
import entry  # noqa: E402
import ui  # noqa: E402
from sysinfo import Refused  # noqa: E402
from test_adopt_plan import COIH, DEVICE, LEGACY, SI, Plan as _AdoptPlanBase, groups, legacy_table  # noqa: E402,F401
from test_stage1_main import Base  # noqa: E402
import test_stub_container as TSC  # noqa: E402

GB = 1_000_000_000
ADOPT = {"area": F.AREA, "log": F.LOG}
CONT = {"ref": "disk3", "store": "disk0s2", "free": 100 * GB}
OPTS = {"stub_bytes": 2_500_000_000, "esp_bytes": 500_000_000, "basic_bytes": 64_000_000_000, "stub_only": True,
        "no_log": False, "adopt": ADOPT, "placement": "container", "container": CONT}
CH = {"backup_ack": True, "adopt": {"vgid": VG_LEG, "area": F.AREA, "log": F.LOG, "mode": 2}, "placement": "container", "container": CONT}


def rd(path):
    with open(path) as f:
        return f.read()


def wr(path, data, mode="w"):
    with open(path, mode) as f:
        f.write(data)


def opts(**kw):
    o = dict(OPTS)
    o.update(kw)
    return o


def plan(gpt=None, o=None, slots=None):
    return partition.plan(gpt or F.gpt(), [F.legacy_slot()] if slots is None else slots, o or OPTS)


class PartitionPlan(unittest.TestCase):
    def test_no_command_no_partition_the_adopted_window_and_the_store(self):
        pp = plan()
        self.assertEqual((pp.steps, pp.parts), ([], []))
        self.assertEqual((pp.area, pp.log), (F.AREA, F.LOG))
        self.assertEqual(pp.container["ref"], "disk3")
        self.assertEqual(pp.container["store_guid"], str(uuid.UUID(bytes_le=F.G.uid(11))).upper())  # the container entry of the table
        self.assertEqual(pp.before, {e.unique.hex(): e.raw.hex() for e in F.gpt().entries})
        self.assertTrue(any("no partition is created" in w for w in pp.warnings))

    def test_simulated_table_is_the_table(self):
        g = F.gpt()
        self.assertEqual(gptread.encode(partition.simulate(g, plan(g))), gptread.encode(g))

    def test_dict_round_trip(self):
        pp = plan()
        pp2 = partition.PartPlan.from_dict(pp.to_dict())
        self.assertEqual(pp2.to_dict(), pp.to_dict())
        self.assertEqual(pp2.container, pp.container)
        self.assertIsNone(partition.PartPlan.from_dict(dict(pp.to_dict(), container=None)).container)

    def test_needs_adopt_and_refuses_resize(self):
        for o in (dict(OPTS, adopt=None), dict(OPTS, adopt={"area": None, "log": None}),
                  dict(OPTS, resize={"container_guid": "00", "new_bytes": 1 << 30, "min_bytes": 1 << 20})):
            with self.assertRaises(partition.PlanRefused, msg=o):
                plan(o=o)

    def test_adopt_must_be_an_existing_slot(self):
        with self.assertRaises(partition.PlanRefused):
            plan(o=opts(adopt={"area": (F.AREA[0], F.AREA[1] - 1), "log": F.LOG}))
        with self.assertRaises(partition.PlanRefused):
            plan(slots=[])

    def test_free_space_budget_and_reserve(self):
        need = partition.CONTAINER_BUDGET_BYTES + partition.CONTAINER_RESERVE_BYTES
        self.assertEqual(plan().container["need"], need)
        plan(o=opts(container=dict(CONT, free=need)))            # exactly enough
        with self.assertRaises(partition.PlanRefused) as c:
            plan(o=opts(container=dict(CONT, free=need - 1)))
        self.assertTrue(str(c.exception).startswith("no-space"))
        with self.assertRaises(partition.PlanRefused):
            plan(o=opts(container=dict(CONT, free=3 * GB)))      # the clone budget alone is not enough: the reserve counts

    def test_low_free_after_install_warns_without_refusing(self):
        pp = plan(o=opts(container=dict(CONT, free=25 * GB)))
        self.assertTrue(any("low free space" in w for w in pp.warnings), pp.warnings)
        self.assertFalse(any("low free space" in w for w in plan().warnings))

    def test_bad_container_choices_refuse(self):
        bad = ({"ref": "disk3; rm", "store": "disk0s2", "free": 100 * GB}, {"ref": "disk3", "store": "disk0s99", "free": 100 * GB},
               {"ref": "disk3", "store": "../x", "free": 100 * GB}, {"ref": "disk3", "store": "disk0s2", "free": "lots"},
               {"ref": "disk3", "store": "disk0s2", "free": True}, {"ref": "disk3", "store": "disk0s2"}, None, "disk3")
        for c in bad:
            with self.assertRaises(partition.PlanRefused, msg=c):
                plan(o=opts(container=c))

    def test_store_must_be_apfs_and_outside_every_window(self):
        with self.assertRaises(partition.PlanRefused) as c:   # disk0s3 is the legacy ESP
            plan(o=opts(container=dict(CONT, store="disk0s3")))
        self.assertIn("not an APFS", str(c.exception))
        inside = F.base_entries() + [F.G.entry(F.G.T_APFS, F.G.uid(77), 30_200_000, 30_300_000, 0, "InArea")]
        g = F.gpt(inside)
        order = sorted(g.entries, key=lambda e: e.first)
        n = [e.index for e in order].index(len(inside) - 1) + 1
        with self.assertRaises(partition.PlanRefused) as c:
            plan(g, opts(container=dict(CONT, store="disk0s%d" % n)), slots=[F.legacy_slot(g)])
        self.assertIn("inside an install", str(c.exception))


class Planner(unittest.TestCase):
    def go(self, choice=None, texts=None):
        import diskutil
        ap = apfs_plist(MAC + LEGACY)
        g = __import__("osenum").groups(diskutil.parse_containers(ap), texts if texts is not None else {VG_LEG: COIH.decode()})
        return planner.plan(SI, b"", ap, g, choice or CH, DEVICE, {})

    def test_actions_have_the_kit_after_step2_and_no_partition_verb(self):
        p = self.go()
        s1 = [a.cmd[0] for a in p.actions if a.stage == 1]
        self.assertEqual(s1, ["ob:partition", "ob:build-stub", "ob:fill-slot", "ob:winprep", "ob:write-step2", "ob:write-1tr-kit"])
        self.assertEqual(p.partition_opts["placement"], "container")
        self.assertEqual(p.partition_opts["container"], CONT)
        self.assertIn(("bputil", "-n", "-k", "-v", "{vgid}"), [a.cmd for a in p.actions])
        for a in p.actions:
            planner.guard_argv(a.cmd)
            self.assertNotIn("addPartition", a.cmd)

    def test_gap_plan_has_no_kit(self):
        p = self.go(dict(CH, placement="gap"))
        self.assertNotIn("ob:write-1tr-kit", [a.cmd[0] for a in p.actions])
        self.assertNotIn("placement", p.partition_opts)

    def test_refuses_without_adopt_stub_only_or_resize(self):
        with self.assertRaises(Refused):
            self.go({"backup_ack": True, "placement": "container", "container": CONT})
        with self.assertRaises(Refused):
            self.go(dict(CH, stub_only=True))
        with self.assertRaises(Refused):
            self.go(dict(CH, resize={"container_guid": "00", "new_bytes": 1, "min_bytes": 1}))


class Strict(unittest.TestCase):
    def env(self, g, slots=None):
        return stage1.Env(lambda: g, lambda: [(VG_LEG, F.legacy_slot())] if slots is None else slots, entry.new_slot_ids, whole="disk0")

    def test_apple_entries_passes_gap_placement_and_refuses_container(self):
        ents = F.base_entries() + [F.G.entry(F.G.T_APFS, F.G.uid(55), 40_100_000, 40_200_000, 0, "NewApple")]
        g = F.gpt(ents)
        v = predict.verdict_for(F.legacy_slot(), g)
        self.assertEqual(v, "apple-entries")
        self.assertTrue(predict.run(g, [("x", F.legacy_slot())])[0].allowed)
        with self.assertRaises(predict.PredictRefused):
            predict.run(g, [("x", F.legacy_slot())], "before-write", predict.STRICT)

    def test_unchanged_table_is_window_for_the_old_and_the_new_slot(self):
        e = self.env(F.gpt())
        pp = plan()
        vs = predict.run(F.gpt(), stage1._all_slots(e, F.gpt(), pp), "before-write", predict.STRICT)
        self.assertEqual([(v.install, v.verdict) for v in vs], [(VG_LEG, "window"), ("new", "window")])


class StageOne(Base):
    def setUp(self):
        super().setUp()
        self.out = []

    def env(self, g=None, slots=None, disk=None):
        self.disk = disk or F.FakeDisk(g or F.gpt())
        return stage1.Env(self.disk.read_gpt, lambda: [(VG_LEG, F.legacy_slot())] if slots is None else slots, entry.new_slot_ids, whole="disk0")

    def run_p(self, env, o=None):
        return stage1.run_container_placement(env, self.state, o or OPTS, self.out.append)

    def test_happy_path_records_and_runs_nothing(self):
        env = self.env()
        self.assertEqual(self.run_p(env), 0, self.out)
        self.assertEqual(self.disk.writes, 0)
        self.assertEqual(self.disk.log, [])
        st = state.load(self.state)
        p = st["partition"]
        raw = gptread.encode(F.gpt())
        self.assertEqual((p["placement"], p["status"], p["container_ref"]), ("container", "complete", "disk3"))
        self.assertEqual(p["container_store_guid"], plan().container["store_guid"])
        self.assertEqual(p["gpt_sha256"], hashlib.sha256(raw).hexdigest())
        self.assertEqual(p["gpt_md5"], hashlib.md5(raw).hexdigest())
        self.assertEqual((p["created"], p["done"], p["plan"]["steps"], p["plan"]["parts"]), ({}, [], [], []))
        self.assertEqual([v[1] for v in p["verdicts"]], ["window", "window"])
        self.assertTrue(st["partitioned"])
        self.assertEqual(hk.container_placement(p), "disk3")
        self.assertEqual(remove.install_record(st), {})   # nothing in it can select a partition for removal

    def test_resume_is_a_no_op_while_the_table_is_unchanged(self):
        env = self.env()
        self.run_p(env)
        before = rd(self.state)
        self.out.clear()
        self.assertEqual(self.run_p(env), 0)
        self.assertEqual(rd(self.state), before)
        self.assertTrue(any("already recorded" in x for x in self.out))

    def test_resume_refuses_when_the_gpt_drifted(self):
        self.run_p(self.env())
        g = F.gpt(F.base_entries() + [F.G.entry(F.G.T_BASIC, F.G.uid(88), 40_750_000, 40_760_000, 0, "x")])
        self.out.clear()
        self.assertEqual(self.run_p(self.env(g)), 2)
        self.assertTrue(any("changed between runs" in x and "remove --stub-only" in x for x in self.out), self.out)

    def test_apple_entries_refuses_before_anything_is_recorded(self):
        g = F.gpt(F.base_entries() + [F.G.entry(F.G.T_APFS, F.G.uid(55), 40_100_000, 40_200_000, 0, "NewApple")])
        self.assertEqual(self.run_p(self.env(g)), 2)
        self.assertTrue(any("prediction" in x and "refused" in x for x in self.out), self.out)
        self.assertFalse(os.path.exists(self.state))

    def test_no_space_refuses_and_records_nothing(self):
        self.assertEqual(self.run_p(self.env(), opts(container=dict(CONT, free=10 * GB))), 2)
        self.assertTrue(any("no-space" in x for x in self.out))
        self.assertFalse(os.path.exists(self.state))

    def test_unreadable_disk_refuses(self):
        def boom():
            raise RuntimeError("raw read refused")
        self.assertEqual(self.run_p(stage1.Env(boom, lambda: [], entry.new_slot_ids)), 2)
        self.assertFalse(os.path.exists(self.state))

    def test_hostile_stored_records(self):
        self.run_p(self.env())
        good = state.load(self.state)
        cases = {
            "gap record": lambda p: p.update(placement="gap"),
            "no placement": lambda p: p.pop("placement"),
            "created entry": lambda p: p.update(created={"stub": {"guid": "00" * 16, "raw": ""}}),
            "plan step": lambda p: p["plan"].update(steps=[["x", "add", ["diskutil", "addPartition"], "stub", None]]),
            "plan part": lambda p: p["plan"].update(parts=[["stub", "00" * 16, 1, 2]]),
            "other container": lambda p: p.update(container_ref="disk5"),
            "incomplete": lambda p: p.update(status="applying"),
            "no digest": lambda p: p.pop("gpt_sha256"),
        }
        for name, mut in cases.items():
            st = state.load(self.state)
            mut(st["partition"])
            state.save(self.state, st)
            self.out.clear()
            self.assertEqual(self.run_p(self.env()), 2, name)
            self.assertTrue(any("partition record" in x for x in self.out), (name, self.out))
            state.save(self.state, good)

    def test_recheck_ok_and_drift(self):
        env = self.env()
        self.run_p(env)
        self.assertEqual(stage1.recheck_container(env, self.state, OPTS, self.out.append), 0)
        g = F.gpt(F.base_entries() + [F.G.entry(F.G.T_BASIC, F.G.uid(88), 40_750_000, 40_760_000, 0, "x")])
        self.out.clear()
        self.assertEqual(stage1.recheck_container(self.env(g), self.state, OPTS, self.out.append), 4)
        self.assertTrue(any("GPT changed" in x and "remove --stub-only" in x for x in self.out), self.out)

    def test_recheck_without_a_record_stops(self):
        self.assertEqual(stage1.recheck_container(self.env(), self.state, OPTS, self.out.append), 4)

    def test_run_partition_dispatches_and_never_calls_the_runner(self):
        env = self.env()

        def run(*a, **k):
            raise AssertionError("no command may run in container placement")
        self.assertEqual(stage1.run_partition(run, env, self.state, OPTS, self.out.append), 0, self.out)
        self.assertEqual(state.load(self.state)["partition"]["placement"], "container")

    def test_preview_prints_the_container_and_no_step(self):
        stage1.preview(self.env(), OPTS, self.out.append)
        text = "\n".join(self.out)
        self.assertIn("container disk3", text)
        self.assertIn("prediction: new -> window", text)
        self.assertNotIn("plan: step", text)


class RecordShape(TSC.Hooks):
    """The install record the real hooks make on top of stage 1's container record is the shape `remove` accepts."""

    def setUp(self):
        super().setUp()
        e = stage1.Env(lambda: F.gpt(), lambda: [(TSC.LEG_VG, F.legacy_slot())], entry.new_slot_ids, whole="disk0")
        os.remove(self.state)
        o = opts(container={"ref": TSC.CONT, "store": "disk0s2", "free": 100 * GB})
        self.assertEqual(stage1.run_container_placement(e, self.state, o, self.out.append), 0, self.out)

    def test_install_record_after_build_is_accepted_by_remove(self):
        s = self.build()
        st = state.load(self.state)
        inst = remove.install_record(st)
        self.assertEqual(remove._container_record_problem(inst), "")
        self.assertEqual(inst["container_ref"], TSC.CONT)
        self.assertEqual(inst["container_store_guid"], st["partition"]["container_store_guid"])
        self.assertEqual(inst["stub_volume_uuids"], [s.data_uuid, s.system_uuid])
        for k in ("created", "before", "protected", "stub_store_guid", "esp_guid", "log_guid", "windows_guids"):
            self.assertNotIn(k, inst)

    def test_hostile_install_records_are_refused_by_remove(self):
        self.build()
        base = remove.install_record(state.load(self.state))
        for k, v in (("created", {"stub": {"guid": "00" * 16}}), ("stub_store_guid", "X"), ("esp_guid", "X"), ("log_guid", "X"),
                     ("windows_guids", ["X"]), ("vgid", "not-a-uuid"), ("stub_volume_uuids", []), ("stub_volume_uuids", ["x"]),
                     ("adopted", {}), ("placement", "gap")):
            self.assertNotEqual(remove._container_record_problem(dict(base, **{k: v})), "", k)
        dup = list(base["stub_volume_uuids"])
        self.assertNotEqual(remove._container_record_problem(dict(base, stub_volume_uuids=[dup[0], dup[0]])), "")


class MainFlow(Base):
    BUNDLE = "/nonexistent/member-list"   # hooks are injected in these tests, the directory is never read
    DEV = ["--device", os.path.join(os.path.dirname(os.path.dirname(HERE)), "devices", "t6050", "j716s.toml")]

    def hooks(self, slot=None, fail=None):
        h = super().hooks()
        disk = self.disk
        for n in ("ob:write-step2", "ob:write-1tr-kit", "ob:winprep", "ob:fill-slot", "ob:build-stub"):
            h[n] = (lambda ac, n=n: (_ for _ in ()).throw(RuntimeError("boom")) if fail == n else self._call(n))
        h["ob:partition"] = stage1.Env(disk.read_gpt, lambda: [(VG_LEG, slot or F.legacy_slot())], entry.new_slot_ids, whole="disk0")
        return h

    def _call(self, n):
        from types import SimpleNamespace
        self.calls.append(n)
        return SimpleNamespace(vgid="EEEEEEEE-0000-0000-0000-000000000005", system_dev="disk3s9") if n == "ob:build-stub" else None

    def go(self, extra=(), t=None, bundle=True, **kw):
        kw.setdefault("hooks", self.hooks())
        args = ["--adopt", VG_LEG, "--placement", "container"] + (["--bundle", self.BUNDLE] if bundle else []) + list(extra)
        return self.run_main(args, runner=Runner(t or legacy_table()), base=self.DEV, **kw)

    def nowb(self):
        return dict(ask=lambda p: ui.NO_BACKUP_WORD if "backup" in p else "install")

    def test_happy_path(self):
        rc = self.go(["--no-backup"], **self.nowb())
        self.assertEqual(rc, 0, self.out)
        self.assertEqual(self.calls, ["ob:build-stub", "ob:fill-slot", "ob:winprep", "ob:write-step2", "ob:write-1tr-kit"])
        self.assertEqual(self.disk.writes, 0)
        self.assertEqual(self.handoffs, [])               # no hand-off, no accept
        st = state.load(self.state)
        self.assertEqual(st["partition"]["placement"], "container")
        self.assertTrue(st["ready_for_1tr"])
        self.assertNotIn("ready_for_handoff", st)
        text = "\n".join(self.out)
        self.assertIn("container placement", text)
        self.assertIn("GPT unchanged", text)
        self.assertNotIn("accept", text.replace("no accept", ""))

    def test_dry_run_shows_the_plan_and_writes_nothing(self):
        rc = self.go(["--dry-run"])
        text = "\n".join(self.out)
        self.assertEqual(rc, 0, text)
        self.assertIn("ob:write-1tr-kit", text)
        self.assertIn("prediction: new -> window", text)
        self.assertIn("prediction: %s -> window" % VG_LEG, text)
        self.assertNotIn("plan: step", text)
        self.assertFalse(os.path.exists(self.state))
        self.assertEqual(self.disk.writes, 0)

    def test_interrupt_in_a_hook_then_resume(self):
        rc = self.go(["--no-backup"], hooks=self.hooks(fail="ob:fill-slot"), **self.nowb())
        self.assertEqual(rc, 4, self.out)
        self.assertTrue(any("STOPPED at ob:fill-slot" in x for x in self.out))
        st = state.load(self.state)
        self.assertEqual(st["partition"]["status"], "complete")
        self.assertNotIn("ready_for_1tr", st)
        self.out.clear()
        self.calls.clear()
        rc = self.go(["--no-backup"], hooks=self.hooks(), **self.nowb())
        self.assertEqual(rc, 0, self.out)
        self.assertTrue(any("already recorded" in x for x in self.out), self.out)
        self.assertEqual(self.calls[-1], "ob:write-1tr-kit")
        self.assertEqual(self.disk.writes, 0)

    def test_gpt_drift_after_the_hooks_stops_with_the_remove_hint(self):
        h = self.hooks()
        disk = self.disk

        def kit(ac):
            disk.g = F.gpt(F.base_entries() + [F.G.entry(F.G.T_BASIC, F.G.uid(88), 40_750_000, 40_760_000, 0, "x")])
            self.calls.append("ob:write-1tr-kit")
        h["ob:write-1tr-kit"] = kit
        rc = self.go(["--no-backup"], hooks=h, **self.nowb())
        self.assertEqual(rc, 4, self.out)
        self.assertTrue(any("GPT changed" in x and "remove --stub-only" in x for x in self.out), self.out)
        self.assertNotIn("ready_for_1tr", state.load(self.state))

    def test_gpt_drift_between_runs_refuses_before_any_hook(self):
        self.assertEqual(self.go(["--no-backup"], hooks=self.hooks(fail="ob:build-stub"), **self.nowb()), 4)
        self.out.clear()
        self.calls.clear()
        h = self.hooks()
        self.disk.g = F.gpt(F.base_entries() + [F.G.entry(F.G.T_BASIC, F.G.uid(88), 40_750_000, 40_760_000, 0, "x")])
        rc = self.go(["--no-backup"], hooks=h, **self.nowb())
        self.assertEqual(rc, 2, self.out)
        self.assertEqual(self.calls, [])

    def test_free_space_refusal_names_no_space(self):
        ap = plistlib.loads(apfs_plist(MAC + LEGACY))
        for c in ap["Containers"]:
            c["CapacityFree"] = 12 * GB
        t = legacy_table()
        t[("diskutil", "apfs", "list", "-plist")] = plistlib.dumps(ap)
        rc = self.go(["--dry-run"], t=t)
        self.assertEqual(rc, 2)
        self.assertTrue(any("REFUSED (no-space)" in x for x in self.out), self.out)
        self.assertEqual(self.disk.writes, 0)

    def test_apple_entries_refuses_in_container_mode_only(self):
        g = F.gpt(F.base_entries() + [F.G.entry(F.G.T_APFS, F.G.uid(55), 40_100_000, 40_200_000, 0, "NewApple")])
        self.disk = None
        h = self.hooks()
        h["ob:partition"] = stage1.Env(lambda: g, lambda: [(VG_LEG, F.legacy_slot())], entry.new_slot_ids, whole="disk0")
        rc = self.go(["--dry-run"], hooks=h)
        self.assertEqual(rc, 2, self.out)
        self.assertTrue(any("prediction" in x and "refused" in x for x in self.out), self.out)

    def test_flag_refusals(self):
        for extra, bundle, cmd in ((["--stub-only"], True, ()), (["--shrink-to", "300GB"], True, ()), ([], False, ()), ([], True, ("update",))):
            self.out.clear()
            self.assertEqual(self.go(["--dry-run"] + extra, bundle=bundle, cmd=cmd), 2, (extra, bundle, cmd))
            self.assertTrue(any("--placement container" in x or "update needs" in x or "--adopt belongs" in x for x in self.out), self.out)
        self.out.clear()
        rc = self.run_main(["--placement", "container", "--bundle", self.BUNDLE, "--dry-run"], runner=Runner(legacy_table()), base=self.DEV, hooks=self.hooks())
        self.assertEqual(rc, 2)                                           # no --adopt
        self.assertTrue(any("--placement container belongs" in x for x in self.out))

    def test_a_container_record_blocks_a_gap_run(self):
        self.go(["--no-backup"], **self.nowb())
        self.out.clear()
        rc = self.run_main(["--adopt", VG_LEG, "--no-backup"], runner=Runner(legacy_table()), base=self.DEV, hooks=self.hooks(), **self.nowb())
        self.assertEqual(rc, 2, self.out)
        self.assertTrue(any("container-placement stage 1" in x for x in self.out), self.out)


class Prepare(unittest.TestCase):
    """hooks.check_member_list: the bundle kind must match the placement; read before the first write."""

    def setUp(self):
        import tempfile
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.b = self.tmp.name
        for rel in ("BuildManifest.plist", "SystemVersion.plist", "usr/standalone/bootcaches.plist"):
            p = os.path.join(self.b, rel)
            os.makedirs(os.path.dirname(p), exist_ok=True)
            wr(p, "x")
        from types import SimpleNamespace
        self.admin = SimpleNamespace(plist_bytes=b"admin plist")
        self.vg = "AAAAAAAA-0000-0000-0000-000000000001"
        self.rec = {"placement": "container", "member_digests": {"a": {"size": 1, "md5": "0" * 32, "sha256": "0" * 64}}, "source": "local:" + self.vg,
                    "base": {}, "admin": {"md5": hashlib.md5(b"admin plist").hexdigest()}, "symlinks": {}, "bm_md5": "0" * 32,
                    "build": "1A1", "version": "26.3"}
        self.ctx = hk.Ctx(run=None, state_path=os.path.join(self.b, "s.json"), si=SimpleNamespace(chosen_preboot_uuid=self.vg), placement="container")

    def check(self, **kw):
        ctx = kw.pop("ctx", self.ctx)
        hk.check_member_list(ctx, self.b, dict(self.rec, **kw), self.admin)

    def test_a_good_member_list_passes(self):
        self.check()

    def test_member_list_with_gap_placement_and_files_with_container_placement_refuse(self):
        self.ctx.placement = "gap"
        with self.assertRaises(hk.HookError):
            self.check()
        self.ctx.placement = "container"
        for bad in ({"placement": "gap"}, {"member_digests": {}}, {"member_digests": None}):
            with self.assertRaises(hk.HookError, msg=bad):
                self.check(**bad)

    def test_gap_placement_accepts_an_exported_bundle(self):
        self.ctx.placement = "gap"
        hk.check_member_list(self.ctx, self.b, {"build": "1A1", "version": "26.3", "source": "local:" + self.vg, "members": {}}, self.admin)

    def test_foreign_source_changed_admin_and_missing_files_refuse(self):
        for bad in ({"source": "local:" + "B" * 8 + self.vg[8:]}, {"source": ""}, {"admin": {"md5": "1" * 32}}, {"admin": None}):
            with self.assertRaises(hk.HookError, msg=bad):
                self.check(**bad)
        for k in ("base", "admin", "symlinks", "bm_md5"):
            rec = dict(self.rec)
            del rec[k]
            with self.assertRaises(hk.HookError, msg=k):
                hk.check_member_list(self.ctx, self.b, rec, self.admin)
        os.remove(os.path.join(self.b, "BuildManifest.plist"))
        with self.assertRaises(hk.HookError):
            self.check()

    def test_prepare_demands_a_bundle_dir_in_container_placement(self):
        ctx = hk.Ctx(run=None, state_path=os.path.join(self.b, "s.json"), release_dir=self.b, placement="container")
        wr(os.path.join(self.b, "manifest.json"), "{}")
        wr(os.path.join(self.b, "openboot.bin"), b"x", "wb")
        with self.assertRaises(hk.HookError) as c:
            hk.prepare(ctx)
        self.assertTrue("--bundle" in str(c.exception) or "object" in str(c.exception).lower())


if __name__ == "__main__":
    unittest.main()
