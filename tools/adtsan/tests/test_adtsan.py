# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import io
import os
import sys
import unittest
from contextlib import redirect_stdout

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))

import adtlib  # noqa: E402
import adtsan  # noqa: E402
import mkvariant  # noqa: E402

FIX = os.path.join(HERE, "..", "..", "..", "tests", "dbg_host", "fixtures", "t6050_adt_min.bin")

# the names the inventory lists as must-blank
MUST_BLANK = ["serial-number", "mlb-serial-number", "unique-chip-id", "unique-device-id", "die-id", "ECID",
              "dram-ecid-ch00", "dram-ecid-ch12", "mac-address-wifi0", "mac-address-bluetooth0", "gid-aes-key",
              "uid-aes-key", "boot-nonce", "random-seed", "nvram-raw", "boot-uuid", "apfs-preboot-uuid",
              "system-volume-auth-blob"]


def load():
    with open(FIX, "rb") as f:
        return f.read()


def tree_with_secrets():
    root = adtlib.parse(load())
    chosen = root.find("/chosen")
    for i, n in enumerate(MUST_BLANK):
        chosen.props.append(adtlib.Prop(n, bytes([0xA0 + i, 0x11 + i, 0x37, 0x5C + i, 0x42, 0x99, 0x03 + i, 0xEE]) * 2))
    chosen.props.append(adtlib.Prop("frobnicate-key", b"\x13\x57\x9b\xdf" * 5))
    return root


def paths(root):
    return [p for p, _ in root.walk()]


