# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import os
import struct
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import pe_norm  # noqa: E402

CODE = bytes(range(1, 65))
FILE_ALIGN = 0x200


def build_pe(with_cert=True):
    """Minimal PE32+ with one section holding code, export, resource and debug (RSDS) data; returns (bytes, offsets)."""
    pe = 0x80
    opt_size = 112 + 16 * 8
    hdr = bytearray(0x400)
    hdr[0:2] = b"MZ"
    struct.pack_into("<I", hdr, 0x3C, pe)
    hdr[pe:pe + 4] = b"PE\0\0"
    coff = pe + 4
    struct.pack_into("<HHIIIHH", hdr, coff, 0xAA64, 1, 0x11223344, 0, 0, opt_size, 0x22)
    opt = coff + 20
    struct.pack_into("<H", hdr, opt, 0x20B)
    struct.pack_into("<I", hdr, opt + 64, 0xDEADBEEF)  # CheckSum
    struct.pack_into("<I", hdr, opt + 108, 16)  # NumberOfRvaAndSizes
    dd = opt + 112
    sec = opt + opt_size
    va, raw = 0x1000, 0x400
    hdr[sec:sec + 8] = b".text\0\0\0"
    struct.pack_into("<IIII", hdr, sec + 8, 0x400, va, 0x400, raw)
    body = bytearray(0x400)
    body[0:64] = CODE
    exp_off, res_off, dbg_off, rsds_off = 0x40, 0x80, 0xC0, 0x100
    struct.pack_into("<I", body, exp_off + 4, 0x55555555)
    struct.pack_into("<I", body, res_off + 4, 0x66666666)
    struct.pack_into("<IIHHIIII", body, dbg_off, 0, 0x77777777, 0, 0, 2, 40, va + rsds_off, raw + rsds_off)
    body[rsds_off:rsds_off + 4] = b"RSDS"
    body[rsds_off + 4:rsds_off + 20] = bytes(range(0xA0, 0xB0))
    struct.pack_into("<I", body, rsds_off + 20, 7)
    body[rsds_off + 24:rsds_off + 30] = b"x.pdb\0"
    struct.pack_into("<II", hdr, dd + 0, va + exp_off, 40)
    struct.pack_into("<II", hdr, dd + 16, va + res_off, 16)
    struct.pack_into("<II", hdr, dd + 48, va + dbg_off, 28)
    img = bytearray(hdr[:raw] + body)
    cert_at = len(img)
    if with_cert:
        cert = struct.pack("<IHH", 24, 0x200, 2) + b"SIGNATURE12345678"[:16]
        img += cert
        struct.pack_into("<II", img, dd + 32, cert_at, len(cert))
    return bytes(img), dict(pe=pe, coff=coff, opt=opt, dd=dd, raw=raw, exp=raw + exp_off, res=raw + res_off,
                            dbg=raw + dbg_off, rsds=raw + rsds_off, cert=cert_at)


class PeNormTest(unittest.TestCase):
    def test_zeroed_fields(self):
        data, o = build_pe()
        out = pe_norm.normalise_pe(data)
        u32 = lambda buf, off: struct.unpack_from("<I", buf, off)[0]
        self.assertNotEqual(u32(data, o["coff"] + 4), 0)
        self.assertEqual(u32(out, o["coff"] + 4), 0)
        self.assertEqual(u32(out, o["opt"] + 64), 0)
        self.assertEqual(u32(out, o["exp"] + 4), 0)
        self.assertEqual(u32(out, o["res"] + 4), 0)
        self.assertEqual(u32(out, o["dbg"] + 4), 0)
        self.assertEqual(out[o["rsds"] + 4:o["rsds"] + 20], bytes(16))
        self.assertEqual(u32(out, o["rsds"] + 20), 0)
        self.assertEqual(out[o["rsds"] + 24:o["rsds"] + 30], b"x.pdb\0")  # the PDB path stays
        self.assertEqual(struct.unpack_from("<II", out, o["dd"] + 32), (0, 0))
        self.assertEqual(len(out), o["cert"])  # truncated at the certificate table
        self.assertEqual(out[o["raw"]:o["raw"] + 64], CODE)  # code untouched

    def test_only_listed_bytes_change(self):
        data, o = build_pe(with_cert=False)
        out = pe_norm.normalise_pe(data)
        self.assertEqual(len(out), len(data))
        diff = [i for i in range(len(data)) if data[i] != out[i]]
        allowed = set()
        for off, n in ((o["coff"] + 4, 4), (o["opt"] + 64, 4), (o["exp"] + 4, 4), (o["res"] + 4, 4), (o["dbg"] + 4, 4),
                       (o["rsds"] + 4, 16), (o["rsds"] + 20, 4)):
            allowed.update(range(off, off + n))
        self.assertTrue(set(diff) <= allowed)

    def test_two_builds_collapse(self):
        a, _ = build_pe()
        b = bytearray(a)
        b[136:140] = b"\x01\x02\x03\x04"  # another timestamp
        self.assertEqual(pe_norm.normalise_pe(a), pe_norm.normalise_pe(bytes(b)))

    def test_not_pe(self):
        with self.assertRaises(ValueError):
            pe_norm.normalise_pe(b"hello")

    def test_inf(self):
        inf = b"[Version]\r\nSignature=\"$WINDOWS NT$\"\r\n  DriverVer = 12/04/2026,1.2.3.4\r\nClass=Foo\r\n"
        self.assertEqual(pe_norm.normalise_inf(inf), b"[Version]\r\nSignature=\"$WINDOWS NT$\"\r\nClass=Foo\r\n")

    def test_cli(self):
        data, _ = build_pe()
        with tempfile.TemporaryDirectory() as d:
            src, dst = os.path.join(d, "a.sys"), os.path.join(d, "b.sys")
            with open(src, "wb") as f:
                f.write(data)
            r = subprocess.run([sys.executable, "-I", os.path.join(os.path.dirname(HERE), "pe_norm.py"), src, dst])
            self.assertEqual(r.returncode, 0)
            with open(dst, "rb") as f:
                self.assertEqual(f.read(), pe_norm.normalise_pe(data))


if __name__ == "__main__":
    unittest.main()
