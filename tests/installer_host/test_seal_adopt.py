# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""seal adopt: re-bind an installed slot to a new volume group (new vgid, fresh install id, version guard). Synthetic geometry only."""
import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from fakes import gptfake as F  # noqa: E402
import derive  # noqa: E402
import gptread  # noqa: E402
import obslot  # noqa: E402
import seal  # noqa: E402
import test_seal as TS  # noqa: E402

CARRIED = ("disk_guid", "nguid", "eui64", "nsze", "lba_bytes", "mode", "area_first", "area_last", "log_guid", "log_first", "log_last")
NEW_VG = b"\x5a" * 16


def parse(sealed):
    return obslot.parse(sealed[seal.OBJECT_SLOT_OFF:seal.OBJECT_SLOT_OFF + obslot.REGION_SIZE])


class Adopt(unittest.TestCase):
    def v2(self):
        g, pp, post, esp = TS.setup()
        sealed, _ = seal.finish(TS.release_obj(), TS.fresh_fields(post, pp, esp), post, TS.KEYSET)
        return post, esp, parse(sealed)

    def v1(self):
        post, esp, s2 = self.v2()
        raw = obslot.pack(dict(s2, version=1, n1_size=0, n1_sha256=bytes(32), esp_guid=bytes(16)))
        s1 = obslot.parse(raw)
        self.assertEqual(s1["version"], 1)
        return post, esp, s1

    def test_from_v2_carries_and_rebinds(self):
        post, esp, old = self.v2()
        lines = []
        f = seal.build_adopt(old, post, NEW_VG, out=lines.append)
        for k in CARRIED:
            self.assertEqual(f[k], old[k], k)
        self.assertEqual(f["vgid"], NEW_VG)
        self.assertNotEqual(f["install_id"], old["install_id"])
        self.assertEqual(len(f["install_id"]), 16)
        self.assertEqual(f["version"], 2)
        self.assertEqual((f["n1_size"], f["n1_sha256"], f["esp_guid"]), (old["n1_size"], old["n1_sha256"], esp.unique))
        self.assertEqual(f["tp"], old["tp"])
        self.assertEqual(f["sealed_by"], "obinstall adopt 1")
        self.assertEqual(lines, [])  # unchanged live set: no apple_diff
        sealed, rec = seal.finish(TS.release_obj(), f, post, TS.KEYSET)
        slot = parse(sealed)
        self.assertEqual(seal.verdict(slot, post), "window")
        self.assertEqual(rec["slot_version"], 2)

    def test_from_v1_to_v2_with_new_n1(self):
        post, esp, old = self.v1()
        f = seal.build_adopt(old, post, NEW_VG, n1=TS.N1, out=lambda s: None)
        self.assertEqual(f["version"], 2)
        self.assertEqual(f["esp_guid"], esp.unique)
        self.assertEqual(f["n1_size"], len(TS.N1))
        seal.finish(TS.release_obj(), f, post, TS.KEYSET)

    def test_from_v1_stays_v1_shaped_without_n1(self):
        post, esp, old = self.v1()
        f = seal.build_adopt(old, post, NEW_VG, out=lambda s: None)
        self.assertFalse(f.get("n1_size"))
        sealed, _ = seal.finish(TS.release_obj(), f, post, TS.KEYSET)
        self.assertEqual(seal.verdict(parse(sealed), post), "window")

    def test_install_id_given_is_used(self):
        post, esp, old = self.v2()
        f = seal.build_adopt(old, post, NEW_VG, install_id=b"\x33" * 16, out=lambda s: None)
        self.assertEqual(f["install_id"], b"\x33" * 16)
        a = seal.build_adopt(old, post, NEW_VG, out=lambda s: None)["install_id"]
        b = seal.build_adopt(old, post, NEW_VG, out=lambda s: None)["install_id"]
        self.assertNotEqual(a, b)

    def test_derive_new_vgid_window_old_vgid_refused(self):
        post, esp, old = self.v2()
        f = seal.build_adopt(old, post, NEW_VG, out=lambda s: None)
        sealed, _ = seal.finish(TS.release_obj(), f, post, TS.KEYSET)
        slot = parse(sealed)
        geo = derive.Geometry(post.nsze, 4096, 1, slot["nguid"], slot["eui64"], 1)
        view = gptread.to_view(post)
        self.assertNotIsInstance(derive.derive(slot, view, geo, NEW_VG), str)
        self.assertEqual(derive.derive(slot, view, geo, old["vgid"]), "slot-vgid")

    def test_max_version_1_drops_n1_with_a_note(self):
        post, esp, old = self.v2()
        lines = []
        f = seal.build_adopt(old, post, NEW_VG, max_version=1, out=lines.append)
        self.assertEqual(f["version"], 1)
        for k in ("n1_size", "n1_sha256", "esp_guid"):
            self.assertFalse(any(f.get(k, b"")), k)
        self.assertTrue(any("n1" in ln.lower() and "drop" in ln.lower() for ln in lines), lines)
        sealed, rec = seal.finish(TS.release_obj(), f, post, TS.KEYSET)
        s = parse(sealed)
        self.assertEqual((s["version"], s["n1_size"]), (1, 0))
        self.assertEqual(rec["slot_version"], 1)
        self.assertEqual(seal.verdict(s, post), "window")

    def test_max_version_1_refuses_a_new_n1(self):
        post, esp, old = self.v2()
        with self.assertRaises(seal.SealError):
            seal.build_adopt(old, post, NEW_VG, n1=TS.N1, max_version=1, out=lambda s: None)

    def test_max_version_out_of_range(self):
        post, esp, old = self.v2()
        for mv in (0, 3):
            with self.assertRaises(seal.SealError):
                seal.build_adopt(old, post, NEW_VG, max_version=mv, out=lambda s: None)

    def test_refuses_mode0(self):
        post, esp, old = self.v2()
        with self.assertRaises(seal.SealError):
            seal.build_adopt(dict(old, mode=0), post, NEW_VG, out=lambda s: None)

    def test_refuses_another_disk(self):
        post, esp, old = self.v2()
        with self.assertRaises(seal.SealError):
            seal.build_adopt(old, gptread.Gpt(post.nsze, b"\x01" * 16, post.entries), NEW_VG, out=lambda s: None)
        with self.assertRaises(seal.SealError):
            seal.build_adopt(old, gptread.Gpt(post.nsze + 8, post.disk_guid, post.entries), NEW_VG, out=lambda s: None)

    def test_refuses_zero_or_same_vgid(self):
        post, esp, old = self.v2()
        for vg in (bytes(16), old["vgid"]):
            with self.assertRaises(seal.SealError):
                seal.build_adopt(old, post, vg, out=lambda s: None)

    def test_refuses_a_moved_log(self):
        import struct
        g = F.gpt()
        old = F.legacy_slot(g)  # mode 2: the log partition is in the live table
        lg = g.by_unique(old["log_guid"])
        self.assertIsNotNone(lg)
        raw = bytearray(lg.raw)
        struct.pack_into("<QQ", raw, 32, lg.first + 8, lg.last + 8)
        moved = gptread.with_entries(g, [gptread.Entry(e.index, bytes(raw)) if e.unique == lg.unique else e for e in g.entries])
        with self.assertRaises(seal.SealError) as c:
            seal.build_adopt(old, moved, NEW_VG, out=lambda s: None)
        self.assertIn("log", str(c.exception))

    def test_refuses_esp_outside_area(self):
        post, esp, old = self.v2()
        # the live table has no ESP inside the area any more
        gone = gptread.Gpt(post.nsze, post.disk_guid, [e for e in post.entries if e.unique != esp.unique])
        with self.assertRaises(seal.SealError):
            seal.build_adopt(old, gone, NEW_VG, out=lambda s: None)
        # the pinned N1's ESP is not the area's ESP
        with self.assertRaises(seal.SealError):
            seal.build_adopt(dict(old, esp_guid=b"\x55" * 16), post, NEW_VG, out=lambda s: None)

    def test_apple_diff_printed_no_typed_word(self):
        post, esp, old = self.v2()
        extra = gptread.add_entry(post, TS.G.entry(TS.G.T_APFS, TS.G.uid(9100), 41_000_000, 41_000_999))
        lines = []
        f = seal.build_adopt(old, extra, NEW_VG, out=lines.append)
        self.assertTrue(any(ln.startswith("apple_diff: ADDED") for ln in lines), lines)
        self.assertEqual(len(f["apple_entries"]), len(old["apple_entries"]) + 1)
        seal.finish(TS.release_obj(), f, extra, TS.KEYSET)


