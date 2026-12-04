# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The binary side of the Python slot model: obslot pack/parse, mkslot, and the owner-layout equivalence with the compiled constants (M0)."""
import hashlib
import os
import struct
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tools", "slot"))

import derive  # noqa: E402
import gptmodel as G  # noqa: E402
import mkslot  # noqa: E402
import obslot as O  # noqa: E402

OWNER_GPT = os.path.join(ROOT, "tests", "dbg_host", "fixtures", "j716s_gpt_raw.bin")
VG = bytes(range(0x20, 0x30))
sys.path.insert(0, os.path.join(ROOT, "tests", "fixtures"))
import mk_owner_slot as OWNER  # noqa: E402  (the synthetic values of the fixture slot)
OWNER_AREA = OWNER.AREA
OWNER_LOG_GUID = OWNER.LOG_GUID


def ent(i, f=1000, l=2000):
    return struct.pack("<16s16sQQQ72s", bytes([0x40 + i]) * 16, bytes([0x50 + i]) * 16, f, l, 0, b"\0" * 72)


def fields(**over):
    f = dict(install_id=bytes(range(0x10, 0x20)), vgid=VG, disk_guid=bytes(range(0x30, 0x40)), nguid=bytes(range(0x50, 0x60)),
             eui64=bytes(range(0x70, 0x78)), nsze=177031761, lba_bytes=4096, mode=1, area_first=1000, area_last=2000,
             apple_entries=[ent(0), ent(1), ent(2)], sealed_by="test 1")
    f.update(over)
    return f


