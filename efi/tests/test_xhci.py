#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Exercise the xHCI controller skeleton against fake MMIO/completions."""

import subprocess
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class XhciTest(unittest.TestCase):
    def test_enable_and_address(self):
        executable = Path("/tmp/openboot/openboot-xhci-test")
        build = subprocess.run(
            ["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-DRAW_USB_HOST",
             "-DOPENBOOT_HOST_TEST", "-Iopenboot/src", "openboot/src/openboot_xhci.c",
             "efi/tests/test_xhci.c", "-o", str(executable)],
            cwd=ROOT, capture_output=True, text=True)
        self.assertEqual(build.returncode, 0, build.stderr + build.stdout)
        run = subprocess.run([str(executable)], capture_output=True, text=True)
        self.assertEqual(run.returncode, 0, run.stderr + run.stdout)
        self.assertIn("xHCI reset/enable-slot/address/descriptor/bulk tests OK", run.stdout)


if __name__ == "__main__":
    unittest.main()
