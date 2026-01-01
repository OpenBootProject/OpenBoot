# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""tools/nvram/nvbank.py on synthetic banks, and the privacy rule of the committed fixture."""
import os
import struct
import sys
import tempfile
import unittest
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "tools", "nvram"))
import nvbank  # noqa: E402

OB = "FD403708-AA82-4678-8ABD-058176114E5A"


def bank(rows):
    b = bytearray(b"\xff" * nvbank.BANK_SIZE)
    b[0:4] = b"3VVN"
    struct.pack_into("<II", b, 4, nvbank.BANK_SIZE, 9)
    b[12:16] = bytes((0xFE, 0x5A, 1, 0))
    off = nvbank.HDR
    for guid, name, val in rows:
        n = name + b"\0"
        r = bytearray(nvbank.REC_HDR)
        struct.pack_into("<H", r, 0, nvbank.MAGIC)
        r[2] = 0x7F
        struct.pack_into("<II", r, 8, len(n), len(val))
        r[16:32] = guid
        struct.pack_into("<I", r, 32, zlib.crc32(val))
        b[off:off + len(r) + len(n) + len(val)] = bytes(r) + n + val
        off += len(r) + len(n) + len(val)
    return b


class Nvbank(unittest.TestCase):
    def test_sanitize_keeps_three_values_and_the_layout(self):
        rows = [(nvbank.SYS_GUID, b"boot-args", b"-v"), (nvbank.SYS_GUID, b"current-network", b"secret-network"),
                (nvbank.COM_GUID, b"auto-boot", b"true"), (nvbank.SYS_GUID, b"boot-volume", b"vol"),
                (nvbank.SYS_GUID, b"fmm-mobileme-token-FMM", b"token-bytes")]
        src = bank(rows)
        with tempfile.TemporaryDirectory() as d:
            a, o = os.path.join(d, "a.bin"), os.path.join(d, "o.bin")
            open(a, "wb").write(src)
            self.assertEqual(nvbank.main(["sanitize", a, "-o", o]), 0)
            out = open(o, "rb").read()
        self.assertNotIn(b"secret-network", out)
        self.assertNotIn(b"token-bytes", out)
        vol = [r for r in nvbank.records(out) if r["name"] == b"boot-volume"][0]
        self.assertEqual(out[vol["d0"]:vol["d0"] + vol["dlen"]], b"Z" * vol["dlen"])   # "vol" is not a three-GUID value: Z-filled
        before, after = list(nvbank.records(src)), list(nvbank.records(out))
        self.assertEqual([(r["off"], r["name"], r["dlen"]) for r in before], [(r["off"], r["name"], r["dlen"]) for r in after])
        for r in after:
            self.assertTrue(r["crc_ok"], r["name"])
            v = out[r["d0"]:r["d0"] + r["dlen"]]
            if r["name"] in nvbank.KEEP:
                self.assertEqual(v, src[r["d0"]:r["d0"] + r["dlen"]])
            else:
                self.assertEqual(v, b"\x5a" * r["dlen"])

    def test_add_appends_a_present_record(self):
        src = bank([(nvbank.SYS_GUID, b"boot-args", b"-v")])
        with tempfile.TemporaryDirectory() as d:
            a, o = os.path.join(d, "a.bin"), os.path.join(d, "o.bin")
            open(a, "wb").write(src)
            self.assertEqual(nvbank.main(["add", a, "--guid", OB, "--name", "ob-autoboot", "--value", "1", "-o", o]), 0)
            out = open(o, "rb").read()
        last = list(nvbank.records(out))[-1]
        self.assertEqual((last["name"], last["state"], last["crc_ok"], last["guid"]), (b"ob-autoboot", 0x7F, True, nvbank.guid_bytes(OB)))
        self.assertEqual(out[last["d0"]:last["end"]], b"1")

    def test_extract_reads_the_text_dump_of_the_adt(self):
        b = bank([(nvbank.SYS_GUID, b"boot-args", b"-v")])
        dump = ("/device-tree\n  name: hex=00\n/device-tree/chosen\n  other: hex=00\n  nvram-proxy-data: hex=%s\n"
                "/device-tree/chosen/memory-map\n  nvram-proxy-data: hex=00\n" % b.hex()).encode()
        self.assertEqual(nvbank.extract(dump), bytes(b))

    def test_committed_fixture_carries_no_private_value(self):
        path = os.path.join(HERE, "fixtures", "nvram-bank-sanitized.bin")
        data = open(path, "rb").read()
        recs = list(nvbank.records(data))
        self.assertEqual(sum(1 for r in recs if r["state"] == 0x7F), 43)
        for r in recs:
            self.assertTrue(r["crc_ok"], r["name"])
            if r["name"] == b"boot-volume":
                # the maintainer's boot-volume names real volumes (APFS partition and volume-group GUIDs): only the synthetic GUIDs may be there
                self.assertEqual(data[r["d0"]:r["end"]], b":".join(nvbank.SYNTHETIC_GUIDS), r["name"])
            elif r["name"] not in nvbank.KEEP:
                self.assertEqual(data[r["d0"]:r["end"]], b"\x5a" * r["dlen"], r["name"])
        # no GUID text anywhere in the fixture except the synthetic ones
        import re
        found = set(re.findall(rb"[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}", data))
        self.assertEqual(found, set(nvbank.SYNTHETIC_GUIDS))
        # and no value but the three kept ones and boot-volume is anything but filler
        for r in recs:
            if r["name"] not in nvbank.KEEP + (b"boot-volume",):
                self.assertEqual(set(data[r["d0"]:r["end"]]), {0x5A}, r["name"])


if __name__ == "__main__":
    unittest.main()
