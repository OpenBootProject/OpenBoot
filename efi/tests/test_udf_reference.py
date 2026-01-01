#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Compare complete UDF file contents with the independent 7-Zip reference."""

import hashlib
import subprocess
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
IMAGE = ROOT / "analysis" / "Windows11_Client_arm64_en-us_26300_9457.iso"
DUMP = Path("/tmp/openboot/openboot-udf-dump")
EXPECTED = {
    "efi/boot/bootaa64.efi": (3120648, "fae47d78487e781aa06466775cb461adeb7ff7f887fe2c15295bb2eb4f4954e1"),
    "sources/boot.wim": (630231583, "dcf58a3d6be5d8747ba8b475f6bbc3782a53bc5dc14c7b11e73ff140deeab534"),
    "sources/install.wim": (7612941295, "374ad0c29447289c0c87cf38e74ca12b7d51520182eb3a57b826dc5c2ac2bda5"),
}


class UdfReferenceTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build = subprocess.run(
            ["clang", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-DRAW_USB_HOST",
             "-DOPENBOOT_HOST_TEST", "-D_FILE_OFFSET_BITS=64", "-Iopenboot/src",
             "openboot/src/openboot_udf.c", "efi/tests/udf_dump.c", "-o", str(DUMP)],
            cwd=ROOT, capture_output=True, text=True)
        if build.returncode:
            raise AssertionError(build.stderr + build.stdout)

    def test_iso_identity_and_complete_reference_hashes(self):
        digest = hashlib.md5()
        with IMAGE.open("rb") as source:
            for chunk in iter(lambda: source.read(8 * 1024 * 1024), b""):
                digest.update(chunk)
        self.assertEqual(digest.hexdigest(), "334952900779cd367c9975954fc27cad")

        for path, (size, expected_hash) in EXPECTED.items():
            with self.subTest(path=path):
                process = subprocess.Popen([str(DUMP), str(IMAGE), path], stdout=subprocess.PIPE)
                digest = hashlib.sha256()
                total = 0
                for chunk in iter(lambda: process.stdout.read(8 * 1024 * 1024), b""):
                    digest.update(chunk)
                    total += len(chunk)
                self.assertEqual(process.wait(), 0)
                process.stdout.close()
                self.assertEqual(total, size)
                self.assertEqual(digest.hexdigest(), expected_hash)


if __name__ == "__main__":
    unittest.main()
