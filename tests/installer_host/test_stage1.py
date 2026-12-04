# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Stage 1 end to end on the fake disk: plan, simulate, predict, persist, apply, recheck; durable state; resume."""
import json
import os
import stat
import sys
import tempfile
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from fakes import gptfake as F  # noqa: E402
import derive  # noqa: E402
import gptread  # noqa: E402
import partition as P  # noqa: E402
import predict as PR  # noqa: E402
import stage1  # noqa: E402
import state  # noqa: E402

G = F.G
OPTS = {"stub_bytes": 2_500_000_000, "stub_only": True, "no_log": True}
VG_NEW = b"\x42" * 16


def drop_r6():
    # Task 4.1 (R6 removal in derive) is not on main yet: see test_predict.py
    return mock.patch.object(derive, "T_ESP", b"\xee" * 16)


class Base(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.path = os.path.join(self.tmp.name, "sub", "state.json")
        self.g = F.gpt()
        self.disk = F.FakeDisk(self.g)
        self.out = []
        p = drop_r6()
        p.start()
        self.addCleanup(p.stop)

    def env(self, disk=None):
        d = disk or self.disk
        return stage1.Env(d.read_gpt, lambda: [("legacy", F.legacy_slot(F.gpt()))],
                          lambda: {"vgid": VG_NEW, "nguid": F.NGUID, "eui64": F.EUI})

    def go(self, disk=None, opts=OPTS):
        d = disk or self.disk
        return stage1.run_partition(d, self.env(d), self.path, opts, self.out.append)


class Stage1(Base):
    def test_full_run_persists_plan_records_guids_and_rechecks(self):
        self.assertEqual(self.go(), 0, self.out)
        st = state.load(self.path)["partition"]
        self.assertEqual(st["status"], "complete")
        self.assertEqual(sorted(st["created"]), ["esp", "stub"])
        for name, rec in st["created"].items():
            e = next(x for x in self.disk.g.entries if x.unique.hex() == rec["guid"])
            self.assertEqual(e.raw.hex(), rec["raw"])
        self.assertEqual(st["done"].count("format-esp"), 1)
        self.assertEqual([v[1] for v in st["verdicts"]], ["apple-entries", "window"])
        self.assertTrue(state.load(self.path)["partitioned"])

    def test_plan_is_durable_before_the_first_command(self):
        seen = []
        orig = self.disk.__call__

        def run(argv, **kw):
            if argv[0] == "diskutil" and argv[1] == "addPartition" and not seen:
                seen.append(json.load(open(self.path))["partition"])
            return orig(argv, **kw)
        self.assertEqual(stage1.run_partition(run, self.env(), self.path, OPTS, self.out.append), 0)
        self.assertEqual(seen[0]["status"], "applying")
        self.assertEqual(seen[0]["created"], {})
        self.assertEqual(len(seen[0]["plan"]["parts"]), 2)
        self.assertEqual(len(seen[0]["gpt_sha256"]), 64)

    def test_stage1_refused_before_any_write_when_prediction_fails(self):
        # an install whose predicted verdict is not allowed: a legacy slot with a wrong geometry
        env = stage1.Env(self.disk.read_gpt, lambda: [("bad", dict(F.legacy_slot(F.gpt()), nsze=123))])
        rc = stage1.run_partition(self.disk, env, self.path, OPTS, self.out.append)
        self.assertEqual(rc, 2)
        self.assertEqual(self.disk.writes, 0)
        self.assertEqual(state.load(self.path), {})

    def test_rerun_resumes_stored_plan_never_plans_afresh(self):
        self.disk.stop_at_write = 1
        self.assertEqual(self.go(), 6, self.out)
        self.assertEqual(self.disk.writes, 1)
        first = state.load(self.path)["partition"]["plan"]
        self.assertEqual(list(state.load(self.path)["partition"]["created"]), ["stub"])
        self.disk.stop_at_write = None
        # a different option set on the second run must not matter: the stored plan is the only allowed action
        self.assertEqual(self.go(opts=dict(OPTS, stub_bytes=1_000_000_000)), 0, self.out)
        self.assertEqual(state.load(self.path)["partition"]["plan"], first)
        self.assertEqual(self.disk.writes, 3)
        self.assertEqual(len([e for e in self.disk.g.entries if e.unique.hex() not in first["before"]]), 2)
        # and after completion a rerun does nothing
        n = len(self.disk.log)
        self.assertEqual(self.go(), 0)
        self.assertEqual(len(self.disk.log), n)

    def test_unknown_new_partition_refused_when_a_plan_exists(self):
        self.disk.stop_at_write = 1
        self.go()
        self.disk.stop_at_write = None
        extra = G.entry(G.T_BASIC, G.uid(8001), 40_620_000, 40_620_100)
        self.disk._set(list(self.disk.g.entries) + [gptread.Entry(99, extra)])
        w = self.disk.writes
        self.assertEqual(self.go(), 4)
        self.assertEqual(self.disk.writes, w)
        self.assertTrue([o for o in self.out if "unknown new partition" in o])

    def test_state_lost_between_runs_is_not_silently_replanned_over_our_partition(self):
        # the stored plan survives a crash at any point because it is written before the first command
        self.disk.stop_at_write = 2
        self.assertEqual(self.go(), 6)
        self.assertEqual(state.load(self.path)["partition"]["status"], "applying")

    def test_prediction_change_after_write_stops_with_rollback_hint(self):
        calls = []
        real = PR.recheck

        def bad(pre, gpt, slots):
            raise PR.PredictChanged("verdicts differ")
        with mock.patch.object(PR, "recheck", bad):
            self.assertEqual(self.go(), 4)
        self.assertTrue([o for o in self.out if "remove --stub-only" in o])
        self.assertEqual(state.load(self.path)["partition"]["status"], "stopped")

    def test_old_single_gap_path_is_gone(self):
        import planner
        import diskutil
        self.assertFalse(hasattr(diskutil, "free_tail"))
        self.assertFalse(hasattr(planner, "GPT_FIRST_BYTE"))


class State(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.path = os.path.join(self.tmp.name, "d", "state.json")

    def test_default_path_is_fixed_absolute_and_overridable(self):
        self.assertEqual(state.DEFAULT_PATH, "/Library/Application Support/OpenBoot/state.json")
        with mock.patch.dict(os.environ, {"OB_STATE": "/x/y.json"}):
            self.assertEqual(state.default_path(), "/x/y.json")
        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop("OB_STATE", None)
            self.assertEqual(state.default_path(), state.DEFAULT_PATH)

    def test_save_is_0600_and_fsyncs_file_and_directory(self):
        synced = []
        real = os.fsync
        with mock.patch("os.fsync", lambda fd: (synced.append(fd), real(fd))[1]):
            state.save(self.path, {"a": 1})
        self.assertEqual(len(synced), 2)  # the temporary file, then the directory
        self.assertEqual(stat.S_IMODE(os.stat(self.path).st_mode), 0o600)
        self.assertEqual(stat.S_IMODE(os.stat(os.path.dirname(self.path)).st_mode), 0o700)
        self.assertFalse(os.path.exists(self.path + ".tmp"))

    def test_rename_after_fsync_of_tmp(self):
        order = []
        real_fsync, real_replace = os.fsync, os.replace
        with mock.patch("os.fsync", lambda fd: (order.append("fsync"), real_fsync(fd))[1]), \
                mock.patch("os.replace", lambda a, b: (order.append("replace"), real_replace(a, b))[1]):
            state.save(self.path, {"a": 1})
        self.assertEqual(order, ["fsync", "replace", "fsync"])

    def test_loose_permissions_or_garbage_are_refused_not_ignored(self):
        state.save(self.path, {"a": 1})
        os.chmod(self.path, 0o644)
        with self.assertRaises(state.StateError):
            state.load(self.path)
        os.chmod(self.path, 0o600)
        open(self.path, "w").write("{not json")
        with self.assertRaises(state.StateError):
            state.load(self.path)
        os.unlink(self.path)
        self.assertEqual(state.load(self.path), {})

    def test_failed_write_keeps_the_old_state(self):
        state.save(self.path, {"a": 1})
        with mock.patch("json.dump", side_effect=OSError("disk full")):
            with self.assertRaises(OSError):
                state.save(self.path, {"a": 2})
        self.assertEqual(state.load(self.path), {"a": 1})


if __name__ == "__main__":
    unittest.main()
