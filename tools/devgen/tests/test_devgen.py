# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import copy
import os
import sys
import tempfile
import tomllib
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import devgen  # noqa: E402

REPO = os.path.abspath(os.path.join(HERE, "..", "..", ".."))

GOOD = """
[device]
name = "Test (X1)"
soc = "t1"
tier = "experimental"
chip_ids = [0x1000]
board_ids = [1, 2]
[layout]
dram_base = 0x1000
dram_end = 0x9000
island_anchor = 0x8000
lifeline_log_base = 0x7000
dbg_base = 0x6000
[cpu]
mask_stride = 4
psc_base = 0x100
psc_cluster_stride = 0x10
psc_clusters = 2
[quirks]
names = ["a-b", "c"]
"""


QUIRKS_TOML = """
[[quirk]]
name = "mcc-adt-carveouts"
stage = "el2-init"
summary = "s"
when_absent = "w"
[[quirk]]
name = "a-b"
stage = "x"
summary = "s"
when_absent = "w"
[[quirk]]
name = "c"
stage = "x"
summary = "s"
when_absent = "w"
"""
QUIRKS = devgen.parse_quirks(tomllib.loads(QUIRKS_TOML))
KNOWN = [q["name"] for q in QUIRKS]


def parse(text, soc="t1", board="x1"):
    return devgen.parse_descriptor(tomllib.loads(text), soc, board, KNOWN)


class Parse(unittest.TestCase):
    def bad(self, text, frag, **kw):
        with self.assertRaises(devgen.DevgenError) as c:
            parse(text, **kw)
        self.assertIn(frag, str(c.exception))

    def test_good(self):
        d = parse(GOOD)
        self.assertEqual(d["have"], 7)
        self.assertEqual(d["board_ids"], [1, 2])
        self.assertEqual(d["quirks"], ["a-b", "c"])

    def test_minimal(self):
        d = parse(GOOD.split("[layout]")[0])
        self.assertEqual(d["have"], 0)
        self.assertEqual(d["quirks"], [])

    def test_unknown_table_and_key(self):
        self.bad(GOOD + "[extra]\na=1\n", "unknown table")
        self.bad(GOOD.replace("dbg_base", "dbg_bas"), "unknown key")

    def test_expressions_rejected(self):
        self.bad(GOOD.replace("0x7000", '"0x7000"'), "must be an integer")
        self.bad(GOOD.replace("= 4", "= true"), "must be an integer")

    def test_tier(self):
        self.bad(GOOD.replace("experimental", "unknown"), "tier")
        self.bad(GOOD.replace("experimental", "bogus"), "tier")

    def test_soc_dir_mismatch(self):
        self.bad(GOOD, "does not match directory", soc="t2")

    def test_board_name(self):
        self.bad(GOOD, "file name", board="X-1")

    def test_ids(self):
        self.bad(GOOD.replace("[0x1000]", "[]"), "chip_ids")
        self.bad(GOOD.replace("[1, 2]", "[1, 1]"), "duplicates")
        self.bad(GOOD.replace("[0x1000]", "[0x100000000]"), "out of range")
        self.bad(GOOD.replace("[0x1000]", "[1,2,3,4,5,6,7,8,9]"), "chip_ids")

    def test_layout_all_or_none(self):
        self.bad(GOOD.replace("dbg_base = 0x6000\n", ""), "all five")

    def test_layout_ranges(self):
        self.bad(GOOD.replace("0x6000", "0x9001"), "outside DRAM")
        self.bad(GOOD.replace("dram_end = 0x9000", "dram_end = 0x1000"), "below")

    def test_psc_all_or_none(self):
        self.bad(GOOD.replace("psc_clusters = 2\n", ""), "all or none")
        self.bad(GOOD.replace("mask_stride = 4", "mask_stride = 0"), "out of range")
        self.bad(GOOD.replace("mask_stride = 4", "mask_stride = 33"), "above 32")

    def test_quirks(self):
        self.bad(GOOD.replace('"a-b", "c"', '"A"'), "bad quirk name")
        self.bad(GOOD.replace('"a-b", "c"', '"a", "a"'), "duplicate")
        self.bad(GOOD.replace('["a-b", "c"]', '["a","b","c","d","e","f","g","h","i"]'), "at most")

    def test_unknown_quirk_rejected(self):
        self.bad(GOOD.replace('"a-b", "c"', '"no-such"'), "no-such")
        with tempfile.TemporaryDirectory() as tmp:
            os.makedirs(os.path.join(tmp, "dev", "t1"))
            with open(os.path.join(tmp, "dev", "t1", "x1.toml"), "w") as f:
                f.write(GOOD.replace('"a-b", "c"', '"no-such"'))
            with self.assertRaises(devgen.DevgenError) as c:
                devgen.load_descriptors(os.path.join(tmp, "dev"), KNOWN)
            self.assertIn("x1.toml", str(c.exception))
            self.assertIn("no-such", str(c.exception))

    def test_name(self):
        self.bad(GOOD.replace("Test (X1)", 'Te\\"st'), "printable")
        self.bad(GOOD.replace("Test (X1)", ""), "printable")


