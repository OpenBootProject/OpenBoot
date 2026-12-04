# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import os
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(HERE)), "tools", "obinstall", "src"))
import gatelines as G  # noqa: E402

LOG = """nvme: build WRITE-CAPABLE profile=release lab-hold=1
sb: keyset pk=aa kek=bb db=cc
obslot: id=a1b2c3d4 vgid=ok mode=1 src=measured
window=0x10-0x20
mtfw: load ok src=slot
wlan: fw ok src=esp pin=slot
"""
A = dict(install_id8="a1b2c3d4", mode="1", window_line="window=0x10-0x20", keyset_line="sb: keyset pk=aa kek=bb db=cc")


class T(unittest.TestCase):
    def names(self, text, gate="g4b", **kw):
        a = dict(A, **kw)
        return {n: ok for n, ok, _ in G.check(text, gate, **a)}

    def test_g4b_pass(self):
        self.assertTrue(all(self.names(LOG).values()))

    def test_each_line_fails_alone(self):
        for old, name in (("lab-hold=1", "profile"), ("pk=aa", "keyset"), ("id=a1b2c3d4", "obslot"), ("0x20", "window"),
                          ("mtfw: load ok", "mtfw"), ("pin=slot", "wlan")):
            r = self.names(LOG.replace(old, "XX", 1))
            self.assertFalse(r[name], name)
            self.assertEqual([k for k, v in r.items() if not v], [name], name)

    def test_only_the_last_boot_counts(self):
        two = LOG + "obslot: id=a1b2c3d4 vgid=ok mode=1 src=measured\n"
        self.assertFalse(self.names(two)["mtfw"])

    def test_g4c1_has_no_profile_or_keyset(self):
        r = self.names(LOG, "g4c1")
        self.assertEqual(set(r), {"obslot", "window", "mtfw", "wlan"})

    def test_rollback_gate(self):
        emb = LOG.replace("src=slot", "src=embedded").replace("wlan: fw ok src=esp pin=slot\n", "")
        r = self.names(emb, "rollback")
        self.assertEqual(set(r), {"obslot", "window", "mtfw"})
        self.assertTrue(all(r.values()))
        self.assertTrue(all(self.names(LOG.replace("wlan: fw ok src=esp pin=slot\n", ""), "rollback").values()))
        self.assertFalse(self.names(emb.replace("src=embedded", "src=bogus"), "rollback")["mtfw"])
        self.assertFalse(self.names(emb.replace("id=a1b2c3d4", "id=b10e24d8"), "rollback")["obslot"])
        self.assertFalse(self.names(emb.replace("0x20", "0x21"), "rollback")["window"])

    def test_g4b_needs_keyset_and_unknown_gate(self):
        with self.assertRaises(ValueError):
            G.expected("g4b", "a", "1", "w")
        with self.assertRaises(ValueError):
            G.expected("g9", "a", "1", "w")

    def test_cli(self):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "log.txt")
            with open(p, "w") as f:
                f.write(LOG)
            out = []
            base = ["--gate", "g4b", "--log", p, "--install-id8", "a1b2c3d4", "--mode", "1", "--window-line", "window=0x10-0x20",
                    "--keyset-line", "sb: keyset pk=aa kek=bb db=cc"]
            self.assertEqual(G.main(base, out.append), 0)
            self.assertEqual(G.main(base[:-1] + ["sb: keyset pk=zz"], out.append), 1)
            self.assertEqual(G.main(["--gate", "g4b", "--log", p + "x"] + base[4:], out.append), 2)


if __name__ == "__main__":
    unittest.main()
