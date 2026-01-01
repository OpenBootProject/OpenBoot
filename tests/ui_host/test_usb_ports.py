#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class UsbPortsTest(unittest.TestCase):
    def test_port_table_and_dart_gate(self):
        with tempfile.TemporaryDirectory() as directory:
            exe = Path(directory) / "usb_ports_test"
            subprocess.run([
                "clang", "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror",
                f"-I{ROOT / 'openboot/src'}",
                ROOT / "openboot/src/openboot_usb_ports.c",
                ROOT / "tests/ui_host/test_usb_ports.c", "-o", exe,
            ], check=True)
            subprocess.run([exe], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
