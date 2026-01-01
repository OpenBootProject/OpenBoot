#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Exercise UEFI BlockIo and SimpleFileSystem over the real Windows ISO."""

import subprocess
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
IMAGE = ROOT / "analysis" / "Windows11_Client_arm64_en-us_26300_9457.iso"


class UefiStorageTest(unittest.TestCase):
    def test_protocols_over_windows_media(self):
        executable = Path("/tmp/openboot/openboot-uefi-storage-test")
        build = subprocess.run(
            ["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-DRAW_USB_HOST",
             "-DOPENBOOT_HOST_TEST", "-D_FILE_OFFSET_BITS=64", "-Iefi/include", "-Iopenboot/src",
             "openboot/src/openboot_udf.c", "openboot/src/openboot_fat32.c",
             "openboot/src/openboot_exfat.c", "openboot/src/openboot_ntfs.c",
             "openboot/src/openboot_uefi_storage.c",
             "efi/tests/test_uefi_storage.c", "-o", str(executable)],
            cwd=ROOT,
            capture_output=True,
            text=True,
        )
        self.assertEqual(build.returncode, 0, build.stderr + build.stdout)
        run = subprocess.run([str(executable), str(IMAGE)], capture_output=True, text=True,
                             timeout=120)
        self.assertEqual(run.returncode, 0, run.stderr + run.stdout)
        self.assertIn("UEFI storage protocol tests OK", run.stdout)


if __name__ == "__main__":
    unittest.main()