class Slot(unittest.TestCase):
    def test_round_trip(self):
        f = fields()
        b = O.pack(f)
        self.assertEqual(len(b), O.REGION_SIZE)
        s = O.parse(b)
        self.assertIsInstance(s, dict)
        for k, v in f.items():
            self.assertEqual(s[k], v, k)
        self.assertIsNone(s["tp"])
        self.assertEqual(s["size"], O.FIXED_SIZE + 32)

    def test_round_trip_with_tp_and_log(self):
        tp = bytes((i * 7 + 1) & 0xFF for i in range(81388))
        f = fields(mode=2, log_guid=b"\x99" * 16, log_first=5000, log_last=5100, tp=tp)
        s = O.parse(O.pack(f))
        self.assertEqual(s["tp"], tp)
        self.assertEqual((s["log_first"], s["log_last"]), (5000, 5100))
        self.assertEqual(s["tp_off"], O.FIXED_SIZE)

    def test_empty(self):
        self.assertEqual(O.parse(bytes(O.REGION_SIZE)), "slot-empty")

    def test_fixed_offsets_of_the_layout(self):
        b = O.pack(fields())
        self.assertEqual(b[:8], b"OBSLOT01")
        self.assertEqual(struct.unpack_from("<III", b, 8), (1, O.FIXED_SIZE + 32, 0))
        self.assertEqual(b[20:36], bytes(range(0x10, 0x20)))
        self.assertEqual(struct.unpack_from("<Q", b, 96)[0], 177031761)
        self.assertEqual(b[132:132 + 128], ent(0))
        self.assertEqual(b[2180:2212], hashlib.sha256(ent(0) + ent(1) + ent(2)).digest())
        self.assertEqual(b[2288:2288 + 6], b"test 1")
        self.assertEqual(b[O.FIXED_SIZE + 0:O.FIXED_SIZE + 32], hashlib.sha256(b[:O.FIXED_SIZE]).digest())

    def test_v2_layout_and_round_trip(self):
        n1 = hashlib.sha256(b"n1").digest()
        f = fields(version=2, n1_size=777, n1_sha256=n1, esp_guid=b"\xa1" * 16)
        b = O.pack(f)
        self.assertEqual(struct.unpack_from("<I", b, 8)[0], 2)
        self.assertEqual(struct.unpack_from("<I", b, 2320)[0], 777)
        self.assertEqual(b[2324:2356], n1)
        self.assertEqual(b[2356:2372], b"\xa1" * 16)
        s = O.parse(b)
        self.assertEqual((s["version"], s["n1_size"], s["n1_sha256"], s["esp_guid"]), (2, 777, n1, b"\xa1" * 16))
        self.assertEqual(O.parse(O.pack(fields()))["n1_size"], 0)  # v1 reads as no N1

    def test_v2_rules(self):
        n1 = hashlib.sha256(b"n1").digest()
        good = fields(version=2, n1_size=777, n1_sha256=n1, esp_guid=b"\xa1" * 16)
        for name, off, val, want in (
                ("digest_zero", 2324, bytes(32), "slot-field"),
                ("esp_zero", 2356, bytes(16), "slot-field"),
                ("size_zero_with_digest", 2320, bytes(4), "slot-field"),
                ("reserved_after_v2", 2372, b"\1", "slot-field"),
                ("reserved_tail", O.FIXED_SIZE - 1, b"\1", "slot-field")):
            self.assertEqual(O.parse(self.mut(off, val, f=good)), want, name)
        v1 = fields()
        self.assertEqual(O.parse(self.mut(2320, b"\1", f=v1)), "slot-field")  # v1: the v2 area is reserved zero
        with self.assertRaises(ValueError):
            O.pack(fields(version=1, n1_size=5))  # n1 fields on a v1 slot

    def mut(self, off, val, size=None, f=None):
        b = bytearray(O.pack(f or fields()))
        b[off:off + len(val)] = val
        return O.reseal(bytes(b), size)

    def test_refusals_by_name(self):
        z = lambda n: bytes(n)  # noqa: E731
        u32 = lambda v: struct.pack("<I", v)  # noqa: E731
        u64 = lambda v: struct.pack("<Q", v)  # noqa: E731
        good = O.pack(fields())
        cases = [
            ("wrong_magic", b"OBSLOX01" + good[8:], "slot-magic"),
            ("wrong_version", self.mut(8, u32(3)), "slot-version"),
            ("bad_trailer_hash", good[:O.FIXED_SIZE] + b"\xaa" + good[O.FIXED_SIZE + 1:], "slot-hash"),
            ("covered_byte_changed", good[:108] + u32(0) + good[112:], "slot-hash"),
            ("size_over_region", good[:12] + u32(O.REGION_SIZE + 16) + good[16:], "slot-size"),
            ("size_under_fixed", good[:12] + u32(O.FIXED_SIZE + 31) + good[16:], "slot-size"),
            ("truncated", good[:0x2000], "slot-size"),
            ("short_of_region", good[:O.FIXED_SIZE + 32], "slot-size"),
            ("apple_count_17", self.mut(128, u32(17)), "slot-field"),
            ("mode_3", self.mut(108, u32(3)), "slot-field"),
            ("reserved_nonzero_92", self.mut(92, b"\1"), "slot-field"),
            ("reserved_nonzero_2228", self.mut(2228, b"\1"), "slot-field"),
            ("reserved_nonzero_tail", self.mut(O.FIXED_SIZE - 1, b"\1"), "slot-field"),
            ("flags_set", self.mut(16, u32(1)), "slot-field"),
            ("area_first_gt_last", self.mut(112, u64(3000)), "slot-field"),
            ("lba_bytes_512", self.mut(104, u32(512)), "slot-field"),
            ("apple_sha_mismatch", self.mut(2180 + 5, bytes([good[2180 + 5] ^ 1])), "slot-field"),
            ("apple_entry_changed", self.mut(132 + 128 * 2 + 9, bytes([good[132 + 128 * 2 + 9] ^ 1])), "slot-field"),
            ("apple_entry_past_count", self.mut(132 + 128 * 3, b"\1"), "slot-field"),
            ("tail_nonzero", good[:O.FIXED_SIZE + 33] + b"\1" + good[O.FIXED_SIZE + 34:], "slot-field"),
            ("log_guid_in_mode_1", self.mut(2212, b"\1"), "slot-field"),
            ("mode_2_without_log", self.mut(108, u32(2)), "slot-field"),
            ("sealed_by_unterminated", self.mut(2288, b"x" * 32), "slot-field"),
            ("tp_none_with_sha", self.mut(2256, b"\1"), "slot-field"),
            ("tp_too_big", self.mut(2248, u32(O.FIXED_SIZE) + u32(0x3C001)), "slot-field"),
            ("tp_runs_into_trailer", self.mut(2248, u32(O.FIXED_SIZE) + u32(100)), "slot-field"),
            ("tp_inside_fixed_part", self.mut(2248, u32(0x100) + u32(16), O.FIXED_SIZE + 64), "slot-field"),
            ("tp_offset_wraps", self.mut(2248, u32(0xFFFFFF00) + u32(0x200)), "slot-field"),
        ]
        for name, b, want in cases:
            with self.subTest(name):
                self.assertEqual(O.parse(b), want)

    def test_tp_sha_mismatch(self):
        tp = b"\x07" * 64
        b = bytearray(O.pack(fields(tp=tp)))
        b[2256] ^= 1
        self.assertEqual(O.parse(O.reseal(bytes(b))), "slot-field")

    def test_pack_refuses_what_cannot_be_a_slot(self):
        with self.assertRaises(ValueError):
            O.pack(fields(apple_entries=[ent(i) for i in range(17)]))
        with self.assertRaises(ValueError):
            O.pack(fields(tp=bytes(O.TP_MAX + 1)))


