#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""exFAT reader vs images made by exfatprogs/exfat-fuse (independent code)."""

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import fsimg  # noqa: E402

SOURCES = ["openboot/src/openboot_exfat.c", "efi/tests/test_exfat.c"]
MIB = 1024 * 1024


class ExfatTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory()
        cls.base = Path(cls.temporary.name)

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def setUp(self):
        fsimg.require(self, fsimg.exfat_available, "exFAT")

    def check(self, name, size, **geometry):
        image = fsimg.make_exfat(self.base / f"{name}.img", size, **geometry)
        for label, sanitize in (("clang", False), ("asan", True)):
            executable = fsimg.build_host_test(self.base / f"test_exfat_{label}", SOURCES,
                                               sanitize=sanitize)
            run = subprocess.run([str(executable), str(image)], capture_output=True, text=True,
                                 timeout=300)
            self.assertEqual(run.returncode, 0, f"{name}/{label}: {run.stderr}{run.stdout}")
            self.assertIn("exFAT conformance tests OK", run.stdout)

    def test_default_geometry(self):
        self.check("default", 64 * MIB)

    def test_tiny_clusters_make_long_fat_chains(self):
        self.check("c512", 32 * MIB, cluster=512, sector=512)

    def test_4k_sectors(self):
        self.check("s4096", 64 * MIB, cluster=4096, sector=4096)

    def test_large_clusters(self):
        self.check("c128k", 128 * MIB, cluster=128 * 1024)

    def run_mode(self, image, mode, expect):
        for label, sanitize in (("clang", False), ("asan", True)):
            executable = fsimg.build_host_test(self.base / f"test_exfat_{label}", SOURCES,
                                               sanitize=sanitize)
            run = subprocess.run([str(executable), str(image), mode], capture_output=True,
                                 text=True, timeout=60)
            self.assertEqual(run.returncode, 0, f"{mode}/{label}: {run.stderr}{run.stdout}")
            self.assertIn(expect, run.stdout)

    def test_valid_data_length_and_files_beyond_4gib(self):
        def populate(w):
            w.write_file("VALID.BIN", fsimg.pattern(10000, 3, 1), valid=3000)
            size = (1 << 32) + 100000
            def big_byte(i):  # mirrors big_byte() in test_exfat.c
                return ((i * 0x9E3779B97F4A7C15) & 0xFFFFFFFFFFFFFFFF) >> 56
            w.write_sparse("BIG.BIN", size, {
                0: bytes(big_byte(i) for i in range(4096)),
                (1 << 32) - 512: bytes(big_byte(i)
                                       for i in range((1 << 32) - 512, (1 << 32) + 512)),
                (1 << 32) + 4096: bytes(big_byte(i)
                                        for i in range((1 << 32) + 4096, (1 << 32) + 8192)),
            })
        image = fsimg.make_exfat(self.base / "big.img", (1 << 32) + 512 * MIB, writer=populate,
                                 cluster=128 * 1024)
        self.run_mode(image, "big", "big-file and ValidDataLength tests OK")

    def test_uefi_protocols_serve_a_file_beyond_4gib(self):
        def populate(w):
            def big_byte(i):  # mirrors big_byte() in test_uefi_exfat_storage.c
                return ((i * 0x9E3779B97F4A7C15) & 0xFFFFFFFFFFFFFFFF) >> 56
            w.write_sparse("BIG.BIN", (1 << 32) + 100000, {
                (1 << 32) - 512: bytes(big_byte(i) for i in range((1 << 32) - 512, (1 << 32) + 512)),
                (1 << 32) + 4096: bytes(big_byte(i) for i in range((1 << 32) + 4096, (1 << 32) + 8192)),
            })
        image = fsimg.make_exfat(self.base / "uefi-big.img", (1 << 32) + 512 * MIB,
                                 writer=populate, cluster=128 * 1024)
        sources = ["openboot/src/openboot_udf.c", "openboot/src/openboot_fat32.c",
                   "openboot/src/openboot_exfat.c", "openboot/src/openboot_ntfs.c",
                   "openboot/src/openboot_uefi_storage.c", "efi/tests/test_uefi_exfat_storage.c"]
        for label, sanitize in (("clang", False), ("asan", True)):
            executable = fsimg.build_host_test(self.base / f"test_uefi_exfat_{label}", sources,
                                               sanitize=sanitize)
            run = subprocess.run([str(executable), str(image)], capture_output=True, text=True,
                                 timeout=60)
            self.assertEqual(run.returncode, 0, f"{label}: {run.stderr}{run.stdout}")
            self.assertIn("UEFI exFAT SimpleFileSystem tests OK", run.stdout)

    def test_long_fragmented_chains_and_growing_directories(self):
        def populate(w):
            w.write_interleaved([("LIN_A.BIN", bytes((i * 11 + 3) & 0xFF for i in range(600000))),
                                 ("LIN_B.BIN", bytes((i * 23 + 7) & 0xFF for i in range(600000)))])
            w.mkdir("many")  # chained directory that must grow past its first 512-byte cluster
            for index in range(200):
                w.write_file(f"many/entry-{index:04d}.dat",
                             bytes([index & 0xFF, 0, 0, index >> 8]), chained=index % 2 == 0)
            w.mkdir("cdir", contiguous=True, clusters=2)
            w.write_file("cdir/inside.txt", b"hello\n")
        image = fsimg.make_exfat(self.base / "chains.img", 32 * MIB, writer=populate,
                                 cluster=512, sector=512)
        self.run_mode(image, "chains", "chain and directory-growth tests OK")


if __name__ == "__main__":
    unittest.main()
