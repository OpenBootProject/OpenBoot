# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""obinstall verify wired to real readers: OBLLLOG raw reader (newest block), apple_state from a table + the accept read by name.
Fake disk image and fake runner only; nothing real is read or written."""
import json
import os
import plistlib
import sys
import tempfile
import unittest
from types import SimpleNamespace

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(HERE)), "tools", "obinstall", "src"))

from fakes import gptfake as F  # noqa: E402
import accept as A  # noqa: E402
import devmap  # noqa: E402
import gptread  # noqa: E402
import oblog  # noqa: E402
import verify  # noqa: E402

G = F.G
LOG_GUID = devmap.guid_text(G.uid(900))
IID = bytes(range(0x10, 0x20))
IID8 = IID.hex()[:8]
LOGTXT = ("boot 1\nobslot: id=ffffffff vgid=ok mode=2 src=measured\nwindow=old\n"
          "boot 2\nobslot: id=%s vgid=ok mode=2 src=measured\nwindow=0x1000-0x2000\nmtfw: load ok src=slot\n"
          "wlan: fw ok src=esp pin=slot\nsb: keyset pk=aa kek=bb db=cc\n" % IID8)
SEAL = {"install_id8": IID8, "vgid": "11111111-2222-3333-4444-555555555555", "object_md5": "0" * 32, "mode": 2,
        "window_line": "window=0x1000-0x2000", "keyset_line": "sb: keyset pk=aa kek=bb db=cc", "nvram_skipped": True}


def slot():
    return dict(F.legacy_slot(), install_id=IID)


def resized(delta=0x1000):
    g = F.gpt()
    ents = list(g.entries)
    for i, e in enumerate(ents):
        if e.unique == G.uid(12):
            raw = bytearray(e.raw)
            raw[40:48] = (e.last - delta).to_bytes(8, "little")
            ents[i] = gptread.Entry(e.index, bytes(raw))
    return gptread.with_entries(g, ents)


class FakeRun:
    """diskutil info for the log GUID, dd of the log partition; anything that writes is an error."""

    def __init__(self, image=b"", known=True, dd_rc=0, nv=None, whole="disk0"):
        self.image, self.known, self.dd_rc, self.nv, self.whole = image, known, dd_rc, nv, whole
        self.calls = []

    def __call__(self, argv, capture_output=False, **kw):
        self.calls.append(list(argv))
        if argv[:3] == ["diskutil", "info", "-plist"] and argv[3] == LOG_GUID and self.known:
            return SimpleNamespace(returncode=0, stdout=plistlib.dumps({"DiskUUID": LOG_GUID, "DeviceIdentifier": "disk0s7",
                                                                        "ParentWholeDisk": self.whole}), stderr=b"")
        if argv[:2] == ["diskutil", "info"]:
            return SimpleNamespace(returncode=1, stdout=b"", stderr=b"")
        if argv[0] == "dd":
            if argv[1] != "if=/dev/rdisk0s7":
                raise AssertionError(argv)
            return SimpleNamespace(returncode=self.dd_rc, stdout=self.image, stderr=b"")
        if argv[0] == "nvram" and len(argv) == 2:
            if self.nv is None:
                return SimpleNamespace(returncode=1, stdout=b"", stderr=b"nvram: Error getting variable - data was not found")
            return SimpleNamespace(returncode=0, stdout=("%s\t%s\n" % (argv[1], self.nv)).encode(), stderr=b"")
        raise AssertionError("verify must only read: %r" % argv)


class Oblog(unittest.TestCase):
    def test_newest_block_is_the_last_obslot_block(self):
        img = LOGTXT.encode() + b"\0" * 4096
        t = oblog.read_newest_block(LOG_GUID, FakeRun(img))
        self.assertTrue(t.startswith("obslot: id=%s" % IID8))
        self.assertNotIn("ffffffff", t)
        self.assertIn("window=0x1000-0x2000", t)

    def test_guid_as_raw_gpt_bytes(self):
        t = oblog.read_newest_block(G.uid(900), FakeRun(LOGTXT.encode()))
        self.assertTrue(t.startswith("obslot:"))

    def test_obslot_inside_a_line_is_not_a_block_start(self):
        t = oblog.newest_block("obslot: id=a1 x\nnote obslot: id=b2\n")
        self.assertTrue(t.startswith("obslot: id=a1"))

    def test_sideload_shadow_line_does_not_move_the_block_start(self):
        t = oblog.newest_block("obslot: id=a1 vgid=ok mode=2 src=measured\nobslot: sideload-shadow x\nwindow=w\n")
        self.assertTrue(t.startswith("obslot: id=a1"))
        self.assertIn("window=w", t)

    def test_header_bounds_the_data(self):
        import struct
        hdr = struct.pack("<QQQQII", 0x4f424c4c4449534b, 4096, len(LOGTXT), 1, 0, 0).ljust(0x40, b"\0")
        stale = b"obslot: id=deadbeef vgid=ok mode=2 src=measured\n"
        img = hdr + LOGTXT.encode() + stale
        t = oblog.read_newest_block(LOG_GUID, FakeRun(img))
        self.assertTrue(t.startswith("obslot: id=%s" % IID8))
        self.assertNotIn("deadbeef", t)

    def test_no_block(self):
        self.assertEqual(oblog.read_newest_block(LOG_GUID, FakeRun(b"\0" * 8192 + b"boot 1\n")), "")

    def test_unknown_partition_refuses(self):
        with self.assertRaises(oblog.OblogError):
            oblog.read_newest_block(LOG_GUID, FakeRun(known=False))

    def test_other_disk_refuses(self):
        with self.assertRaises(oblog.OblogError):
            oblog.read_newest_block(LOG_GUID, FakeRun(whole="disk9"))

    def test_dd_failure_refuses(self):
        with self.assertRaises(oblog.OblogError):
            oblog.read_newest_block(LOG_GUID, FakeRun(dd_rc=1))

    def test_read_only_and_bounded(self):
        r = FakeRun(LOGTXT.encode())
        oblog.read_newest_block(LOG_GUID, r)
        dd = [c for c in r.calls if c[0] == "dd"]
        self.assertEqual(len(dd), 1)
        self.assertFalse([c for c in dd[0] if c.startswith("of=")])
        self.assertIn("count=%d" % oblog.CAP_BLOCKS, dd[0])


class Wired(unittest.TestCase):
    def status(self, ch):
        return {c.name: c.status for c in ch}

    def setUp(self):
        self._orig = A._find_slot
        A._find_slot = lambda r, v, rd: slot()

    def tearDown(self):
        A._find_slot = self._orig

    def run_verify(self, run, gpt, seal=SEAL, md5="0" * 32):
        rl, ap = verify.default_readers(run, seal["vgid"], lambda p: None, lambda r, d="disk0": gpt)
        self.out = []
        return verify.run_verify(seal, _Bput(run), rl, lambda v, w: md5, ap, self.out.append)

    def test_all_pass_equal_set(self):
        rc, ch = self.run_verify(FakeRun(LOGTXT.encode()), F.gpt())
        self.assertEqual(rc, 0, self.out)
        st = self.status(ch)
        for n in ("log-obslot", "log-window", "log-mtfw", "log-keyset", "apple-set"):
            self.assertEqual(st[n], "pass", n)

    def test_wrong_id_or_window_fails(self):
        for bad in (LOGTXT.replace("id=%s" % IID8, "id=00000000"), LOGTXT.replace("0x2000", "0x3000")):
            rc, ch = self.run_verify(FakeRun(bad.encode()), F.gpt())
            self.assertEqual(rc, 1)
        st = self.status(ch)
        self.assertEqual(st["log-window"], "fail")

    def test_older_boot_does_not_count(self):
        txt = LOGTXT + "boot 3\nobslot: id=%s vgid=ok mode=2 src=measured\n" % IID8
        rc, ch = self.run_verify(FakeRun(txt.encode()), F.gpt())
        self.assertEqual(self.status(ch)["log-window"], "fail")

    def test_unreadable_log_is_a_failed_check_not_a_crash(self):
        rc, ch = self.run_verify(FakeRun(known=False), F.gpt())
        st = self.status(ch)
        self.assertEqual(rc, 1)
        self.assertEqual(st["log-obslot"], "fail")
        self.assertTrue(any("log unreadable" in l for l in self.out))

    def test_mode1_never_reads_the_log(self):
        r = FakeRun(known=False)
        rc, ch = self.run_verify(r, F.gpt(), seal=dict(SEAL, mode=1))
        self.assertEqual(self.status(ch)["log-obslot"], "na")
        self.assertFalse([c for c in r.calls if c[0] == "dd"])

    def test_apple_set_differs_no_accept_fails(self):
        rc, ch = self.run_verify(FakeRun(LOGTXT.encode()), resized())
        self.assertEqual(self.status(ch)["apple-set"], "fail")

    def test_apple_set_differs_with_matching_accept_passes(self):
        sha, _ = A.evaluate(slot(), resized())
        val = A.accept_value(IID, sha)
        rc, ch = self.run_verify(FakeRun(LOGTXT.encode(), nv=val), resized())
        self.assertEqual(self.status(ch)["apple-set"], "pass")
        self.assertIn("accept", " ".join(self.out))

    def test_accept_for_another_set_or_install_fails(self):
        sha, _ = A.evaluate(slot(), resized())
        for val in (A.accept_value(IID, bytes(32)), A.accept_value(bytes(16), sha)):
            rc, ch = self.run_verify(FakeRun(LOGTXT.encode(), nv=val), resized())
            self.assertEqual(self.status(ch)["apple-set"], "fail")

    def test_geometry_rule_failure_is_not_acceptable(self):
        g = resized()
        ents = list(g.entries) + [gptread.Entry(20, G.entry(G.T_BASIC, G.uid(77), 29_000_000, 31_000_000))]
        sha, _ = A.evaluate(slot(), resized())
        rc, ch = self.run_verify(FakeRun(LOGTXT.encode(), nv=A.accept_value(IID, sha)), gptread.with_entries(g, ents))
        self.assertEqual(self.status(ch)["apple-set"], "fail")

    def test_main_uses_the_real_readers_by_default(self):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "seal.json")
            with open(p, "w") as fh:
                json.dump(SEAL, fh)
            out = []
            orig = verify.default_readers
            seen = []
            verify.default_readers = lambda run, vgid: (seen.append(vgid), (lambda: LOGTXT, lambda: (True, False)))[1]
            try:
                rc = verify.main(["--seal", p], _Bput(FakeRun()), out.append, read_installed=lambda v, w: "0" * 32)
            finally:
                verify.default_readers = orig
            self.assertEqual(rc, 0, out)
            self.assertEqual(seen, [SEAL["vgid"]])


class _Bput:
    """Adds the bputil answer of a seal's group to a FakeRun."""

    def __init__(self, inner):
        self.inner = inner

    def __call__(self, argv, capture_output=False, **kw):
        if argv[:2] == ["bputil", "-d"]:
            return SimpleNamespace(returncode=0, stdout=b"Paired\ncoih: 0123456789ABCDEF\n", stderr=b"")
        return self.inner(argv, capture_output=capture_output, **kw)

    def __getattr__(self, k):
        return getattr(self.inner, k)


if __name__ == "__main__":
    unittest.main()