class QuirksFile(unittest.TestCase):
    def bad(self, text, frag):
        with self.assertRaises(devgen.DevgenError) as c:
            devgen.parse_quirks(tomllib.loads(text))
        self.assertIn(frag, str(c.exception))

    def test_quirks_file_duplicate_or_bad_name_rejected(self):
        self.bad(QUIRKS_TOML + '[[quirk]]\nname = "c"\nstage = "x"\nsummary = "s"\nwhen_absent = "w"\n', "duplicate")
        self.bad(QUIRKS_TOML.replace('"c"', '"C_"'), "bad quirk name")

    def test_quirks_file_missing_when_absent_rejected(self):
        self.bad(QUIRKS_TOML.replace('when_absent = "w"\n', "", 1), "when_absent")
        self.bad(QUIRKS_TOML.replace('stage = "x"', 'stage = "x"\nbogus = "1"', 1), "unknown key")

    def test_more_than_32_rejected(self):
        rows = "".join(f'[[quirk]]\nname = "q{i}"\nstage = "s"\nsummary = "s"\nwhen_absent = "w"\n' for i in range(33))
        self.bad(rows, "32")

    def test_real_file_loads(self):
        q = devgen.load_quirks(os.path.join(REPO, "devices", "quirks.toml"))
        self.assertEqual([x["name"] for x in q][:2], ["pmc-dvfs-voter", "mcc-adt-carveouts"])


class Cross(unittest.TestCase):
    def test_duplicate_pair(self):
        a, b = parse(GOOD), parse(GOOD, board="x2")
        with self.assertRaises(devgen.DevgenError) as c:
            devgen.cross_check([a, b])
        self.assertIn("already claimed", str(c.exception))

    def test_shared_chip_must_agree(self):
        a = parse(GOOD)
        b = parse(GOOD.replace("[1, 2]", "[3]").replace("mask_stride = 4", "mask_stride = 5"), board="x2")
        with self.assertRaises(devgen.DevgenError) as c:
            devgen.cross_check([a, b])
        self.assertIn("SoC-level", str(c.exception))
        b = parse(GOOD.replace("[1, 2]", "[3]"), board="x2")
        devgen.cross_check([a, b])

    def test_empty(self):
        with self.assertRaises(devgen.DevgenError):
            devgen.cross_check([])


