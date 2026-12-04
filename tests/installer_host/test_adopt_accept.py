# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Adopt stage 1 ends with the typed accept for the adopt source (stored, read back by name), and the hand-off refuses without a
verified one. Synthetic geometry and ids only; nvram is a stateful fake."""
import os
import sys
import tempfile
import unittest
from types import SimpleNamespace

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from fakes import gptfake as F  # noqa: E402
import accept  # noqa: E402
import handoff  # noqa: E402
import state  # noqa: E402
import test_accept as TA  # noqa: E402
import test_hooks_adopt as TH  # noqa: E402
import test_remove as TR  # noqa: E402
import remove  # noqa: E402

KEY = "%s:ob-apple-accept" % accept.NV_GUID


class Stage1Accept(TH.AdoptFlow):
    def test_accept_written_and_read_back_by_name(self):
        self.assertEqual(self.go_adopt(), 0, self.text())
        want = accept.accept_value(TH.OLD_ID, accept.evaluate(accept.read_slot(os.path.join(self.copies, TH.hk.ADOPT_SOURCE_COPY)),
                                                              self.disk.read_gpt())[0])
        self.assertEqual(self.nvstore, {KEY: want})
        t = self.text()
        self.assertIn("apple_diff", t)
        self.assertIn("accepted: ob-apple-accept for %s stored and read back" % TH.OLD_ID.hex()[:8], t)
        self.assertIn("stage 1 complete; stopped before the hand-off", t)
        # the value belongs to the SOURCE install, not to the stub's new one
        self.assertNotIn(state.load(self.state)["install"]["install_id"].upper(), want)
        # the record the hand-off guard reads
        rec = state.load(self.state)["stub"]["adopt"]
        self.assertEqual(rec["from_install_id"], TH.OLD_ID.hex())
        self.assertEqual(rec["from_vgid"], TH.VGL)
        self.assertEqual(rec["source_slot"], os.path.join(self.copies, TH.hk.ADOPT_SOURCE_COPY))

    def test_not_typed_stops_before_the_handoff(self):
        run = self.make_runner()
        args = ["--adopt", TH.VGL, "--no-backup", "--device", os.path.join(TH.T1.ROOT, "devices", "t6050", "j716s.toml"), "--state",
                self.state, "--backup-dir", self.bdir, "--local", self.rel]
        ca = dict(board=TH.TH.BOARD, ops=TH.stub.MacOps(run, fsctl=lambda p, v: self.mac.bootable.append(p)), esp_ops=self.esp_ops,
                  transport=self.transport, preboot=self.pre, repair_dir=os.path.join(self.tmp.name, "repair"), work_dir=self.work,
                  read_gpt=lambda: self.disk.read_gpt(), preboot_for=lambda g: TH.contextlib.nullcontext(self.pre), copies_dir=self.copies)
        calls = []

        def ask(p):
            return "install" if "acceptance" not in p and "backup" not in p.lower() else (TH.ui.NO_BACKUP_WORD if "backup" in p.lower() else "no")
        rc = TH.obmain.main(args, run=run, ask=ask, out=self.out.append, env={}, ctx_args=ca,
                            handoff_fn=lambda *a, **k: (calls.append(a), 0)[1])
        self.assertEqual(rc, 4, self.text())
        self.assertEqual(calls, [])
        self.assertEqual(self.nvstore, {})
        self.assertIn("STOPPED: the adopt accept was not stored", self.text())
        self.assertIn("remove --stub-only", self.text())

    def test_readback_mismatch_stops(self):
        base = self.make_runner

        def mk():
            run = base()

            def bad(argv, **kw):
                r = run(argv, **kw)
                if tuple(argv)[0] == "nvram" and len(argv) == 2 and "=" not in argv[1] and r.returncode == 0:
                    return SimpleNamespace(returncode=0, stdout=("%s\t%s\n" % (argv[1], "00" * 54)).encode(), stderr=b"")
                return r
            return bad
        self.make_runner = mk
        self.assertEqual(self.go_adopt(), 4, self.text())
        self.assertIn("VERIFY FAILED", self.text())


class Guard(unittest.TestCase):
    """handoff.run_handoff in adopt mode, with the real check against a fake NVRAM and a fake live table."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.slot = TA.slot()
        import obslot
        self.path = os.path.join(self.tmp.name, "adopt-source-slot.bin")
        with open(self.path, "wb") as f:
            f.write(obslot.pack(dict(self.slot, version=1)))
        self.gpt = TA.resized()          # the live Apple set differs from the sealed one (the stub entry stands in for it)
        self.sha = accept.evaluate(self.slot, self.gpt)[0]
        self.stub = {"vgid": "11111111-2222-3333-4444-555555555555", "system_dev": "disk9s1", "admin": "alice",
                     "adopt": {"from_vgid": "22222222-2222-3333-4444-555555555555", "from_install_id": TA.IID.hex(),
                               "source_slot": self.path}}
        self.out = []
        self.asked = []
        self._orig = accept.read_gpt
        accept.read_gpt = lambda run, disk="disk0": self.gpt
        self.addCleanup(setattr, accept, "read_gpt", self._orig)

    def go(self, nv, stub=None):
        def ask(p):
            self.asked.append(p)
            raise EOFError
        calls = []

        def run(argv, **kw):
            calls.append(list(argv))
            return nv(argv, **kw)
        rc = handoff.run_handoff(stub or self.stub, run, ask, lambda p: self.fail("password asked"), self.out.append)
        return rc, calls

    def test_refuses_without_the_accept(self):
        rc, calls = self.go(TA.FakeNv())
        self.assertEqual(rc, 2)
        self.assertIn("REFUSED (adopt-accept-missing)", "\n".join(self.out))
        self.assertEqual(self.asked, [])
        self.assertFalse([c for c in calls if c[0] == "bless"])

    def test_refuses_a_stale_sha(self):
        rc, _ = self.go(TA.FakeNv(accept.accept_value(TA.IID, bytes(32))))
        self.assertEqual(rc, 2)
        self.assertIn("stale", "\n".join(self.out))
        self.assertEqual(self.asked, [])

    def test_refuses_a_wrong_install_id(self):
        rc, _ = self.go(TA.FakeNv(accept.accept_value(bytes(16), self.sha)))
        self.assertEqual(rc, 2)
        self.assertIn("another install", "\n".join(self.out))

    def test_refuses_a_malformed_value(self):
        rc, _ = self.go(TA.FakeNv("zz"))
        self.assertEqual(rc, 2)
        self.assertIn("not a well formed value", "\n".join(self.out))

    def test_refuses_a_missing_or_foreign_slot_copy(self):
        nv = TA.FakeNv(accept.accept_value(TA.IID, self.sha))
        os.remove(self.path)
        rc, _ = self.go(nv)
        self.assertEqual(rc, 2)
        self.assertIn("cannot be read", "\n".join(self.out))
        self.out.clear()
        self.assertEqual(self.go(nv, dict(self.stub, adopt=dict(self.stub["adopt"], from_install_id="00" * 16)))[0], 2)

    def test_refuses_when_nvram_fails(self):
        rc, _ = self.go(TA.FakeNv(read_fail=True))
        self.assertEqual(rc, 2)

    def test_passes_with_a_valid_accept(self):
        rc, _ = self.go(TA.FakeNv(accept.accept_value(TA.IID, self.sha)))
        text = "\n".join(self.out)
        self.assertIn("accept for the adopt source: ok", text)
        self.assertNotIn("REFUSED", text)
        self.assertEqual(self.asked, ['Type "bless" to make the stub the boot volume: '])  # past the guard, at the typed word
        self.assertEqual(rc, 1)  # no typed word in this fake: not confirmed, nothing changed

    def test_a_plain_install_has_no_guard(self):
        plain = {k: v for k, v in self.stub.items() if k != "adopt"}
        rc, _ = self.go(TA.FakeNv(), plain)
        self.assertNotIn("adopt-accept-missing", "\n".join(self.out))
        self.assertEqual(rc, 1)


class RemoveAfterHandoff(unittest.TestCase):
    def test_remove_stub_only_refused_while_boot_volume_is_the_stub(self):
        s = TR.FakeSystem(TR.entries(), boot="disk9s1")      # boot-volume points into the stub container
        s.measured_delete = True
        inst = TR.created_install(s, parts=("stub",), adopted={"esp_guid": TR.G(11), "log_guid": TR.G(12), "from_vgid": TH.VGL})
        out = []
        rc = remove.run_remove(s, TR.Ask("remove"), out.append, inst, stub_only=True, other=None, predict=lambda: "window",
                               raw_reader=lambda: TR.raw_table(s))
        self.assertNotEqual(rc, 0, out)
        self.assertIn("boot-volume points into the stub container", "\n".join(out))
        self.assertFalse([c for c in s.log if c[:3] == ("diskutil", "apfs", "deleteContainer")])


if __name__ == "__main__":
    unittest.main()
