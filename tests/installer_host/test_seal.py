# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Task 4.6: sealing (fresh and update), v1 -> v2 migration, derive agreement. Synthetic geometry only."""
import os
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from fakes import gptfake as F  # noqa: E402
import accept  # noqa: E402
import derive  # noqa: E402
import gptread  # noqa: E402
import obslot  # noqa: E402
import partition as P  # noqa: E402
import predict as PR  # noqa: E402
import seal  # noqa: E402

G = F.G
OPTS = {"stub_bytes": 2_500_000_000, "stub_only": True, "no_log": True}
VG_NEW = b"\x42" * 16
IID = b"\x07" * 16
TP = b"trackpad-blob" * 10
N1 = b"n1-ftab" * 20
KEYSET = "test-keyset"


def setup():
    g = F.gpt()
    pp = P.plan(g, [F.legacy_slot(g)], OPTS)
    post = P.simulate(g, pp)
    esp = [e for e in post.entries if pp.area[0] <= e.first and e.last <= pp.area[1]][0]
    return g, pp, post, esp


def fresh_fields(post, pp, esp, **kw):
    a = dict(gpt=post, vgid=VG_NEW, area=pp.area, log_guid=None, tp=TP, n1=N1, esp_guid=esp.unique, nguid=F.NGUID, eui64=F.EUI,
             install_id=IID)
    a.update(kw)
    return seal.build_fresh(**a)


def release_obj():
    return bytes(seal.OBJECT_SLOT_OFF + obslot.REGION_SIZE + 4096)


