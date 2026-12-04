# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""bootvol / sysinfo.parse_running_group: shapes measured read-only on macOS 27.3 (Mac17,8), identifiers synthetic."""
import os
import sys
import unittest
from types import SimpleNamespace

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(HERE)), "tools", "obinstall", "src"))
import bootvol  # noqa: E402
import sysinfo  # noqa: E402

GPT_GUID = "0A1B2C3D-4E5F-6071-8293-A4B5C6D7E8F9"   # DiskUUID of the container slice, text order
STORED = "3D2C1B0A-5F4E-7160-8293-A4B5C6D7E8F9"     # first three fields byte swapped, the rest equal
VG = "AAAAAAAA-1111-4222-8333-444444444444"
NVRAM_P = ("BluetoothInfo\t%%01%%00\n"
           "boot-volume\tEF57347C-0000-AA11-AA11-00306543ECAC:%s:%s\n"
           "upgrade-boot-volume\tEF57347C-0000-AA11-AA11-00306543ECAC:%s:%s\n"
           "auto-boot\ttrue\n")


class T(unittest.TestCase):
    def test_first_three_fields_are_byte_swapped(self):
        self.assertEqual(bootvol.swap_guid(GPT_GUID), STORED)
        self.assertEqual(bootvol.swap_guid(STORED), GPT_GUID)

    def test_parse_boot_volume(self):
        bv = bootvol.parse_nvram_p(NVRAM_P % (STORED, VG, "0" * 8 + "-0000-0000-0000-000000000000", "1" * 8 + "-0000-0000-0000-000000000000"))
        self.assertEqual(bv, (GPT_GUID, VG))  # the partition is the unswapped GUID: `diskutil info <it>` finds the slice

    def test_exact_variable_name_only(self):
        txt = "upgrade-boot-volume\tEF57347C-0000-AA11-AA11-00306543ECAC:%s:%s\n" % (STORED, VG)
        self.assertIsNone(bootvol.parse_nvram_p(txt))
        self.assertEqual(bootvol.parse_nvram_p(txt, "upgrade-boot-volume").vgid, VG)

    def test_malformed_is_none(self):
        for v in ("", "x", "EF57347C-0000-AA11-AA11-00306543ECAC:%s" % STORED, "00000000-0000-0000-0000-000000000000:%s:%s" % (STORED, VG),
                  "EF57347C-0000-AA11-AA11-00306543ECAC:%s:%s:extra" % (STORED, VG)):
            self.assertIsNone(bootvol.parse_value(v), v)
        self.assertIsNone(bootvol.parse_nvram_p("boot-volume with spaces no tab\n"))

    def test_read_uses_nvram_p_only(self):
        calls = []

        def run(argv, capture_output=False, **kw):
            calls.append(list(argv))
            return SimpleNamespace(returncode=0, stdout=(NVRAM_P % (STORED, VG, STORED, VG)).encode())
        self.assertEqual(bootvol.read_boot_volume(run).vgid, VG)
        self.assertEqual(calls, [["nvram", "-p"]])
        self.assertIsNone(bootvol.read_boot_volume(lambda a, **k: SimpleNamespace(returncode=1, stdout=b"")))

    def test_running_group_from_chosen(self):
        chosen = ('    | |   "chip-id" = <50600000>\n    | |   "apfs-preboot-uuid" = <"%s">\n    | |   "boot-uuid" = <"%s">\n' % (VG.lower(), VG)).encode()
        self.assertEqual(sysinfo.parse_running_group(chosen.decode()), VG)
        self.assertEqual(sysinfo.parse_running_group('"chip-id" = <50600000>'), "")
        self.assertEqual(sysinfo.running_group(lambda a, **k: SimpleNamespace(returncode=0, stdout=chosen)), VG)

    def test_no_tomllib_is_a_clear_refusal(self):
        saved = sysinfo.tomllib
        sysinfo.tomllib = None  # the system Python 3.9 of macOS 27.3 has none
        try:
            with self.assertRaises(sysinfo.Refused) as c:
                sysinfo.load_device("/nonexistent.toml")
        finally:
            sysinfo.tomllib = saved
        self.assertIn("bundled Python", str(c.exception))


if __name__ == "__main__":
    unittest.main()
