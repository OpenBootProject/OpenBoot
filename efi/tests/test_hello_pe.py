#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Build and inspect the minimal ARM64 EFI application without third-party modules."""

import struct
import subprocess
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
IMAGE = ROOT / "build" / "hello.efi"


class HelloPeTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.build = subprocess.run(
            ["make", "build/hello.efi"], cwd=ROOT, capture_output=True, text=True
        )
        cls.data = IMAGE.read_bytes() if IMAGE.exists() else b""

    def assert_build_succeeded(self):
        self.assertEqual(self.build.returncode, 0, self.build.stderr + self.build.stdout)

    def test_arm64_efi_application_with_real_entry(self):
        self.assert_build_succeeded()
        data = self.data
        self.assertEqual(data[:2], b"MZ")
        pe_offset = struct.unpack_from("<I", data, 0x3C)[0]
        self.assertEqual(data[pe_offset : pe_offset + 4], b"PE\0\0")

        machine, sections = struct.unpack_from("<HH", data, pe_offset + 4)
        optional_size = struct.unpack_from("<H", data, pe_offset + 20)[0]
        optional = pe_offset + 24
        magic = struct.unpack_from("<H", data, optional)[0]
        entry = struct.unpack_from("<I", data, optional + 16)[0]
        subsystem = struct.unpack_from("<H", data, optional + 68)[0]

        self.assertEqual(machine, 0xAA64)
        self.assertGreater(sections, 0)
        self.assertEqual(optional_size, 0xF0)
        self.assertEqual(magic, 0x20B)  # PE32+
        self.assertNotEqual(entry, 0)
        self.assertEqual(subsystem, 10)  # EFI application

    def test_entry_has_bti_landing_pad_in_executable_section(self):
        self.assert_build_succeeded()
        data = self.data
        pe_offset = struct.unpack_from("<I", data, 0x3C)[0]
        section_count = struct.unpack_from("<H", data, pe_offset + 6)[0]
        optional_size = struct.unpack_from("<H", data, pe_offset + 20)[0]
        optional = pe_offset + 24
        entry = struct.unpack_from("<I", data, optional + 16)[0]
        section_table = optional + optional_size

        entry_offset = None
        for index in range(section_count):
            section = section_table + 40 * index
            virtual_size, virtual_address, raw_size, raw_offset = struct.unpack_from(
                "<IIII", data, section + 8
            )
            characteristics = struct.unpack_from("<I", data, section + 36)[0]
            if (
                characteristics & 0x20000000
                and virtual_address <= entry < virtual_address + max(virtual_size, raw_size)
            ):
                entry_offset = raw_offset + entry - virtual_address
                break

        self.assertIsNotNone(entry_offset, "entry RVA is not in an executable section")
        self.assertEqual(data[entry_offset : entry_offset + 4], b"\x5f\x24\x03\xd5")

    def test_application_exercises_boot_services(self):
        self.assert_build_succeeded()
        disassembly = subprocess.run(
            ["llvm-objdump", "-d", "--no-show-raw-insn", str(IMAGE)],
            capture_output=True,
            text=True,
            check=True,
        ).stdout
        self.assertIn("#0x60", disassembly)  # SystemTable.BootServices
        self.assertIn("#0x38", disassembly)  # GetMemoryMap
        self.assertIn("#0x40", disassembly)  # AllocatePool (and ConOut)
        self.assertIn("#0x48", disassembly)  # FreePool
        self.assertIn("#0x158", disassembly)  # CalculateCrc32
        self.assertIn("#0x140", disassembly)  # LocateProtocol
        self.assertGreaterEqual(disassembly.count("\tblr\t"), 6)

    def test_contains_console_greeting(self):
        self.assert_build_succeeded()
        greeting = "OpenBoot EFI Hello World\r\n".encode("utf-16le")
        self.assertIn(greeting + b"\0\0", self.data)


if __name__ == "__main__":
    unittest.main()
