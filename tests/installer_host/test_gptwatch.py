# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "tools", "vmtest", "setup-tripwire"))
import gptwatch as G  # noqa: E402
import mkdisk as M  # noqa: E402

BS = 4096
NSZE = 1 << 20  # synthetic 4 GiB disk


def mklog(records, sector=BS):
    """records: ('write', lba, nsec) | ('discard', lba, nsec) | ('flush',). Same layout as QEMU's blklogwrites."""
    out = bytearray(sector)
    struct.pack_into("<QQQI", out, 0, G.LOG_MAGIC, 1, len(records), sector)
    for r in records:
        e = bytearray(sector)
        if r[0] == "flush":
            struct.pack_into("<4Q", e, 0, 0, 0, G.FLAG_FLUSH, 0)
            out += e
        elif r[0] == "discard":
            struct.pack_into("<4Q", e, 0, r[1], r[2], G.FLAG_DISCARD, 0)
            out += e
        else:
            struct.pack_into("<4Q", e, 0, r[1], r[2], 0, 0)
            out += e
            out += bytes([r[1] & 0xFF]) * (r[2] * sector)
    return bytes(out)


class Log(unittest.TestCase):
    def test_parse_kinds(self):
        e = G.parse_log(mklog([("write", 2, 1), ("flush",), ("discard", 9, 2)]))
        self.assertEqual([x[0] for x in e], ["write", "flush", "discard"])
        self.assertEqual((e[0][1], e[0][2]), (2 * BS, BS))
        self.assertEqual((e[2][1], e[2][2]), (9 * BS, 2 * BS))

    def test_truncated_record_ignored(self):
        d = mklog([("write", 5, 1), ("write", 6, 4)])
        e = G.parse_log(d[:-100])
        self.assertEqual(len(e), 1)

    def test_empty_log_is_no_writes(self):
        self.assertEqual(G.parse_log(b""), [])

    def test_bad_magic(self):
        with self.assertRaises(G.LogError):
            G.parse_log(b"\0" * 8192)

    def test_clean_run_no_hits(self):
        e = G.parse_log(mklog([("write", 1000, 8), ("write", NSZE - 7, 1), ("flush",), ("discard", 6, 1)]))
        self.assertEqual(G.violations(e, NSZE), [])

    def test_head_hits(self):
        for lba in range(6):
            e = G.parse_log(mklog([("write", lba, 1)]))
            self.assertEqual(len(G.violations(e, NSZE)), 1, lba)

    def test_tail_hits(self):
        for lba in range(NSZE - 6, NSZE):
            e = G.parse_log(mklog([("write", lba, 1)]))
            v = G.violations(e, NSZE)
            self.assertEqual((len(v), v[0]["area"]), (1, "tail"), lba)

    def test_straddling_write_hits(self):
        e = G.parse_log(mklog([("write", 4, 8), ("write", NSZE - 8, 3)]))
        self.assertEqual(len(G.violations(e, NSZE)), 2)

    def test_discard_of_gpt_hits(self):
        e = G.parse_log(mklog([("discard", 0, 64)]))
        self.assertEqual(G.violations(e, NSZE)[0]["kind"], "discard")

    def test_identical_rewrite_flagged(self):
        e = G.parse_log(mklog([("write", 2, 1)]))
        same = bytearray(NSZE * 0 + 4 * BS)
        same[2 * BS:3 * BS] = bytes([2]) * BS
        v = G.violations(e, NSZE, BS, same)
        self.assertTrue(v[0]["identical"])
        v = G.violations(e, NSZE, BS, bytearray(4 * BS))
        self.assertFalse(v[0]["identical"])


class Gpt(unittest.TestCase):
    def test_synthetic_disk_valid(self):
        blocks, parts = M.build(32 * 1024 * 1024, 0)
        img = bytearray(34 * BS)  # head only is read by read_gpt
        for lba, b in blocks.items():
            if lba < 34:
                img[lba * BS:lba * BS + len(b)] = b
        h, es = G.read_gpt(img)
        self.assertTrue(h["header_crc_ok"])
        self.assertTrue(h["array_crc_ok"])
        self.assertEqual(len(es), 7)
        self.assertEqual([e["first"] for e in es], sorted(e["first"] for e in es))
        for a, b in zip(es, es[1:]):
            self.assertLess(a["last"], b["first"])

    def test_diff_detects_attr_change(self):
        a, _ = M.build(32 * 1024 * 1024, 0)
        b, _ = M.build(32 * 1024 * 1024, 0x8000000000000001)
        ia = bytearray(4 * BS)
        ib = bytearray(4 * BS)
        for img, bl in ((ia, a), (ib, b)):
            for lba in (0, 1, 2):
                img[lba * BS:(lba + 1) * BS] = bl[lba]
        d = G.diff_gpt(ia, ib)
        self.assertTrue(any("entry 5" in x for x in d), d)
        self.assertEqual(G.diff_gpt(ia, ia), [])

    @unittest.skipUnless(shutil.which("qemu-io"), "qemu-io not installed")
    def test_real_blklogwrites_log(self):
        with tempfile.TemporaryDirectory() as d:
            img, log = os.path.join(d, "d.raw"), os.path.join(d, "d.log")
            with open(img, "wb") as f:
                f.truncate(64 * BS)
            open(log, "wb").close()  # blklogwrites needs the log file to exist
            r = subprocess.run(["qemu-io", "-c", "write -P 0xab %d %d" % (8 * BS, BS), "-c", "write -z 0 %d" % BS,
                                "-c", "discard %d %d" % (BS, BS), "-c", "flush", "--image-opts",
                                "driver=blklogwrites,file.driver=file,file.filename=%s,log.driver=file,log.filename=%s,"
                                "log-sector-size=%d" % (img, log, BS)], capture_output=True)
            if r.returncode != 0:
                self.skipTest("blklogwrites driver unavailable")
            e = G.parse_log(open(log, "rb").read())
            kinds = [x[0] for x in e]
            self.assertEqual(kinds.count("write"), 2)
            self.assertIn("discard", kinds)
            v = G.violations(e, 64)
            self.assertEqual(sorted((x["kind"], x["lba"]) for x in v), [("discard", 1), ("write", 0)])


if __name__ == "__main__":
    unittest.main()