class Generate(unittest.TestCase):
    def test_deterministic_and_content(self):
        d = parse(GOOD)
        t = devgen.generate([d], QUIRKS)
        self.assertEqual(t, devgen.generate(copy.deepcopy([d]), QUIRKS))
        self.assertIn(".chip_ids = {0x1000U}", t)
        self.assertIn(".dram_end = 0x9000ULL", t)
        self.assertIn("DEVTABLE_HAVE_LAYOUT | DEVTABLE_HAVE_MASK_STRIDE | DEVTABLE_HAVE_PSC", t)
        self.assertIn('.quirks = {"a-b", "c"}', t)
        self.assertIn("devtable_entries_n = 1;", t)

    def test_known_quirk_sets_mask_bit(self):
        d = parse(GOOD.replace('"a-b", "c"', '"mcc-adt-carveouts"'))
        self.assertIn(".quirk_mask = 0x1U,", devgen.generate([d], QUIRKS))
        d = parse(GOOD)  # a-b is row 1, c is row 2
        self.assertIn(".quirk_mask = 0x6U,", devgen.generate([d], QUIRKS))
        self.assertIn(".quirk_mask = 0x0U,", devgen.generate([parse(GOOD.replace('"a-b", "c"', ""))], QUIRKS))

    def test_quirk_bits_follow_file_order(self):
        h = devgen.generate_header(QUIRKS)
        self.assertIn("#define QUIRK_MCC_ADT_CARVEOUTS (1u << 0)", h)
        self.assertIn("#define QUIRK_A_B (1u << 1)", h)
        self.assertIn("#define QUIRK_C (1u << 2)", h)

    def test_out_dir_writes_only_on_change(self):
        with tempfile.TemporaryDirectory() as tmp:
            os.makedirs(os.path.join(tmp, "dev", "t1"))
            with open(os.path.join(tmp, "dev", "t1", "x1.toml"), "w") as f:
                f.write(GOOD)
            with open(os.path.join(tmp, "dev", "quirks.toml"), "w") as f:
                f.write(QUIRKS_TOML)
            args = ["--devices", os.path.join(tmp, "dev"), "--out-dir", os.path.join(tmp, "o")]
            self.assertEqual(devgen.main(args), 0)
            h = os.path.join(tmp, "o", "quirk_ids.h")
            self.assertTrue(os.path.exists(os.path.join(tmp, "o", "devtable_data.c")))
            os.utime(h, (1, 1))
            self.assertEqual(devgen.main(args), 0)
            self.assertEqual(os.stat(h).st_mtime, 1)

    def test_cli_and_load(self):
        with tempfile.TemporaryDirectory() as tmp:
            os.makedirs(os.path.join(tmp, "dev", "t1"))
            with open(os.path.join(tmp, "dev", "t1", "x1.toml"), "w") as f:
                f.write(GOOD)
            with open(os.path.join(tmp, "dev", "quirks.toml"), "w") as f:
                f.write(QUIRKS_TOML)
            out = os.path.join(tmp, "o", "t.c")
            self.assertEqual(devgen.main(["--devices", os.path.join(tmp, "dev"), "--out", out]), 0)
            self.assertIn("devtable_entries", open(out).read())
            self.assertEqual(devgen.main(["--devices", os.path.join(tmp, "dev"), "--check"]), 0)
            with open(os.path.join(tmp, "dev", "t1", "bad.toml"), "w") as f:
                f.write("[device]\n")
            self.assertEqual(devgen.main(["--devices", os.path.join(tmp, "dev"), "--check"]), 1)

    def test_repo_descriptors_valid(self):
        q = devgen.load_quirks(os.path.join(REPO, "devices", "quirks.toml"))
        descs = devgen.load_descriptors(os.path.join(REPO, "devices"), [x["name"] for x in q])
        m5 = [d for d in descs if d["board"] == "j716s"][0]
        self.assertEqual(m5["tier"], "supported")
        self.assertEqual(m5["chip_ids"], [0x6050])
        self.assertEqual(m5["quirks"], ["pmc-dvfs-voter", "mcc-adt-carveouts"])
        t51 = [d for d in descs if d["soc"] == "t6051"][0]
        self.assertEqual(t51["tier"], "experimental")
        self.assertEqual(t51["chip_ids"], [0x6051])
        self.assertEqual(t51["quirks"], [])


if __name__ == "__main__":
    unittest.main()
