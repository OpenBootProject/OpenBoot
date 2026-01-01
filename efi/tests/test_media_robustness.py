#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Block-reader behaviour and damaged-device fuzzing of the whole discovery path (ASan+UBSan)."""

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import fsimg  # noqa: E402

NTFS_C = os.environ.get("OPENBOOT_NTFS_C", "openboot/src/openboot_ntfs.c")
FS_SOURCES = ["openboot/src/openboot_boot_media.c", "openboot/src/openboot_disk.c",
              "openboot/src/openboot_gpt.c", "openboot/src/openboot_uefi_storage.c",
              "openboot/src/openboot_udf.c", "openboot/src/openboot_fat32.c",
              "openboot/src/openboot_exfat.c", NTFS_C]
MIB = 1 << 20


class BlockReaderTest(unittest.TestCase):
    def test_random_reads_match_and_device_sees_legal_transfers(self):
        with tempfile.TemporaryDirectory() as temporary:
            for sanitize in (False, True):
                exe = fsimg.build_host_test(Path(temporary) / f"blk{int(sanitize)}",
                                            ["openboot/src/openboot_boot_media.c",
                                             "openboot/src/openboot_disk.c",
                                             "openboot/src/openboot_gpt.c",
                                             "openboot/src/openboot_uefi_storage.c",
                                             "openboot/src/openboot_udf.c",
                                             "openboot/src/openboot_fat32.c",
                                             "openboot/src/openboot_exfat.c", NTFS_C,
                                             "efi/tests/test_block_reader.c"], sanitize=sanitize)
                for block in (512, 1024, 2048, 4096):
                    run = subprocess.run([str(exe), str(block)], capture_output=True, text=True,
                                         timeout=120)
                    self.assertEqual(run.returncode, 0, f"block {block}: {run.stderr}{run.stdout}")


class MediaFuzzTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        fsimg.require(cls, fsimg.exfat_available, "exFAT")
        cls.temporary = tempfile.TemporaryDirectory()
        cls.base = Path(cls.temporary.name)
        cls.exe = fsimg.build_host_test(cls.base / "fuzz", FS_SOURCES + ["efi/tests/test_media_fuzz.c"],
                                        sanitize=True)

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def images(self, sector):
        loader = fsimg.loader_files("LOADER-FUZZ")
        fat32 = fsimg.make_fat(self.base / f"f32-{sector}.img", 32 * MIB if sector > 512 else 8 * MIB,
                               32, loader, sector=sector)
        fat12 = fsimg.make_fat(self.base / f"f12-{sector}.img", 2 * MIB, 12, loader, sector=sector)

        def exfat_files(w):
            w.mkdir("EFI")
            w.mkdir("EFI/BOOT")
            w.write_file("EFI/BOOT/BOOTAA64.EFI", b"LOADER-FUZZ")
        exfat = fsimg.make_exfat(self.base / f"ex-{sector}.img", 16 * MIB, writer=exfat_files,
                                 sector=sector if sector > 512 else None,
                                 cluster=4096 if sector > 512 else None)

        def ntfs_files(root):
            (root / "EFI/BOOT").mkdir(parents=True)
            (root / "EFI/BOOT/BOOTAA64.EFI").write_bytes(b"LOADER-FUZZ")
        ntfs = fsimg.make_ntfs(self.base / f"nt-{sector}.img", 16 * MIB, writer=ntfs_files,
                               sector=sector if sector > 512 else None,
                               cluster=4096 if sector > 512 else None) if fsimg.ntfs_available() else None
        return fat32, fat12, exfat, ntfs

    def fuzz(self, scheme, order, sector=512, iterations=1500):
        fat32, fat12, exfat, ntfs = self.images(sector)
        kinds = {"fat32": (fat32, 0x0C, fsimg.GPT_BASIC_DATA), "fat12": (fat12, 0xEF, fsimg.GPT_ESP),
                 "exfat": (exfat, 0x07, fsimg.GPT_BASIC_DATA)}
        if ntfs:
            kinds["ntfs"] = (ntfs, 0x07, fsimg.GPT_BASIC_DATA)
        parts = [{"image": kinds[k][0], "mbr": kinds[k][1], "gpt": kinds[k][2]} for k in order
                 if k in kinds]
        disk, placed = fsimg.build_disk(self.base / f"{scheme}-{'-'.join(order)}-{sector}.disk",
                                        parts, scheme, sector=sector)
        offsets = [str(start * sector) for start, _ in placed]
        run = subprocess.run([str(self.exe), str(disk), str(sector), str(iterations), *offsets],
                             capture_output=True, text=True, timeout=900)
        self.assertEqual(run.returncode, 0, run.stderr + run.stdout)
        self.assertIn("survived", run.stdout)

    def test_mbr_rufus_style(self):
        self.fuzz("mbr", ["ntfs", "fat12"])

    def test_gpt_rufus_style_exfat(self):
        self.fuzz("gpt", ["exfat", "fat12"])

    def test_gpt_mixed(self):
        self.fuzz("gpt", ["fat32", "exfat", "ntfs"])

    def test_mbr_four_kinds(self):
        self.fuzz("mbr", ["fat12", "exfat", "ntfs", "fat32"])

    def test_4k_sectors(self):
        self.fuzz("gpt", ["exfat", "fat12"], sector=4096, iterations=800)


if __name__ == "__main__":
    unittest.main()
