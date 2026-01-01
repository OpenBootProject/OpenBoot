# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Host tests for the node choice and the arm loop of tools/host/obhold.py: python3 tests/dbg_host/test_obhold.py
import pathlib, sys, unittest
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[2] / "tools" / "host"))
import obhold
from chainplan import next_node, resume_node

N1, N2 = "/dev/cu.usbmodemA1", "/dev/cu.usbmodemB1"


class NextNode(unittest.TestCase):
    def test_pre_existing_node_ignored(self):
        ig, st, node = next_node({N1}, [N1])
        self.assertEqual((st, node), ("wait", None))
        self.assertEqual(ig, {N1})

    def test_node_appears_after_start_is_probed(self):
        self.assertEqual(next_node(set(), [N1])[1:], ("found", N1))
        self.assertEqual(next_node({N1}, [N1, N2])[1:], ("found", N2))

    def test_same_name_back_after_a_gap_is_new(self):
        ig, st, _ = next_node({N1}, [])
        self.assertEqual((ig, st), (set(), "wait"))
        self.assertEqual(next_node(ig, [N1])[1:], ("found", N1))

    def test_several_new_nodes_refused(self):
        self.assertEqual(next_node(set(), [N1, N2])[1:], ("ambiguous", None))

    def test_resume_node(self):
        self.assertEqual(resume_node("/dev/x", []), ("/dev/x", None))
        self.assertEqual(resume_node(None, [N1]), (N1, None))
        node, why = resume_node(None, [])
        self.assertIsNone(node)
        self.assertIn("no debug node", why)
        node, why = resume_node("", [N1, N2])
        self.assertIsNone(node)
        self.assertIn("2 debug nodes", why)


class Resume(unittest.TestCase):
    def test_no_node_refuses_with_a_message(self):
        import os
        saved_glob, saved_env = obhold.glob.glob, os.environ.pop("M1N1DEVICE", None)
        obhold.glob.glob = lambda pat: []
        try:
            status, text = obhold.resume(0)
        finally:
            obhold.glob.glob = saved_glob
            if saved_env is not None:
                os.environ["M1N1DEVICE"] = saved_env
        self.assertEqual(status, 1)
        self.assertTrue(text.startswith("NOT RESUMED"))


class Clock:
    def __init__(self):
        self.t = 0.0

    def __call__(self):
        return self.t

    def sleep(self, s):
        self.t += s


class Iface:
    def __init__(self, log, node, answers):
        self.log, self.node, self.answers = log, node, answers

    def nop(self):
        self.log.append(self.node)
        if not self.answers(self.node):
            raise OSError("no answer")


class Arm(unittest.TestCase):
    def run_arm(self, nodes_at, answers=lambda n: True, timeout=5):
        clk, log = Clock(), []
        globs = lambda pat: nodes_at(clk.t)
        status, text = obhold.arm(timeout, glob_fn=globs, clock=clk, sleep=clk.sleep,
                                  open_iface=lambda n: Iface(log, n, answers), errors=(OSError,))
        return status, text, log

    def test_stale_node_never_probed_and_not_held(self):
        # the old session's node stays there and answers: the M5 never rebooted, so it is NOT HELD and no NOP was sent
        status, text, log = self.run_arm(lambda t: [N1])
        self.assertEqual(status, 1)
        self.assertIn("NOT HELD", text)
        self.assertEqual(log, [])

    def test_stale_node_then_reboot_node_held(self):
        # N1 exists at start, vanishes at 1 s (reboot), the same name returns at 2 s and answers
        status, text, log = self.run_arm(lambda t: [N1] if t < 1.0 or t >= 2.0 else [])
        self.assertEqual(status, 0, text)
        self.assertIn("HELD " + N1, text)
        self.assertTrue(log and all(n == N1 for n in log))

    def test_new_node_probed(self):
        status, text, log = self.run_arm(lambda t: [N1] if t < 0.5 else [N1, N2])
        self.assertEqual(status, 0, text)
        self.assertIn(N2, text)
        self.assertEqual(set(log), {N2})

    def test_two_new_nodes_refused(self):
        status, text, log = self.run_arm(lambda t: [] if t < 0.5 else [N1, N2])
        self.assertEqual(status, 1)
        self.assertIn("refusing to guess", text)
        self.assertEqual(log, [])

    def test_new_node_never_answers_not_held(self):
        status, text, log = self.run_arm(lambda t: [] if t < 0.5 else [N1], answers=lambda n: False)
        self.assertEqual(status, 1)
        self.assertIn("NOT HELD", text)

if __name__ == "__main__":
    unittest.main()
