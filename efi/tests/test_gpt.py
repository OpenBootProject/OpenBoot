#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Build a CRC-valid GPT disk with a real FAT32 ESP and test the complete path."""

import struct
import subprocess
import tempfile
import unittest
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MTOOLS = Path("/tmp/openboot/mtools/usr/bin")


class GptTest(unittest.TestCase):
    def test_esp_fat32_boot_file(self):
        with tempfile.TemporaryDirectory(dir="/tmp/openboot") as temporary:
            base = Path(temporary)
            fat = base / "esp.img"
            fat.write_bytes(bytes(8 * 1024 * 1024))
            subprocess.run(["/usr/sbin/mkfs.fat", "-F", "32", "-S", "512", "-s", "1",
                            "-f", "2", "-R", "32", "-n", "OPENBOOT", str(fat)], check=True,
                           capture_output=True)
            env = {"PATH": str(MTOOLS)}
            for directory in ("::/EFI", "::/EFI/BOOT"):
                subprocess.run([str(MTOOLS / "mmd"), "-i", str(fat), directory], check=True,
                               env=env, capture_output=True)
            (base / "boot.efi").write_bytes(b"OpenBoot fake bootmgfw\n")
            subprocess.run([str(MTOOLS / "mcopy"), "-i", str(fat), str(base / "boot.efi"),
                            "::/EFI/BOOT/BOOTAA64.EFI"], check=True, env=env, capture_output=True)

            first_lba = 2048
            last_lba = first_lba + fat.stat().st_size // 512 - 1
            total_lba = 81920
            image = bytearray(total_lba * 512)
            image[510:512] = b"\x55\xaa"
            image[446 + 4] = 0xEE
            struct.pack_into("<II", image, 446 + 8, 1, min(total_lba - 1, 0xFFFFFFFF))
            image[first_lba * 512 : (last_lba + 1) * 512] = fat.read_bytes()

            entry = bytearray(128)
            entry[:16] = bytes.fromhex("28ae12c11ff2d211ba4b00a0c93ec93b")
            entry[16:32] = bytes.fromhex("00112233445566778899aabbccddeeff")
            struct.pack_into("<QQQ", entry, 32, first_lba, last_lba, 0)
            entry[56:56 + len("EFI System Partition".encode("utf-16le"))] = \
                "EFI System Partition".encode("utf-16le")
            entries_crc = zlib.crc32(entry)
            image[2 * 512 : 2 * 512 + len(entry)] = entry

            # UEFI spec layout: 24 MyLBA, 32 AlternateLBA, 40 FirstUsable, 48 LastUsable,
            # 56 DiskGUID (16 bytes, non-zero on every real disk), 72 PartitionEntryLBA,
            # 80 NumberOfPartitionEntries, 84 SizeOfPartitionEntry, 88 PartitionEntryArrayCRC32
            header = bytearray(512)
            header[:8] = b"EFI PART"
            struct.pack_into("<IIII", header, 8, 0x10000, 92, 0, 0)
            struct.pack_into("<QQQQ", header, 24, 1, total_lba - 1, 34, last_lba)
            header[56:72] = bytes.fromhex("f00dfacecafebeef0123456789abcdef")
            struct.pack_into("<QIII", header, 72, 2, 1, 128, entries_crc)
            struct.pack_into("<I", header, 16, zlib.crc32(header[:92]))
            image[512:1024] = header
            disk = base / "gpt.img"
            disk.write_bytes(image)

            executable = base / "test_gpt"
            build = subprocess.run(
                ["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-DRAW_USB_HOST",
                 "-DOPENBOOT_HOST_TEST", "-D_FILE_OFFSET_BITS=64", "-Iefi/include", "-Iopenboot/src",
                 "openboot/src/openboot_gpt.c",
                 "openboot/src/openboot_fat32.c", "efi/tests/test_gpt.c", "-o", str(executable)],
                cwd=ROOT, capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stderr + build.stdout)
            run = subprocess.run([str(executable), str(disk)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr + run.stdout)
            self.assertIn("GPT ESP to FAT32 boot path OK", run.stdout)


if __name__ == "__main__":
    unittest.main()
