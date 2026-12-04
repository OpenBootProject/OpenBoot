# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""`install --adopt` through the real hooks on the fake disk, and `fetch`: only the stub is created, the source slot is re-bound
with a new install id, the adopted ESP is checked read-only, step 2 bakes `-n -k`, and `remove` never targets what was adopted.
Synthetic data only."""
import contextlib
import hashlib
import os
import plistlib
import stat
import sys
import unittest
from types import SimpleNamespace

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from fakes import apfs_plist, volume  # noqa: E402
from fakes import gptfake as F  # noqa: E402
import accept  # noqa: E402
import fwrefresh  # noqa: E402
import hooks as hk  # noqa: E402
import main as obmain  # noqa: E402
import obslot  # noqa: E402
import remove  # noqa: E402
import seal  # noqa: E402
import state  # noqa: E402
import step2gen  # noqa: E402
import stub  # noqa: E402
import test_hooks as TH  # noqa: E402
import test_remove as TR  # noqa: E402
import test_stage1_main as T1  # noqa: E402
import ui  # noqa: E402
import winprep  # noqa: E402

VGL = accept._guid(F.VG_LEG).upper()
POLICY = b"Paired: no\ncoih: 1a2b3c4d5e\nSecurity Mode: Permissive\n"
OLD_ID = b"\x77" * 16
TP = b"synthetic trackpad blob" * 7
N1 = b"synthetic n1 firmware" * 5
N1_NAME = fwrefresh.name_for(hashlib.sha256(N1).hexdigest())
KCSUB = os.path.join("boot", "h", "System", "Library", "Caches", "com.apple.kernelcaches")


def source_slot(**kw):
    f = dict(F.legacy_slot(), install_id=OLD_ID, version=1, tp=TP, sealed_by="synthetic 1")
    f.update(kw)
    return obslot.pack(f)


def object_bytes(slot):
    return bytes(seal.OBJECT_SLOT_OFF) + slot + bytes(4096)


class AdoptFlow(TH.Flow):
    def setUp(self):
        super().setUp()
        self.copies = os.path.join(self.tmp.name, "copies")
        self.nvstore = {}
        self.slot_raw = source_slot()
        self.plant(self.slot_raw)
        fw = os.path.join(self.esp, "EFI", "OpenBoot", "fw")
        os.makedirs(fw)
        with open(os.path.join(fw, N1_NAME), "wb") as f:
            f.write(N1)
        self.esp_before = self.listing(self.esp)
        self._orig = hk.extract_firmware
        hk.extract_firmware = lambda *a, **k: (TP, N1)
        self.addCleanup(setattr, hk, "extract_firmware", self._orig)

    @staticmethod
    def listing(root):
        return sorted((os.path.relpath(os.path.join(d, f), root), os.path.getsize(os.path.join(d, f)))
                      for d, _, fs in os.walk(root) for f in fs)

    def plant(self, slot):
        d = os.path.join(self.pre, VGL, KCSUB)
        os.makedirs(d, exist_ok=True)
        for n in os.listdir(d):
            os.remove(os.path.join(d, n))
        with open(os.path.join(d, "kernelcache.custom.1A2B3C4D5E"), "wb") as f:
            f.write(object_bytes(slot))

    def make_runner(self):
        base = super().make_runner()
        legacy = [("disk4", [volume("disk4s1", "m1n1boot", ["System"], VGL)])]

        def run(argv, **kw):
            argv = tuple(argv)
            if argv[0] == "nvram" and argv[1] != "-p":  # a stateful NVRAM: write, read by name, "not found" when absent
                self.nv.append(argv)
                key = "%s:ob-apple-accept" % accept.NV_GUID
                if "=" in argv[1]:
                    self.nvstore[argv[1].split("=", 1)[0]] = argv[1].split("=", 1)[1]
                    return SimpleNamespace(returncode=0, stdout=b"", stderr=b"")
                if argv[1] in self.nvstore:
                    return SimpleNamespace(returncode=0, stdout=("%s\t%s\n" % (argv[1], self.nvstore[argv[1]])).encode(), stderr=b"")
                return SimpleNamespace(returncode=1, stdout=b"", stderr=b"nvram: Error getting variable - '%s': data was not found" % key.encode())
            if argv[:4] == ("diskutil", "apfs", "list", "-plist") and len(argv) == 4:
                r = base(argv, **kw)
                conts = plistlib.loads(r.stdout)["Containers"] + plistlib.loads(apfs_plist(legacy))["Containers"]
                return SimpleNamespace(returncode=0, stdout=plistlib.dumps({"Containers": conts}))
            if argv[:3] == ("bputil", "-d", "-v") and argv[3].upper() == VGL:
                return SimpleNamespace(returncode=0, stdout=POLICY)
            return base(argv, **kw)
        return run

    def go_adopt(self, extra=(), **ctx):
        ctx.setdefault("preboot_for", lambda g: contextlib.nullcontext(self.pre))
        ctx.setdefault("copies_dir", self.copies)

        def ask(p):
            if "acceptance" in p:
                return "accept"
            return ui.NO_BACKUP_WORD if "backup" in p.lower() and "install" not in p.lower().split()[:1] else "install"
        run = self.make_runner()
        args = ["--adopt", VGL, "--no-backup", "--device", os.path.join(T1.ROOT, "devices", "t6050", "j716s.toml"), "--state", self.state,
                "--backup-dir", self.bdir, "--local", self.rel, "--stop-before-handoff"] + list(extra)
        ca = dict(board=TH.BOARD, ops=stub.MacOps(run, fsctl=lambda p, v: self.mac.bootable.append(p)), esp_ops=self.esp_ops,
                  transport=self.transport, preboot=self.pre, repair_dir=os.path.join(self.tmp.name, "repair"), work_dir=self.work,
                  read_gpt=lambda: self.disk.read_gpt())
        ca.update(ctx)
        return obmain.main(args, run=run, ask=ask, out=self.out.append, env={}, ctx_args=ca)


class Stage1(AdoptFlow):
    def test_full_adopt_stage_1_creates_only_the_stub(self):
        before = F.gpt()
        rc = self.go_adopt()
        self.assertEqual(rc, 0, self.text())
        # the table: one new entry (the stub), every old entry byte-identical
        old = {e.unique: e.raw for e in before.entries}
        new = [e for e in self.disk.g.entries if e.unique not in old]
        self.assertEqual(len(new), 1)
        self.assertTrue(all(e.raw == old[e.unique] for e in self.disk.g.entries if e.unique in old))
        st = state.load(self.state)
        for stage in state.STAGES:
            self.assertTrue(st.get(stage), stage)
        self.assertEqual(list(st["partition"]["created"]), ["stub"])
        # the record: the adopted install is kept apart from what `remove` deletes by
        inst = st["install"]
        self.assertNotIn("esp_guid", inst)
        self.assertNotIn("log_guid", inst)
        self.assertEqual(inst["windows_guids"], [])
        ad = inst["adopted"]
        self.assertEqual(ad["from_vgid"], VGL)
        self.assertEqual(ad["from_install_id"], OLD_ID.hex())
        self.assertEqual(ad["area"], list(F.AREA))
        self.assertEqual(ad["esp_guid"], hk.guid_text(F.G.uid(1)))
        self.assertEqual(ad["log_guid"], hk.guid_text(F.G.uid(900)))
        # the sealed slot: new group, new install id, the carried window, the pin of the release object's N1
        sysvol = [v for v in self.mac.vols if v["roles"] == ["System"]][0]
        obj = os.path.join(self.mac.path(sysvol), "OpenBoot", step2gen.OBJ)
        slot = accept.read_slot(obj)
        self.assertEqual(accept._guid(slot["vgid"]).upper(), inst["vgid"].upper())
        self.assertNotEqual(slot["install_id"], OLD_ID)
        self.assertEqual(slot["install_id"].hex(), inst["install_id"])
        self.assertEqual((slot["area_first"], slot["area_last"]), F.AREA)
        self.assertEqual((slot["log_first"], slot["log_last"]), F.LOG)
        self.assertEqual(slot["version"], 2)
        self.assertEqual(slot["n1_sha256"], hashlib.sha256(N1).digest())
        self.assertEqual(slot["esp_guid"], F.G.uid(1))
        self.assertEqual(slot["tp"], TP)
        text = self.text()
        self.assertIn("adopt: window %d-%d + log %d-%d from install 77777777 (%s)" % (F.AREA + F.LOG + (VGL,)), text)
        self.assertIn("apple_diff", text)  # the new stub entry joins the Apple set: expected on an adopt
        # step 2 bakes the proven legacy policy
        s2 = open(os.path.join(self.mac.path(sysvol), "Finish Installation.app", "Contents", "Resources", "step2.sh")).read()
        self.assertIn("POLICY='-n -k'", s2)

    def test_copies_of_the_source_slot_and_the_sealed_slot(self):
        self.assertEqual(self.go_adopt(), 0, self.text())
        src = os.path.join(self.copies, hk.ADOPT_SOURCE_COPY)
        self.assertEqual(open(src, "rb").read(), self.slot_raw)
        inst = state.load(self.state)["install"]
        sealed = os.path.join(self.copies, "sealed-slot-%s.bin" % inst["install_id"][:8])
        self.assertEqual(obslot.parse(open(sealed, "rb").read())["install_id"].hex(), inst["install_id"])
        for p in (src, sealed):
            self.assertEqual(stat.S_IMODE(os.stat(p).st_mode), 0o600)
        self.assertEqual(stat.S_IMODE(os.stat(self.copies).st_mode), 0o700)

    def test_winprep_adopt_writes_nothing(self):
        self.assertEqual(self.go_adopt(), 0, self.text())
        self.assertEqual(self.listing(self.esp), self.esp_before)
        self.assertEqual(self.esp_ops.readonly, [True, True])  # mounted read-only: the pre-write check and the recheck
        self.assertEqual(self.esp_ops.events[-1][0], "unmount")
        self.assertFalse(os.path.exists(os.path.join(self.tmp.name, "repair")))
        self.assertEqual([a for a in self.nv if "=" in a[-1] and "ob-apple-accept" not in a[-1]], [])  # no NVRAM write but the accept
        t = self.text()
        self.assertIn("esp: %s present, pin ok; nothing written" % N1_NAME, t)
        self.assertIn("nvram: skipped (other install %s owns the ob-* settings)" % VGL[:8], t)

    def test_winprep_adopt_refuses_missing_pin(self):
        os.remove(os.path.join(self.esp, "EFI", "OpenBoot", "fw", N1_NAME))
        self.esp_before = self.listing(self.esp)
        rc = self.go_adopt()
        self.assertEqual(rc, 2, self.text())  # refused in prepare(): before the partition write
        self.assertIn("has no %s" % N1_NAME, self.text())
        self.assertIn("nothing was written", self.text())
        self.assertEqual(self.disk.writes, 0)
        self.assertEqual(self.listing(self.esp), self.esp_before)
        self.assertEqual(self.esp_ops.events[-1][0], "unmount")
        self.assertFalse(state.load(self.state).get("esp_prepared"))
        self.assertFalse(state.load(self.state).get("step2_written"))

    def test_winprep_adopt_refuses_a_file_that_does_not_hash_to_the_pin(self):
        with open(os.path.join(self.esp, "EFI", "OpenBoot", "fw", N1_NAME), "wb") as f:
            f.write(b"something else")
        self.esp_before = self.listing(self.esp)
        rc = self.go_adopt()
        self.assertEqual(rc, 2, self.text())
        self.assertIn("hashes to", self.text())
        self.assertEqual(self.disk.writes, 0)
        self.assertEqual(self.listing(self.esp), self.esp_before)

    def test_trackpad_blob_of_the_bundle_must_equal_the_source_slots(self):
        self.plant(source_slot(tp=b"another blob"))
        rc = self.go_adopt()
        self.assertEqual(rc, 2, self.text())
        self.assertIn("trackpad blob of the pinned bundle differs", self.text())
        self.assertIn("nothing was written", self.text())
        self.assertEqual(self.disk.writes, 0)
        self.assertFalse(os.path.exists(self.copies))

    def test_source_without_a_blob_takes_the_bundles(self):
        self.plant(source_slot(tp=None))
        self.assertEqual(self.go_adopt(), 0, self.text())
        sysvol = [v for v in self.mac.vols if v["roles"] == ["System"]][0]
        self.assertEqual(accept.read_slot(os.path.join(self.mac.path(sysvol), "OpenBoot", step2gen.OBJ))["tp"], TP)

    def test_a_v2_source_slot_is_adopted_too(self):
        self.plant(source_slot(version=2, n1_size=len(N1), n1_sha256=hashlib.sha256(b"older n1").digest(), esp_guid=F.G.uid(1)))
        self.assertEqual(self.go_adopt(), 0, self.text())
        inst = state.load(self.state)["install"]
        self.assertEqual(inst["adopted"]["from_install_id"], OLD_ID.hex())

    def test_resume_does_not_reseal_or_rebuild(self):
        orig = hk.winprep.verify_pin

        calls = []

        def boom(*a, **k):
            calls.append(1)
            if len(calls) == 1:  # the pre-write check passes; the recheck after the write fails
                return orig(*a, **k)
            raise hk.winprep.WinprepError("simulated failure")
        hk.winprep.verify_pin = boom
        try:
            self.assertEqual(self.go_adopt(), 4, self.text())
        finally:
            hk.winprep.verify_pin = orig
        n_vols = len(self.mac.vols)
        md5 = hashlib.md5(open(os.path.join(self.work, "sealed.macho"), "rb").read()).hexdigest()
        self.out.clear()
        self.assertEqual(self.go_adopt(), 0, self.text())
        self.assertEqual(len(self.mac.vols), n_vols)
        self.assertEqual(state.load(self.state)["object_md5"], md5)
        self.assertIn("already sealed", self.text())

    def test_without_adopt_nothing_changes(self):
        # the plain path still seals a fresh install and writes the ESP (test_hooks covers it end to end); here only the policy
        self.assertEqual(self.go(), 2, self.text())  # the legacy group is an existing install: the plain install refuses
        self.assertEqual(self.disk.writes, 0)


class RemoveAfterAdopt(AdoptFlow):
    def test_remove_adopt_only_stub(self):
        self.assertEqual(self.go_adopt(), 0, self.text())
        rec = remove.install_record(state.load(self.state))
        self.assertEqual(sorted(rec["created"]), ["stub"])
        recorded = {rec.get("esp_guid"), rec.get("log_guid")} | set(rec.get("windows_guids", []))
        ad = rec["adopted"]
        self.assertFalse({ad["esp_guid"], ad["log_guid"]} & recorded)
        # the same record shape on the removal fake: the stub goes, the adopted ESP, log and Windows partitions stay
        s = TR.FakeSystem(TR.entries(), boot="disk3s1")
        s.measured_delete = True
        inst = TR.created_install(s, parts=("stub",), adopted={"esp_guid": TR.G(11), "log_guid": TR.G(12), "from_vgid": VGL})
        out = []
        rc = remove.run_remove(s, TR.Ask("remove"), out.append, inst, stub_only=True, other=None, predict=lambda: "window",
                               raw_reader=lambda: TR.raw_table(s))
        self.assertEqual(rc, 0, out)
        self.assertEqual(s.guids(), [TR.G(1), TR.G(2), TR.G(3), TR.G(11), TR.G(12), TR.G(13), TR.G(4)])


class Fetch(AdoptFlow):
    def fetch(self, extra=(), **ctx):
        run = self.make_runner()
        ca = dict(board=TH.BOARD, transport=self.transport, preboot=self.pre, work_dir=self.work)
        ca.update(ctx)
        return obmain.main(["fetch", "--device", os.path.join(T1.ROOT, "devices", "t6050", "j716s.toml"), "--state", self.state,
                            "--local", self.rel] + list(extra), run=run, ask=lambda _: self.fail("prompted"), out=self.out.append, env={},
                           ctx_args=ca)

    def test_fetch_writes_no_disk(self):
        rc = self.fetch()
        self.assertEqual(rc, 0, self.text())
        self.assertEqual(self.disk.writes, 0)
        self.assertFalse(os.path.exists(self.state))
        self.assertEqual([a for a in self.nv if "=" in a[-1]], [])
        self.assertEqual(self.mac.calls, [])
        self.assertEqual(self.listing(self.esp), self.esp_before)
        self.assertEqual(self.esp_ops.events, [])
        self.assertIn("prepared:", self.text())
        self.assertIn("fetch: ok", self.text())
        # the pinned bundle is in the work directory for the install that follows; firmware bytes are not kept
        self.assertTrue(os.path.isfile(os.path.join(self.work, "bundle", "stub-bundle.json")))
        self.assertFalse(os.path.exists(os.path.join(self.work, "fw")))

    def test_fetch_refuses_a_missing_release_and_writes_nothing(self):
        os.remove(os.path.join(self.rel, "openboot.bin"))
        self.assertEqual(self.fetch(), 2)
        self.assertIn("nothing was written", self.text())
        self.assertEqual(self.disk.writes, 0)

    def test_fetch_refuses_an_unknown_machine(self):
        run = self.make_runner()

        def other(argv, **kw):
            if tuple(argv) == ("sysctl", "-n", "hw.model"):
                return SimpleNamespace(returncode=0, stdout=b"Mac99,1\n")
            return run(argv, **kw)
        rc = obmain.main(["fetch", "--device", os.path.join(T1.ROOT, "devices", "t6050", "j716s.toml"), "--local", self.rel],
                         run=other, out=self.out.append, env={}, ctx_args=dict(board=TH.BOARD, work_dir=self.work, preboot=self.pre))
        self.assertEqual(rc, 2, self.text())
        self.assertIn("unsupported machine", self.text())
        self.assertFalse(os.path.exists(os.path.join(self.work, "bundle")))


class Pin(unittest.TestCase):
    def test_a_bad_pin_text_is_refused_before_any_mount(self):
        ops = SimpleNamespace(mount=lambda *a, **k: self.fail("mounted"), unmount=lambda mp: None)
        for bad in ("", "../etc", "zz" * 32, "ab" * 31):
            with self.assertRaises(winprep.WinprepError):
                winprep.verify_pin(F.G.uid(1), bad, ops, None, "disk0")


if __name__ == "__main__":
    unittest.main()