class Mkslot(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        with open(OWNER_GPT, "rb") as f:
            cls.dump = f.read()

    def test_owner_layout_derives_the_slot_window(self):
        """mkslot on the synthetic owner GPT, then derive, gives the slot's area and the log volume as the second window."""
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "slot.bin")
            r = subprocess.run([sys.executable, "-I", os.path.join(ROOT, "tools", "slot", "mkslot.py"), "--from-gpt", OWNER_GPT, "--area", "%d:%d" % OWNER_AREA, "--log-guid", OWNER_LOG_GUID,
                                "--vgid", "11111111-2222-3333-4444-555555555555", "--install-id", "00112233445566778899aabbccddeeff", "--no-nguid", "-o", out],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            with open(out, "rb") as f:
                slot_bytes = f.read()
        s = O.parse(slot_bytes.ljust(O.REGION_SIZE, b"\0"))
        self.assertIsInstance(s, dict)
        self.assertEqual((s["area_first"], s["area_last"]), OWNER_AREA)
        self.assertEqual(s["mode"], 2)
        self.assertEqual(len(s["apple_entries"]), 3)             # ISC, APFS, Recovery: the log entry is the fourth Apple-set slot
        view, nsze = G.load_raw(self.dump)
        w = derive.derive(s, view, G.Geometry(nsze, 4096, 1, s["nguid"], s["eui64"]), s["vgid"])
        self.assertIsInstance(w, derive.Window, w)
        self.assertEqual((w.first, w.last), OWNER_AREA)
        self.assertEqual((w.log_first, w.log_last), OWNER.LOG)
        self.assertIsNotNone(w.esp_guid)

    def test_another_vgid_is_refused(self):
        s = O.parse(mkslot.build(self.dump, VG, OWNER_AREA, None, no_nguid=True))
        view, nsze = G.load_raw(self.dump)
        self.assertEqual(derive.derive(s, view, G.Geometry(nsze, 4096, 1, s["nguid"], s["eui64"]), b"\0" * 16), "slot-vgid")

    def test_disk_guid_check_must_match_the_dump(self):
        with self.assertRaises(mkslot.MkslotError):
            mkslot.build(self.dump, VG, (1, 2), None, disk_guid_check=b"\0" * 16, no_nguid=True)

    def test_nguid_must_be_explicit_or_waived_and_the_waiver_is_recorded(self):
        area = OWNER_AREA
        with self.assertRaises(mkslot.MkslotError):
            mkslot.build(self.dump, VG, area, None)
        with self.assertRaises(mkslot.MkslotError):
            mkslot.build(self.dump, VG, area, None, nguid=b"\x01" * 16)
        with self.assertRaises(mkslot.MkslotError):
            mkslot.build(self.dump, VG, area, None, nguid=b"\x01" * 16, eui64=b"\x02" * 8, no_nguid=True)
        with self.assertRaises(mkslot.MkslotError):
            mkslot.build(self.dump, bytes(16), area, None, no_nguid=True)
        s = O.parse(mkslot.build(self.dump, VG, area, None, nguid=b"\x01" * 16, eui64=b"\x02" * 8))
        self.assertEqual((s["nguid"], s["eui64"]), (b"\x01" * 16, b"\x02" * 8))
        self.assertNotIn("no-nguid", s["sealed_by"])
        s = O.parse(mkslot.build(self.dump, VG, area, None, no_nguid=True))
        self.assertIn("no-nguid", s["sealed_by"])

    def test_zero_vgid_or_disk_guid_slot_is_refused(self):
        for key in ("vgid", "disk_guid"):
            self.assertEqual(O.parse(O.pack(fields(**{key: bytes(16)}))), "slot-field")
        self.assertIsInstance(O.parse(O.pack(fields(mode=0, vgid=bytes(16), disk_guid=bytes(16)))), dict)  # a record-only slot may be unbound

    def test_no_area_no_cfg_is_a_usage_error(self):
        with tempfile.TemporaryDirectory() as d:
            r = subprocess.run([sys.executable, "-I", os.path.join(ROOT, "tools", "slot", "mkslot.py"), "--from-gpt", OWNER_GPT, "--vgid",
                                "11111111-2222-3333-4444-555555555555", "--install-id", "random", "-o", os.path.join(d, "x")], capture_output=True, text=True)
            self.assertEqual(r.returncode, 1)


if __name__ == "__main__":
    unittest.main()
