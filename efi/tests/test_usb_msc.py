#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Exercise BOT CBW/CSW and SCSI READ10 against a fake bulk device."""

import subprocess
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class UsbMscTest(unittest.TestCase):
    def test_inquiry_capacity_and_read10(self):
        executable = Path("/tmp/openboot/openboot-usb-msc-test")
        build = subprocess.run(
            ["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-DRAW_USB_HOST",
             "-DOPENBOOT_HOST_TEST", "-Iopenboot/src", "openboot/src/openboot_usb_msc.c",
             "efi/tests/test_usb_msc.c", "-o", str(executable)],
            cwd=ROOT, capture_output=True, text=True)
        self.assertEqual(build.returncode, 0, build.stderr + build.stdout)
        run = subprocess.run([str(executable)], capture_output=True, text=True)
        self.assertEqual(run.returncode, 0, run.stderr + run.stdout)
        self.assertIn("USB MSC BOT/SCSI tests OK", run.stdout)


if __name__ == "__main__":
    unittest.main()
