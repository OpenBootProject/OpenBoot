#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class UsbManagerTest(unittest.TestCase):
    def test_hotplug_and_backoff(self):
        with tempfile.TemporaryDirectory() as directory:
            exe = Path(directory) / "usb_manager_test"
            subprocess.run([
                "clang", "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror",
                "-DOPENBOOT_HOST_TEST", f"-I{ROOT / 'openboot/src'}",
                ROOT / "openboot/src/openboot_usb_manager.c",
                ROOT / "tests/ui_host/test_usb_manager.c", "-o", exe,
            ], check=True)
            subprocess.run([exe], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