class Cli(unittest.TestCase):
    def test_cli_adopt_and_max_version(self):
        import tempfile
        from uuid import UUID
        g, pp, post, esp = TS.setup()
        sealed, _ = seal.finish(TS.release_obj(), TS.fresh_fields(post, pp, esp), post, TS.KEYSET)
        u = str(UUID(bytes_le=NEW_VG))
        with tempfile.TemporaryDirectory() as d:
            inst, obj, gpt = (os.path.join(d, n) for n in ("inst", "obj", "gpt"))
            for pth, data in ((inst, sealed), (obj, TS.release_obj()), (gpt, gptread.encode(post))):
                with open(pth, "wb") as fh:
                    fh.write(data)
            base = ["adopt", "--installed", inst, "--object", obj, "--gpt", gpt, "--vgid", u, "--keyset", TS.KEYSET]
            lines = []
            out = os.path.join(d, "o2")
            self.assertEqual(seal.main(base + ["--install-id", "07" * 16, "-o", out], out=lines.append), 0, lines)
            with open(out, "rb") as fh:
                s2 = parse(fh.read())
            self.assertEqual((s2["version"], s2["vgid"], s2["install_id"]), (2, NEW_VG, b"\x07" * 16))
            lines = []
            out1 = os.path.join(d, "o1")
            self.assertEqual(seal.main(base + ["--max-version", "1", "-o", out1], out=lines.append), 0, lines)
            with open(out1, "rb") as fh:
                self.assertEqual(parse(fh.read())["version"], 1)
            self.assertEqual(seal.main(base + ["-o", out], out=lambda s: None), 2)  # never overwrites


if __name__ == "__main__":
    unittest.main()