class T(unittest.TestCase):
    def test_roundtrip_is_byte_identical(self):
        b = load()
        self.assertEqual(adtlib.emit(adtlib.parse(b)), b)

    def test_san_drops_unknown_property(self):
        out, man = adtsan.sanitize(tree_with_secrets(), adtsan.DEFAULT_ALLOW)
        self.assertIsNone(out.find("/chosen").get("frobnicate-key"))
        self.assertIn(("/chosen", "frobnicate-key", 20), man)

    def test_san_must_blank_set(self):
        out, _ = adtsan.sanitize(tree_with_secrets(), adtsan.DEFAULT_ALLOW)
        names = {p.name for _, n in out.walk() for p in n.props}
        for n in MUST_BLANK:
            self.assertNotIn(n, names)

    def test_san_keeps_all_nodes(self):
        src = tree_with_secrets()
        out, _ = adtsan.sanitize(src, adtsan.DEFAULT_ALLOW)
        self.assertEqual(paths(out), paths(src))

    def test_san_keeps_allowlisted_values(self):
        src = adtlib.parse(load())
        out, _ = adtsan.sanitize(src, adtsan.DEFAULT_ALLOW)
        for path, name in [("/chosen", "chip-id"), ("/chosen", "board-id"), ("/chosen", "dram-base"),
                           ("/arm-io/aic", "reg"), ("/arm-io", "ranges")]:
            self.assertEqual(out.find(path).get(name), src.find(path).get(name), (path, name))
        self.assertEqual(out.find("/chosen").name, "chosen")

    def test_san_scoped_carveout_names(self):
        root = tree_with_secrets()
        cm = root.find("/chosen/carveout-memory-map")
        cm.props.append(adtlib.Prop("region-id-9", b"\x01" * 8))
        cm.props.append(adtlib.Prop("secret-region", b"\x02" * 8))
        root.find("/chosen").props.append(adtlib.Prop("region-id-9", b"\x03" * 8))
        out, _ = adtsan.sanitize(root, adtsan.DEFAULT_ALLOW)
        self.assertIsNotNone(out.find("/chosen/carveout-memory-map").get("region-id-9"))
        self.assertIsNone(out.find("/chosen/carveout-memory-map").get("secret-region"))
        self.assertIsNone(out.find("/chosen").get("region-id-9"))

    def test_san_idempotent(self):
        once, _ = adtsan.sanitize(tree_with_secrets(), adtsan.DEFAULT_ALLOW)
        twice, man2 = adtsan.sanitize(once, adtsan.DEFAULT_ALLOW)
        self.assertEqual(adtlib.emit(once), adtlib.emit(twice))
        self.assertEqual(man2, [])

    def test_san_check_rejects_non_allowlisted_value(self):
        bad = adtlib.emit(tree_with_secrets())
        self.assertTrue(adtsan.check(adtlib.parse(bad), adtsan.DEFAULT_ALLOW))
        good, _ = adtsan.sanitize(tree_with_secrets(), adtsan.DEFAULT_ALLOW)
        self.assertEqual(adtsan.check(good, adtsan.DEFAULT_ALLOW), [])
        self.assertEqual(adtsan.check(adtlib.parse(load()), adtsan.DEFAULT_ALLOW), [])

    def test_san_verify_no_blanked_value_in_output(self):
        src = tree_with_secrets()
        out, _ = adtsan.sanitize(src, adtsan.DEFAULT_ALLOW)
        self.assertEqual(adtsan.verify(src, adtlib.emit(out), adtsan.DEFAULT_ALLOW), [])
        # the same 16-byte secret copied into a kept property must be found
        leak = bytes(range(0x50, 0x60))
        src.find("/chosen").props.append(adtlib.Prop("boot-nonce-extra", leak))
        out2, _ = adtsan.sanitize(src, adtsan.DEFAULT_ALLOW)
        out2.find("/arm-io").props.append(adtlib.Prop("compatible", leak + b"\0"))
        hits = adtsan.verify(src, adtlib.emit(out2), adtsan.DEFAULT_ALLOW)
        self.assertTrue(any(h[1] == "boot-nonce-extra" for h in hits), hits)

    def test_verify_benign_names_are_skipped_but_never_identifier_names(self):
        src = tree_with_secrets()
        out, _ = adtsan.sanitize(src, adtsan.DEFAULT_ALLOW)
        out.find("/arm-io").props = [p for p in out.find("/arm-io").props if p.name != "compatible"]
        out.find("/arm-io").props.append(adtlib.Prop("compatible", b"\x13\x57\x9b\xdf" * 5))
        b = adtlib.emit(out)
        self.assertTrue(adtsan.verify(src, b, adtsan.DEFAULT_ALLOW))
        self.assertEqual(adtsan.verify(src, b, adtsan.DEFAULT_ALLOW, ["frobnicate-*"]), [])
        benign = os.path.join(HERE, "..", "..", "..", "tests", "dbg_host", "fixtures", "t6050_adt_analysis.benign.txt")
        if os.path.exists(benign):
            import fnmatch
            globs = adtsan.load_benign(benign)
            for n in MUST_BLANK:
                self.assertFalse(any(fnmatch.fnmatchcase(n, g) for g in globs), n)

    def test_audit_prints_all_kept_values(self):
        root = adtlib.parse(load())
        val = bytes(range(64))
        root.find("/arm-io").props.append(adtlib.Prop("reg", val))
        root.find("/arm-io").props = [p for p in root.find("/arm-io").props if p.name != "ranges"]
        buf = io.StringIO()
        with redirect_stdout(buf):
            adtsan.audit(root, adtsan.DEFAULT_ALLOW)
        self.assertIn(val.hex(), buf.getvalue())
        self.assertIn("/arm-io\treg\t64\t", buf.getvalue())

    def test_variant_remove_node(self):
        root = adtlib.parse(load())
        out = mkvariant.remove(root, "/arm-io/aic")
        self.assertIsNone(out.find("/arm-io/aic"))
        self.assertIsNotNone(root.find("/arm-io/aic"))
        with self.assertRaises(KeyError):
            mkvariant.remove(root, "/arm-io/nope")

    def test_variant_set_compatible_keeps_size_valid(self):
        root = adtlib.parse(load())
        out = mkvariant.set_compatible(root, "/arm-io/aic", "aic,9,x")
        b = adtlib.emit(out)
        again = adtlib.parse(b)
        self.assertEqual(again.find("/arm-io/aic").get("compatible"), b"aic,9,x\0")
        self.assertEqual(len(b) % 4, 0)
        self.assertEqual(paths(again), paths(root))

    def test_variant_set_ids_and_drop_prop(self):
        root = adtlib.parse(load())
        out = mkvariant.set_ids(root, 0x8103, 0x20)
        self.assertEqual(out.find("/chosen").get("chip-id"), (0x8103).to_bytes(4, "little"))
        self.assertEqual(out.find("/chosen").get("board-id"), (0x20).to_bytes(4, "little"))
        out = mkvariant.drop_prop(out, "/arm-io/aic", "reg")
        self.assertIsNone(out.find("/arm-io/aic").get("reg"))


if __name__ == "__main__":
    unittest.main()
