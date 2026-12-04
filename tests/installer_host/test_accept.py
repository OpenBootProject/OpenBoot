# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""obinstall accept-apple: value form (vectors of the C apple_accept_value test), refusals, typed words, read-back.
Synthetic geometry only; nvram is a fake, nothing real is written."""
import os
import sys
import unittest
from types import SimpleNamespace

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from fakes import gptfake as F  # noqa: E402
import accept as A  # noqa: E402
import gptread  # noqa: E402

G = F.G
IID = bytes(range(0x10, 0x20))
SHA = bytes(range(0x80, 0xA0))


def slot():
    return dict(F.legacy_slot(), install_id=IID)


def resized(delta=0x1000):
    """macOS resized the Recovery partition: the Apple set differs, nothing else."""
    g = F.gpt()
    ents = list(g.entries)
    for i, e in enumerate(ents):
        if e.unique == G.uid(12):
            raw = bytearray(e.raw)
            raw[40:48] = (e.last - delta).to_bytes(8, "little")
            ents[i] = gptread.Entry(e.index, bytes(raw))
    return gptread.with_entries(g, ents)


class FakeNv:
    def __init__(self, value=None, readback=None, fail_write=False, read_fail=False):
        self.value, self.readback, self.fail_write, self.read_fail = value, readback, fail_write, read_fail
        self.log = []

    def __call__(self, argv, capture_output=False, **kw):
        self.log.append(tuple(argv))
        if argv[0] == "nvram" and argv[1] == "-p":
            # macOS 27.3 (measured, 4096-byte Mac17,8): a variable of a non-Apple GUID is never listed by -p
            return SimpleNamespace(returncode=0, stdout=b"other\tx\n", stderr=b"")
        if argv[0] == "nvram" and len(argv) == 2 and "=" not in argv[1] and argv[1] != "-d":
            if self.read_fail:
                return SimpleNamespace(returncode=2, stdout=b"", stderr=b"nvram: some other error")
            if argv[1] != "%s:ob-apple-accept" % A.NV_GUID or self.value is None:
                return SimpleNamespace(returncode=1, stdout=b"",
                                       stderr=b"nvram: Error getting variable - '%s': (iokit/common) data was not found" % argv[1].encode())
            return SimpleNamespace(returncode=0, stdout=("%s\t%s\n" % (argv[1], self.value)).encode(), stderr=b"")
        if argv[0] == "nvram":
            if self.fail_write:
                return SimpleNamespace(returncode=1, stdout=b"")
            v = argv[1].split("=", 1)[1]
            self.value = self.readback if self.readback is not None else v
            return SimpleNamespace(returncode=0, stdout=b"")
        raise AssertionError("unexpected command %r" % (argv,))

    def writes(self):
        return [a for a in self.log if a[0] == "nvram" and "=" in a[1]]


def drive(run, gpt, answers, s=None):
    out, asked = [], []
    it = iter(answers)
    rc = A.run_accept(run, lambda p: (asked.append(p), next(it))[1], out.append, s or slot(), gpt)
    return rc, out, asked


class Value(unittest.TestCase):
    def test_value_equals_c_vectors(self):
        v = A.accept_value(IID, SHA)
        self.assertEqual(len(v), 108)
        self.assertEqual(v, v.upper())
        self.assertEqual(v, "4F4241434331" "101112131415161718191A1B1C1D1E1F"
                         "808182838485868788898A8B8C8D8E8F909192939495969798999A9B9C9D9E9F")
        self.assertEqual(bytes.fromhex(v)[:6], b"OBACC1")
        self.assertEqual(A.parse_value(v), (IID, SHA))

    def test_parse_rejects_malformed(self):
        v = A.accept_value(IID, SHA)
        for bad in (v[:-2], v + "00", v.lower(), "4F424143435831" + v[14:], None, ""):
            self.assertIsNone(A.parse_value(bad))


class Accept(unittest.TestCase):
    def test_refuses_on_geometry_rule(self):
        g = resized()
        ents = list(g.entries) + [gptread.Entry(20, G.entry(G.T_BASIC, G.uid(77), 29_000_000, 31_000_000))]
        nv = FakeNv()
        rc, out, asked = drive(nv, gptread.with_entries(g, ents), [])
        self.assertEqual(rc, 2)
        self.assertIn("straddle", "\n".join(out))
        self.assertEqual(asked, [])
        self.assertEqual(nv.writes(), [])

    def test_nothing_to_accept_when_set_equal(self):
        nv = FakeNv()
        rc, out, asked = drive(nv, F.gpt(), [])
        self.assertEqual(rc, 2)
        self.assertEqual(nv.writes(), [])

    def test_needs_typed(self):
        nv = FakeNv()
        for ans in ("", "yes", "ACCEPT", "replace-accept"):
            rc, out, asked = drive(nv, resized(), [ans])
            self.assertEqual(rc, 1)
        self.assertEqual(nv.writes(), [])

    def test_readback_and_exact_value_and_diff_printed(self):
        nv = FakeNv()
        rc, out, asked = drive(nv, resized(), ["accept"])
        self.assertEqual(rc, 0)
        self.assertEqual(len(nv.writes()), 1)
        w = nv.writes()[0]
        self.assertEqual(w[0:1], ("nvram",))
        name, val = w[1].split("=")
        self.assertEqual(name, A.NV_GUID + ":ob-apple-accept")
        iid, sha = A.parse_value(val)
        self.assertEqual(iid, IID)
        self.assertEqual(sha, A.evaluate(slot(), resized())[0])
        self.assertTrue(any(l.strip().startswith("CHANGED") and "last" in l for l in out))

    def test_readback_mismatch_fails(self):
        nv = FakeNv(readback="00" * 54)
        rc, out, _ = drive(nv, resized(), ["accept"])
        self.assertEqual(rc, 5)
        nv = FakeNv(fail_write=True)
        rc, out, _ = drive(nv, resized(), ["accept"])
        self.assertEqual(rc, 4)

    def test_read_is_by_name_not_by_listing(self):
        # macOS 27.3 never lists a non-Apple-GUID variable in `nvram -p`; the read-back must ask for the name
        nv = FakeNv()
        rc, out, _ = drive(nv, resized(), ["accept"])
        self.assertEqual(rc, 0)
        self.assertIn(("nvram", "%s:ob-apple-accept" % A.NV_GUID), nv.log)
        self.assertNotIn(("nvram", "-p"), nv.log)
        self.assertEqual(A.nv_get(nv), nv.value)

    def test_absent_is_none_other_failure_refuses(self):
        self.assertIsNone(A.nv_get(FakeNv()))
        with self.assertRaises(A.Refused):
            A.nv_get(FakeNv(read_fail=True))

    def test_accept_value_per_install(self):
        other = A.accept_value(b"\x99" * 16, SHA)
        nv = FakeNv(value=other)
        rc, out, asked = drive(nv, resized(), ["accept"])
        self.assertEqual(rc, 1)  # plain accept is not enough
        self.assertEqual(nv.writes(), [])
        self.assertIn("replace-accept", asked[0])
        rc, out, asked = drive(nv, resized(), ["replace-accept"])
        self.assertEqual(rc, 0)
        self.assertEqual(A.parse_value(nv.value)[0], IID)

    def test_same_install_old_sha_needs_only_accept(self):
        nv = FakeNv(value=A.accept_value(IID, SHA))
        rc, out, asked = drive(nv, resized(), ["accept"])
        self.assertEqual(rc, 0)
        self.assertIn('"accept"', asked[0])

    def test_unreadable_existing_value_needs_replace(self):
        nv = FakeNv(value="garbage")
        rc, _, asked = drive(nv, resized(), ["accept"])
        self.assertEqual(rc, 1)
        self.assertIn("replace-accept", asked[0])

    def test_already_accepted_writes_nothing(self):
        nv = FakeNv(value=A.accept_value(IID, A.evaluate(slot(), resized())[0]))
        rc, out, asked = drive(nv, resized(), [])
        self.assertEqual(rc, 0)
        self.assertEqual(nv.writes(), [])

    def test_diff_added_removed_order_by_guid(self):
        g = resized()
        ents = [e for e in g.entries if e.unique != G.uid(10)]  # iSC removed
        ents.append(gptread.Entry(21, G.entry(G.T_APFS, G.uid(88), 40_800_000, 40_880_000)))
        lines = A.diff_lines(slot(), gptread.with_entries(g, ents))
        self.assertTrue(any(l.startswith("REMOVED") for l in lines))
        self.assertTrue(any(l.startswith("ADDED") for l in lines))
        ents = [gptread.Entry(i, e.raw) for i, e in enumerate(reversed(g.entries))]
        lines = A.diff_lines(slot(), gptread.with_entries(g, ents))
        self.assertTrue(any(l.startswith("ORDER") for l in lines))

    def test_main_refuses_wrong_vgid(self):
        out = []
        rc = A.main(["--vgid", "11111111-0000-0000-0000-000000000009", "--object", "x"], run=FakeNv(),
                    ask=lambda p: "accept", out=out.append, slot_reader=lambda p: slot(), gpt_reader=lambda r, d: resized())
        self.assertEqual(rc, 2)


if __name__ == "__main__":
    unittest.main()