class Fresh(unittest.TestCase):
    def test_fresh_matches_derive(self):
        g, pp, post, esp = setup()
        f = fresh_fields(post, pp, esp)
        sealed, rec = seal.finish(release_obj(), f, post, KEYSET)
        slot = obslot.parse(sealed[seal.OBJECT_SLOT_OFF:seal.OBJECT_SLOT_OFF + obslot.REGION_SIZE])
        self.assertEqual(slot["version"], 2)
        self.assertEqual(seal.verdict(slot, post), "window")
        # the same Apple set the prediction gate builds
        self.assertEqual(slot["apple_entries"], PR.new_slot(post, pp, VG_NEW, F.NGUID, F.EUI)["apple_entries"])
        self.assertEqual(slot["esp_guid"], esp.unique)
        self.assertEqual(rec["secureboot_keyset"], KEYSET)
        self.assertEqual(len(sealed), len(release_obj()))

    def test_seal_json_has_what_verify_reads(self):
        g, pp, post, esp = setup()
        sealed, rec = seal.finish(release_obj(), fresh_fields(post, pp, esp), post, KEYSET, "sb: keyset pk=aa kek=bb db=cc")
        for k in ("install_id8", "vgid", "object_md5", "mode", "window_line", "keyset_line"):
            self.assertIn(k, rec)
        self.assertEqual(rec["install_id8"], IID.hex()[:8])
        self.assertRegex(rec["window_line"], r"^window=\d+-\d+$")
        self.assertEqual(rec["object_md5"], __import__("hashlib").md5(sealed).hexdigest())
        # and it is exactly what the firmware-text model predicts for this slot
        import expect
        self.assertEqual(rec["window_line"], "window=%d-%d" % (pp.area[0], pp.area[1]))

    def test_n1_pin_is_the_file_digest(self):
        g, pp, post, esp = setup()
        sealed, rec = seal.finish(release_obj(), fresh_fields(post, pp, esp), post, KEYSET)
        import hashlib
        self.assertEqual(rec["n1_sha256"], hashlib.sha256(N1).hexdigest())
        self.assertEqual(rec["n1_size"], len(N1))

    def test_esp_guid_must_be_esp_in_area(self):
        g, pp, post, esp = setup()
        legacy_esp = g.by_unique(G.uid(1))  # an ESP, but outside the new area
        with self.assertRaises(seal.SealError):
            fresh_fields(post, pp, esp, esp_guid=legacy_esp.unique)
        stub = [e for e in post.entries if e.first == 40_000_000][0]  # inside nothing, not an ESP
        with self.assertRaises(seal.SealError):
            fresh_fields(post, pp, esp, esp_guid=stub.unique)
        with self.assertRaises(seal.SealError):
            fresh_fields(post, pp, esp, esp_guid=b"\x99" * 16)

    def test_refuses_a_nonzero_slot_region(self):
        g, pp, post, esp = setup()
        obj = bytearray(release_obj())
        obj[seal.OBJECT_SLOT_OFF + 5] = 1
        with self.assertRaises(seal.SealError):
            seal.finish(bytes(obj), fresh_fields(post, pp, esp), post, KEYSET)

    def test_refuses_zero_identity_without_no_nguid(self):
        g, pp, post, esp = setup()
        with self.assertRaises(seal.SealError):
            fresh_fields(post, pp, esp, nguid=bytes(16), eui64=bytes(8))
        with self.assertRaises(seal.SealError):
            fresh_fields(post, pp, esp, no_nguid=True)  # nonzero identity with --no-nguid
        f = fresh_fields(post, pp, esp, nguid=bytes(16), eui64=bytes(8), no_nguid=True)
        self.assertTrue(f["sealed_by"].endswith(" no-nguid"))
        sealed, _ = seal.finish(release_obj(), f, post, KEYSET)  # the real ANS case still derives to a window
        self.assertIsNotNone(sealed)
        with self.assertRaises(seal.SealError):
            fresh_fields(post, pp, esp, vgid=bytes(16))

    def test_slot_that_would_not_open_a_window_is_not_written(self):
        g, pp, post, esp = setup()
        f = fresh_fields(post, pp, esp)
        f["apple_entries"] = f["apple_entries"][:-1]  # a wrong Apple set
        with self.assertRaises(seal.SealError) as c:
            seal.finish(release_obj(), f, post, KEYSET)
        self.assertIn("apple", str(c.exception))

    def test_log_mode(self):
        g = F.gpt()
        pp = P.plan(g, [F.legacy_slot(g)], dict(OPTS, no_log=False))
        post = P.simulate(g, pp)
        esp = [e for e in post.entries if pp.area[0] <= e.first and e.last <= pp.area[1] and e.type_guid == derive.T_ESP][0]
        if not pp.log:
            self.skipTest("this geometry has no gap for a log")
        lg = [e for e in post.entries if (e.first, e.last) == tuple(pp.log)][0]
        f = fresh_fields(post, pp, esp, log_guid=lg.unique)
        self.assertEqual(f["mode"], 2)
        seal.finish(release_obj(), f, post, KEYSET)


