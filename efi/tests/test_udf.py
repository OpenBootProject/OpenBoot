#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Exercise the read-only UDF parser against the untouched Windows ARM64 ISO."""

import subprocess
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
IMAGE = ROOT / "analysis" / "Windows11_Client_arm64_en-us_26300_9457.iso"


class UdfWindowsMediaTest(unittest.TestCase):
    def test_bootmgfw_and_boot_wim(self):
        self.assertTrue(IMAGE.exists())
        executable = Path("/tmp/openboot/openboot-udf-test")
        build = subprocess.run(
            ["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-DRAW_USB_HOST",
             "-DOPENBOOT_HOST_TEST", "-D_FILE_OFFSET_BITS=64", "-Iopenboot/src",
             "openboot/src/openboot_udf.c", "efi/tests/test_udf.c", "-o", str(executable)],
            cwd=ROOT,
            capture_output=True,
            text=True,
        )
        self.assertEqual(build.returncode, 0, build.stderr + build.stdout)
        run = subprocess.run([str(executable), str(IMAGE)], capture_output=True, text=True,
                             timeout=120)
        self.assertEqual(run.returncode, 0, run.stderr + run.stdout)
        self.assertIn("UDF Windows media OK", run.stdout)

    def test_malformed_maps_and_extent_spans(self):
        executable = Path("/tmp/openboot/openboot-udf-malformed-test")
        build = subprocess.run(
            ["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-DRAW_USB_HOST",
             "-DOPENBOOT_HOST_TEST", "-D_FILE_OFFSET_BITS=64", "-Iopenboot/src",
             "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
             "openboot/src/openboot_udf.c", "efi/tests/test_udf_malformed.c", "-o", str(executable)],
            cwd=ROOT, capture_output=True, text=True)
        self.assertEqual(build.returncode, 0, build.stderr + build.stdout)
        run = subprocess.run([str(executable), str(IMAGE)], capture_output=True, text=True,
                             timeout=120)
        self.assertEqual(run.returncode, 0, run.stderr + run.stdout)
        self.assertIn("UDF malformed-map and extent-span tests OK", run.stdout)


if __name__ == "__main__":
    unittest.main()
