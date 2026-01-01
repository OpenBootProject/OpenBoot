#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Boot-volume discovery over the layouts real tools produce (Rufus, dd, Windows, hand-made)."""

import os
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import fsimg  # noqa: E402

ROOT = fsimg.ROOT
NTFS_C = os.environ.get("OPENBOOT_NTFS_C", "openboot/src/openboot_ntfs.c")
SOURCES = ["openboot/src/openboot_boot_media.c", "openboot/src/openboot_disk.c",
           "openboot/src/openboot_gpt.c", "openboot/src/openboot_uefi_storage.c",
           "openboot/src/openboot_udf.c", "openboot/src/openboot_fat32.c",
           "openboot/src/openboot_exfat.c", NTFS_C, "efi/tests/test_boot_media.c"]
ISO = Path(os.environ.get("OPENBOOT_TEST_ISO",
                          ROOT / "windows-arm64.iso"))
MIB = 1 << 20


def marker(label):
    return f"LOADER-{label}"


class MediaTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        fsimg.require(cls, fsimg.exfat_available, "exFAT")
        cls.temporary = tempfile.TemporaryDirectory()
        cls.base = Path(cls.temporary.name)
        cls.exes = [fsimg.build_host_test(cls.base / "media_clang", SOURCES),
                    fsimg.build_host_test(cls.base / "media_asan", SOURCES, sanitize=True)]
        cls.cache = {}

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    # -- partition images (cached) ------------------------------------------------------
    def part(self, kind, label, sector=512, with_loader=True):
        key = (kind, label, sector, with_loader)
        if key in self.cache:
            return self.cache[key]
        path = self.base / f"{kind}-{label}-{sector}-{int(with_loader)}.img"
        files = fsimg.loader_files(marker(label)) if with_loader else {"README.TXT": b"data only"}
        if kind == "fat32":
            fsimg.make_fat(path, 32 * MIB if sector > 512 else 8 * MIB, 32, files, sector=sector)
        elif kind == "fat16":
            fsimg.make_fat(path, 32 * MIB, 16, files, sector=sector)
        elif kind == "fat12":
            fsimg.make_fat(path, 2 * MIB, 12, files, sector=sector)
        elif kind == "exfat":
            def populate(w):
                if with_loader:
                    w.mkdir("EFI")
                    w.mkdir("EFI/BOOT")
                    w.write_file("EFI/BOOT/BOOTAA64.EFI", marker(label).encode())
                else:
                    w.write_file("README.TXT", b"data only")
            fsimg.make_exfat(path, 16 * MIB, writer=populate, sector=sector if sector > 512 else None,
                             cluster=4096 if sector > 512 else None)
        elif kind == "ntfs":
            def populate(root):
                if with_loader:
                    (root / "EFI/BOOT").mkdir(parents=True)
                    (root / "EFI/BOOT/BOOTAA64.EFI").write_bytes(marker(label).encode())
                else:
                    (root / "README.TXT").write_bytes(b"data only")
            fsimg.make_ntfs(path, 16 * MIB, writer=populate, sector=sector if sector > 512 else None,
                            cluster=4096 if sector > 512 else None)
        elif kind == "junk":
            path.write_bytes(bytes((i * 7 + 3) & 0xFF for i in range(4 * MIB)))
        else:
            raise ValueError(kind)
        self.cache[key] = path
        return path

    def run_scan(self, disk, sector, expect, path=None):
        output = ""
        for exe in self.exes:
            command = [str(exe), str(disk), str(sector), expect] + ([path] if path else [])
            run = subprocess.run(command, capture_output=True, text=True, timeout=300)
            self.assertEqual(run.returncode, 0, f"{expect} on {disk.name}: {run.stderr}{run.stdout}")
            output += run.stdout
        return output

    def layout(self, name, scheme, parts, expect, sector=512, mutate=None):
        specs = [{"image": self.part(*p[0], sector=sector, **p[3]) if len(p) > 3
                  else self.part(*p[0], sector=sector), "mbr": p[1], "gpt": p[2]} for p in parts]
        disk, placed = fsimg.build_disk(self.base / f"{name}.disk", specs, scheme, sector=sector)
        if mutate:
            mutate(disk, placed, sector)
        return self.run_scan(disk, sector, expect)

    BD, ESP = fsimg.GPT_BASIC_DATA, fsimg.GPT_ESP

    # -- one big partition, any scheme ----------------------------------------------------
    def test_mbr_fat32(self):
        self.layout("mbr-fat32", "mbr", [(("fat32", "F1"), 0x0C, self.BD)], f"1:fat32:{marker('F1')}")

    def test_gpt_fat32(self):
        self.layout("gpt-fat32", "gpt", [(("fat32", "F1"), 0x0C, self.BD)], f"1:fat32:{marker('F1')}")

    def test_mbr_exfat(self):
        self.layout("mbr-exfat", "mbr", [(("exfat", "X1"), 0x07, self.BD)], f"1:exfat:{marker('X1')}")

    def test_gpt_exfat(self):
        self.layout("gpt-exfat", "gpt", [(("exfat", "X1"), 0x07, self.BD)], f"1:exfat:{marker('X1')}")

    # -- Rufus "NTFS/exFAT + UEFI": big data partition followed by a tiny FAT shim ------------
    def test_rufus_ntfs_mbr(self):
        self.layout("rufus-ntfs-mbr", "mbr", [(("ntfs", "N1"), 0x07, self.BD),
                                              (("fat12", "SHIM"), 0xEF, self.ESP)],
                    f"1:ntfs:{marker('N1')}")

    def test_rufus_ntfs_gpt(self):
        self.layout("rufus-ntfs-gpt", "gpt", [(("ntfs", "N1"), 0x07, self.BD),
                                              (("fat12", "SHIM"), 0xEF, self.ESP)],
                    f"1:ntfs:{marker('N1')}")

    def test_rufus_exfat_mbr(self):
        self.layout("rufus-exfat-mbr", "mbr", [(("exfat", "X1"), 0x07, self.BD),
                                               (("fat16", "SHIM"), 0xEF, self.ESP)],
                    f"1:exfat:{marker('X1')}")

    def test_rufus_exfat_gpt(self):
        self.layout("rufus-exfat-gpt", "gpt", [(("exfat", "X1"), 0x07, self.BD),
                                               (("fat16", "SHIM"), 0xEF, self.ESP)],
                    f"1:exfat:{marker('X1')}")

    # -- hand-made / Microsoft-style layouts ---------------------------------------------------
    def test_loader_is_not_in_the_first_partition(self):
        self.layout("data-first", "mbr", [(("exfat", "D", ), 0x07, self.BD, {"with_loader": False}),
                                          (("fat32", "F2"), 0x0C, self.BD)],
                    f"2:fat32:{marker('F2')}")

    def test_fat32_esp_then_exfat_data(self):
        self.layout("esp-then-data", "gpt", [(("fat32", "F3"), 0x0C, self.ESP),
                                             (("exfat", "D"), 0x07, self.BD, {"with_loader": False})],
                    f"1:fat32:{marker('F3')}")

    def test_unknown_partition_types_are_skipped(self):
        self.layout("junk-first", "mbr", [(("junk", "J"), 0x83, fsimg.GPT_LINUX),
                                          (("fat32", "F5"), 0x0C, self.BD)], f"2:fat32:{marker('F5')}")

    def test_fourth_partition_is_reached(self):
        self.layout("fourth", "mbr", [(("junk", "J1"), 0x83, fsimg.GPT_LINUX),
                                      (("junk", "J2"), 0x83, fsimg.GPT_LINUX),
                                      (("exfat", "D"), 0x07, self.BD, {"with_loader": False}),
                                      (("fat32", "F7"), 0x0C, self.BD)], f"4:fat32:{marker('F7')}")

    # -- the partition GUID the menu names the medium by -------------------------------------------

    def test_gpt_volume_reports_its_partition_guid(self):
        # fsimg gives entry i the unique GUID bytes([0x10 + i]) * 16; the loader is on the second one
        out = self.layout("guid-second", "gpt", [(("exfat", "D"), 0x07, self.BD, {"with_loader": False}),
                                                 (("fat32", "F8"), 0x0C, self.ESP)],
                          f"2:fat32:{marker('F8')}")
        guid = (bytes([0x11]) * 16).hex()
        self.assertIn(f"esp={guid} info={guid}", out)

    def test_volume_without_gpt_entry_reports_no_guid(self):
        zero = bytes(16).hex()
        for name, scheme, expect in (("guid-mbr", "mbr", f"1:fat32:{marker('F9')}"),
                                     ("guid-none", "none", f"0:fat32:{marker('F9')}")):
            out = self.layout(name, scheme, [(("fat32", "F9"), 0x0C, self.BD)], expect)
            self.assertIn(f"esp={zero} info={zero}", out, name)

    def test_nothing_bootable_is_reported(self):
        self.layout("nothing", "mbr", [(("exfat", "D"), 0x07, self.BD, {"with_loader": False})], "none")

    # -- no partition table at all -----------------------------------------------------------------
    def test_bare_exfat(self):
        self.layout("bare-exfat", "none", [(("exfat", "X2"), 0, self.BD)], f"0:exfat:{marker('X2')}")

    def test_bare_fat32(self):
        self.layout("bare-fat32", "none", [(("fat32", "F4"), 0, self.BD)], f"0:fat32:{marker('F4')}")

    def test_bare_ntfs(self):
        self.layout("bare-ntfs", "none", [(("ntfs", "N2"), 0, self.BD)], f"0:ntfs:{marker('N2')}")

    # -- damage ------------------------------------------------------------------------------------------
    def test_unusable_recognised_filesystem_does_not_hide_a_good_one(self):
        def wreck_first_volume(disk, placed, sector):
            with open(disk, "r+b") as handle:  # sector-size shift 13: still says EXFAT, cannot mount
                handle.seek(placed[0][0] * sector + 108)
                handle.write(b"\x0d")
        self.layout("wrecked-first", "mbr", [(("exfat", "X3"), 0x07, self.BD),
                                             (("fat32", "F6"), 0x0C, self.BD)],
                    f"2:fat32:{marker('F6')}", mutate=wreck_first_volume)

    def test_partition_outside_the_device_is_ignored(self):
        def point_outside(disk, placed, sector):
            with open(disk, "r+b") as handle:
                handle.seek(446 + 8)
                handle.write(struct.pack("<I", 0x7FFFFFFF))
        self.layout("outside", "mbr", [(("fat32", "F8"), 0x0C, self.BD),
                                       (("fat32", "F9"), 0x0C, self.BD)],
                    f"2:fat32:{marker('F9')}", mutate=point_outside)

    def test_corrupt_gpt_is_not_trusted(self):
        def break_crc(disk, placed, sector):
            with open(disk, "r+b") as handle:
                handle.seek(2 * sector + 40)  # entry 0's last-LBA field, inside the CRC-covered array
                value = handle.read(1)[0]
                handle.seek(2 * sector + 40)
                handle.write(bytes([value ^ 0x55]))
        specs = [{"image": self.part("fat32", "F1", sector=512), "mbr": 0x0C, "gpt": self.BD}]
        disk, placed = fsimg.build_disk(self.base / "bad-gpt.disk", specs, "gpt")
        break_crc(disk, placed, 512)
        self.run_scan(disk, 512, "none")

    # -- 4 KiB-sector devices --------------------------------------------------------------------------------
    def test_4k_gpt_exfat(self):
        self.layout("4k-gpt-exfat", "gpt", [(("exfat", "X4"), 0x07, self.BD)],
                    f"1:exfat:{marker('X4')}", sector=4096)

    def test_4k_mbr_fat32(self):
        self.layout("4k-mbr-fat32", "mbr", [(("fat32", "F4K"), 0x0C, self.BD)],
                    f"1:fat32:{marker('F4K')}", sector=4096)

    def test_4k_gpt_ntfs_with_shim(self):
        self.layout("4k-gpt-ntfs", "gpt", [(("ntfs", "N4"), 0x07, self.BD),
                                           (("fat12", "SHIM"), 0xEF, self.ESP)],
                    f"1:ntfs:{marker('N4')}", sector=4096)

    # -- an ISO written to the device as-is (Rufus "DD image" mode, Etcher, dd) -------------------
    def test_iso_written_raw_is_read_as_udf(self):
        if not ISO.exists():
            self.skipTest("set OPENBOOT_TEST_ISO to a Windows ARM64 ISO")
        output = self.run_scan(ISO, 2048, "0:udf:MZ", path="/efi/boot/bootaa64.efi")
        # the loader asks for the upper-case spelling; the ISO stores it in lower case
        output += self.run_scan(ISO, 2048, "0:udf:MZ")
        self.assertIn("volume=CCCOMA_A64FRE_EN-US_DV9 fs=UDF layout=raw ISO", output)
        self.assertIn("payload=Windows install · AArch64 BOOTAA64.EFI", output)


if __name__ == "__main__":
    unittest.main()
