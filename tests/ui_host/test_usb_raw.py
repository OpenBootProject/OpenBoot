#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent


class UsbRawTest(unittest.TestCase):
    def test_ports_park_skip_and_stay_independent(self):
        with tempfile.TemporaryDirectory() as directory:
            exe = Path(directory) / "usb_raw_test"
            subprocess.run([
                "clang", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-DDBG_HOST",
                f"-I{ROOT / 'openboot/src'}", f"-I{HERE}", "-include", HERE / "usb_raw_utils.h",
                ROOT / "openboot/src/openboot_usb_manager.c",
                ROOT / "openboot/src/openboot_usb_ports.c",
                HERE / "test_usb_raw.c", "-o", exe,
            ], check=True)
            result = subprocess.run([exe], capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stderr[-4000:])


if __name__ == "__main__":
    unittest.main()