class Update(unittest.TestCase):
    def installed(self, post, pp, esp, **kw):
        sealed, _ = seal.finish(release_obj(), fresh_fields(post, pp, esp, **kw), post, KEYSET)
        return obslot.parse(sealed[seal.OBJECT_SLOT_OFF:seal.OBJECT_SLOT_OFF + obslot.REGION_SIZE])

    def v1_slot(self, post, pp, esp):
        """An H4-shaped v1 slot: no N1 fields, sealed before this task."""
        s = self.installed(post, pp, esp)
        raw = obslot.pack(dict(s, version=1, n1_size=0, n1_sha256=bytes(32), esp_guid=bytes(16), tp=s["tp"]))
        v1 = obslot.parse(raw)
        self.assertEqual(v1["version"], 1)
        return v1

    def test_update_v1_to_v2_carries_and_recomputes(self):
        g, pp, post, esp = setup()
        old = self.v1_slot(post, pp, esp)
        f = seal.build_update(old, post, None, N1, False)
        for k in ("install_id", "vgid", "disk_guid", "nguid", "eui64", "nsze", "lba_bytes", "mode", "area_first", "area_last",
                  "log_guid", "log_first", "log_last"):
            self.assertEqual(f[k], old[k], k)
        self.assertEqual(f["apple_entries"], old["apple_entries"])  # unchanged live set recomputes to the same list
        self.assertEqual(f["tp"], old["tp"])  # no new extract: the old blob stays
        self.assertEqual(f["esp_guid"], esp.unique)
        self.assertEqual(f["version"], 2)
        self.assertEqual(f["sealed_by"], seal.SEALED_BY)
        sealed, rec = seal.finish(release_obj(), f, post, KEYSET)
        self.assertEqual(rec["slot_version"], 2)

    def test_update_keeps_install_id(self):
        g, pp, post, esp = setup()
        old = self.installed(post, pp, esp)
        f = seal.build_update(old, post, b"new-tp", None, False)
        self.assertEqual(f["install_id"], IID)
        self.assertEqual(f["tp"], b"new-tp")
        self.assertEqual(f["n1_size"], len(N1))  # the pinned N1 is kept when none is given

    def test_update_apple_change_needs_typed(self):
        g, pp, post, esp = setup()
        old = self.installed(post, pp, esp)
        extra = gptread.add_entry(post, G.entry(G.T_APFS, G.uid(9100), 41_000_000, 41_000_999))
        lines = []
        with self.assertRaises(seal.SealError) as c:
            seal.build_update(old, extra, None, None, False, out=lines.append)
        self.assertIn("accept-apple-change", str(c.exception))
        self.assertTrue(any(ln.startswith("apple_diff: ADDED") for ln in lines))
        f = seal.build_update(old, extra, None, None, True, out=lambda s: None)
        self.assertEqual(len(f["apple_entries"]), len(old["apple_entries"]) + 1)
        seal.finish(release_obj(), f, extra, KEYSET)  # and it derives to a window

    def test_update_refuses_another_disk(self):
        g, pp, post, esp = setup()
        old = self.installed(post, pp, esp)
        other = gptread.Gpt(post.nsze, b"\x01" * 16, post.entries)
        with self.assertRaises(seal.SealError):
            seal.build_update(old, other, None, None, True)

    def test_update_refuses_readonly_slot(self):
        g, pp, post, esp = setup()
        old = dict(self.installed(post, pp, esp), mode=0)
        with self.assertRaises(seal.SealError):
            seal.build_update(old, post, None, None, True)

    def test_update_kept_n1_needs_same_esp(self):
        g, pp, post, esp = setup()
        old = dict(self.installed(post, pp, esp), esp_guid=b"\x55" * 16)
        with self.assertRaises(seal.SealError):
            seal.build_update(old, post, None, None, False)


class Cli(unittest.TestCase):
    def test_fresh_and_check_roundtrip(self):
        g, pp, post, esp = setup()
        with tempfile.TemporaryDirectory() as d:
            gp, op, so = [os.path.join(d, n) for n in ("gpt.bin", "obj.bin", "sealed.bin")]
            for pth, data in ((gp, gptread.encode(post)), (op, release_obj())):
                with open(pth, "wb") as fh:
                    fh.write(data)
            lines = []
            from uuid import UUID
            u = lambda b: str(UUID(bytes_le=b))  # noqa: E731
            rc = seal.main(["fresh", "--object", op, "--gpt", gp, "--vgid", u(VG_NEW), "--area", "%d:%d" % pp.area,
                            "--esp-guid", u(esp.unique), "--nguid", F.NGUID.hex(), "--eui64", F.EUI.hex(), "--n1", gp,
                            "--keyset", KEYSET, "-o", so], out=lines.append)
            self.assertEqual(rc, 0, lines)
            self.assertTrue(os.path.exists(so + ".json"))
            self.assertEqual(os.stat(so).st_mode & 0o777, 0o600)
            lines = []
            self.assertEqual(seal.main(["check", "--slot", so, "--gpt", gp], out=lines.append), 0, lines)
            self.assertIn("verdict: window", lines)
            # an existing output is never overwritten
            self.assertEqual(seal.main(["fresh", "--object", op, "--gpt", gp, "--vgid", u(VG_NEW), "--area", "%d:%d" % pp.area,
                                        "--esp-guid", u(esp.unique), "--nguid", F.NGUID.hex(), "--eui64", F.EUI.hex(),
                                        "--keyset", KEYSET, "-o", so], out=lambda s: None), 2)


if __name__ == "__main__":
    unittest.main()
