# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""verify: every check fails alone, mode-1 installs have no log checks, read-only, exit codes."""
import copy
import json
import os
import sys
import tempfile
import unittest
from types import SimpleNamespace

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(HERE)), "tools", "obinstall", "src"))
import verify  # noqa: E402

G = "FD403708-AA82-4678-8ABD-058176114E5A"
VG = "11111111-2222-3333-4444-555555555555"
MD5 = "0123456789abcdef0123456789abcdef"
SEAL = {"install_id8": "a1b2c3d4", "vgid": VG, "object_md5": MD5, "mode": 2,
        "window_line": "window=0x1000-0x2000", "keyset_line": "sb: keyset pk=aa kek=bb db=cc",
        "nvram": {"ob-default": "openboot", "ob-autoboot": "1"}}
LOG = """boot 1
obslot: id=ffffffff vgid=ok mode=2 src=measured
boot 2
obslot: id=a1b2c3d4 vgid=ok mode=2 src=measured
window=0x1000-0x2000
mtfw: load ok src=slot
wlan: fw ok src=esp pin=slot
sb: keyset pk=aa kek=bb db=cc
"""


class Fake:
    def __init__(self, coih=True, nvram=None):
        self.calls = []
        self.coih = coih
        self.nvram = nvram if nvram is not None else dict(SEAL["nvram"])

    def __call__(self, argv, capture_output=False, **kw):
        self.calls.append(list(argv))
        if argv[:2] == ["bputil", "-d"]:
            return SimpleNamespace(returncode=0, stdout=(b"Paired\ncoih: 0123456789ABCDEF\n" if self.coih else b"Paired\n"), stderr=b"")
        if argv[0] == "nvram" and len(argv) == 2:
            v = self.nvram.get(argv[1][len(G) + 1:]) if argv[1].startswith(G + ":") else None  # bare names are Apple's GUID
            return SimpleNamespace(returncode=0 if v is not None else 1, stdout=(argv[1] + "\t" + v + "\n").encode() if v is not None else b"", stderr=b"")
        raise AssertionError("verify must only read: %r" % argv)


class T(unittest.TestCase):
    def go(self, seal=SEAL, log=LOG, md5=MD5, apple=(True, False), run=None):
        self.out = []
        run = run or Fake()
        self.run = run
        return verify.run_verify(seal, run, lambda: log, lambda v, w: md5, lambda: apple, self.out.append)

    def status(self, checks):
        return {c.name: c.status for c in checks}

    def test_all_pass(self):
        rc, ch = self.go()
        self.assertEqual(rc, 0, self.out)
        self.assertEqual(set(self.status(ch).values()), {"pass"})
        self.assertIn("verify: PASS", self.out[-1])

    def test_verify_each_check_fails_alone(self):
        cases = {
            "coih": dict(run=Fake(coih=False)),
            "installed-object": dict(md5="f" * 32),
            "nvram-defaults": dict(run=Fake(nvram={"ob-default": "macos", "ob-autoboot": "1"})),
            "log-obslot": dict(log=LOG.replace("id=a1b2c3d4", "id=00000000")),
            "log-window": dict(log=LOG.replace("0x2000", "0x3000")),
            "log-mtfw": dict(log=LOG.replace("mtfw: load ok src=slot", "mtfw: load refused")),
            "log-wlan": dict(log=LOG.replace("pin=slot", "no-pin")),
            "log-keyset": dict(log=LOG.replace("pk=aa", "pk=zz")),
            "apple-set": dict(apple=(False, False)),
        }
        for name, kw in cases.items():
            rc, ch = self.go(**kw)
            st = self.status(ch)
            self.assertEqual(rc, 1, name)
            self.assertEqual(st[name], "fail", name)
            others = {k: v for k, v in st.items() if k != name and k != "installed-object" or (k == "installed-object" and name == "coih")}
            self.assertEqual([k for k, v in st.items() if v == "fail" and k != name and not (name == "coih" and k == "installed-object")], [], name)

    def test_apple_set_differs_but_accepted(self):
        rc, ch = self.go(apple=(False, True))
        self.assertEqual(rc, 0)

    def test_checks_the_last_boot_only(self):
        rc, ch = self.go(log=LOG + "boot 3\nobslot: id=a1b2c3d4 vgid=ok mode=2 src=measured\n")
        self.assertEqual(self.status(ch)["log-window"], "fail")

    def test_verify_mode1_no_log(self):
        s = dict(SEAL, mode=1)
        rc, ch = self.go(seal=s, log="")
        self.assertEqual(rc, 0)
        st = self.status(ch)
        for n in ("log-obslot", "log-window", "log-mtfw", "log-wlan", "log-keyset"):
            self.assertEqual(st[n], "na")
        self.assertTrue(any("no log" in l for l in self.out))

    def test_nvram_skipped_for_other_install(self):
        s = dict(SEAL, nvram_skipped=True)
        rc, ch = self.go(seal=s, run=Fake(nvram={}))
        self.assertEqual(self.status(ch)["nvram-defaults"], "na")
        self.assertEqual(rc, 0)

    def test_main_reads_the_seal_and_refuses_a_bad_one(self):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "seal.json")
            out = []
            self.assertEqual(verify.main(["--seal", p], Fake(), out.append), 2)
            json.dump({"vgid": VG}, open(p, "w"))
            self.assertEqual(verify.main(["--seal", p], Fake(), out.append), 2)
            json.dump(SEAL, open(p, "w"))
            self.assertEqual(verify.main(["--seal", p], Fake(), out.append, read_log=lambda: LOG, apple_state=lambda: (True, False),
                                         read_installed=lambda v, w: MD5), 0)


if __name__ == "__main__":
    unittest.main()
