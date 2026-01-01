#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Create an independent FAT32 image and test the production read-only parser."""

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MTOOLS = Path("/tmp/openboot/mtools/usr/bin")
sys.path.insert(0, str(Path(__file__).resolve().parent))


class Fat32Test(unittest.TestCase):
    def test_lfn_and_cluster_chains(self):
        with tempfile.TemporaryDirectory(dir="/tmp/openboot") as temporary:
            base = Path(temporary)
            image = base / "fat32.img"
            image.write_bytes(bytes(32 * 1024 * 1024))
            subprocess.run(["/usr/sbin/mkfs.fat", "-F", "32", "-S", "512", "-s", "1",
                            "-f", "2", "-R", "32", "-n", "OPENBOOT", str(image)], check=True,
                           capture_output=True)
            env = {"PATH": str(MTOOLS)}
            for directory in ("::/EFI", "::/EFI/BOOT", "::/SOURCES"):
                subprocess.run([str(MTOOLS / "mmd"), "-i", str(image), directory], check=True,
                               env=env, capture_output=True)
            (base / "boot.efi").write_bytes(b"OpenBoot fake bootmgfw\n")
            (base / "boot.wim").write_bytes(bytes((i * 37 + 11) & 0xFF for i in range(10000)))
            subprocess.run([str(MTOOLS / "mcopy"), "-i", str(image), str(base / "boot.efi"),
                            "::/EFI/BOOT/BOOTAA64.EFI"], check=True, env=env, capture_output=True)
            subprocess.run([str(MTOOLS / "mcopy"), "-i", str(image), str(base / "boot.wim"),
                            "::/SOURCES/BOOT.WIM"], check=True, env=env, capture_output=True)
            for index in range(100):
                path = base / f"file{index}.txt"
                path.write_bytes(bytes([index]) * 512)
                subprocess.run([str(MTOOLS / "mcopy"), "-i", str(image), str(path),
                                f"::/LONGNAME{index:03d}.TXT"], check=True, env=env,
                               capture_output=True)
            (base / "very-long.bin").write_bytes(b"long-name-content")
            subprocess.run([str(MTOOLS / "mcopy"), "-i", str(image), str(base / "very-long.bin"),
                            "::/VERY LONG BOOT FILE NAME.TXT"], check=True, env=env,
                           capture_output=True)
            subprocess.run(["/usr/sbin/fsck.fat", "-n", str(image)], check=True,
                           capture_output=True)

            executable = base / "test_fat32"
            build = subprocess.run(
                ["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-DRAW_USB_HOST",
                 "-DOPENBOOT_HOST_TEST", "-D_FILE_OFFSET_BITS=64", "-Iopenboot/src",
                 "openboot/src/openboot_fat32.c", "efi/tests/test_fat32.c", "-o", str(executable)],
                cwd=ROOT, capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stderr + build.stdout)
            run = subprocess.run([str(executable), str(image)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr + run.stdout)
            self.assertIn("FAT32 LFN and cluster-chain tests OK", run.stdout)

            protocol_executable = base / "test_uefi_fat32"
            build = subprocess.run(
                ["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-DRAW_USB_HOST",
                 "-DOPENBOOT_HOST_TEST", "-D_FILE_OFFSET_BITS=64", "-Iefi/include", "-Iopenboot/src",
                 "openboot/src/openboot_udf.c", "openboot/src/openboot_fat32.c",
                 "openboot/src/openboot_exfat.c", "openboot/src/openboot_ntfs.c",
                 "openboot/src/openboot_uefi_storage.c", "efi/tests/test_uefi_fat32_storage.c",
                 "-o", str(protocol_executable)],
                cwd=ROOT, capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stderr + build.stdout)
            run = subprocess.run([str(protocol_executable), str(image)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr + run.stdout)
            self.assertIn("UEFI FAT32 SimpleFileSystem tests OK", run.stdout)

            malformed_executable = base / "test_fat32_malformed"
            build = subprocess.run(
                ["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-DRAW_USB_HOST",
                 "-DOPENBOOT_HOST_TEST", "-D_FILE_OFFSET_BITS=64", "-Iopenboot/src",
                 "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                 "openboot/src/openboot_fat32.c", "efi/tests/test_fat32_malformed.c",
                 "-o", str(malformed_executable)],
                cwd=ROOT, capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stderr + build.stdout)

            original = image.read_bytes()
            group = []
            target_group = None
            lfn_offsets = (1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30)
            def lfn_fragment(record):
                return b"".join(record[offset:offset + 2] for offset in lfn_offsets).decode(
                    "utf-16le", "ignore")
            for offset in range(0, len(original), 32):
                if original[offset + 11] == 0x0F:
                    group.append(offset)
                else:
                    if group and any("VERY LONG" in lfn_fragment(original[item:item + 32])
                                     for item in group):
                        target_group = group
                        break
                    group = []
            self.assertIsNotNone(target_group)
            variants = {}
            wrong_checksum = bytearray(original)
            wrong_checksum[target_group[0] + 13] ^= 0xFF
            variants["wrong-checksum"] = wrong_checksum
            missing_middle = bytearray(original)
            missing_middle[target_group[len(target_group) // 2]] = 0xE5
            variants["missing-middle"] = missing_middle
            out_of_order = bytearray(original)
            first, second = target_group[:2]
            out_of_order[first:first + 32], out_of_order[second:second + 32] = \
                original[second:second + 32], original[first:first + 32]
            variants["out-of-order"] = out_of_order
            deleted = bytearray(original)
            for item in target_group:
                deleted[item] = 0xE5
            variants["deleted"] = deleted
            for name, contents in variants.items():
                variant = base / f"{name}.img"
                variant.write_bytes(contents)
                run = subprocess.run([str(malformed_executable), str(variant), "lfn"],
                                     capture_output=True, text=True, timeout=10)
                self.assertEqual(run.returncode, 0, name + run.stderr + run.stdout)

            for mode in ("cycle", "capacity"):
                run = subprocess.run([str(malformed_executable), str(image), mode],
                                     capture_output=True, text=True, timeout=10)
                self.assertEqual(run.returncode, 0, mode + run.stderr + run.stdout)


class Fat32ConformanceTest(unittest.TestCase):
    """Same suite the exFAT/NTFS readers pass, on a FAT32 volume (also guards read amplification)."""

    def test_shared_conformance_and_linear_chain_reads(self):
        import fsimg
        with tempfile.TemporaryDirectory() as temporary:
            base = Path(temporary)
            image = fsimg.make_fat32_standard(
                base / "conf.img", 32 * 1024 * 1024,
                extra={"LIN_A.BIN": bytes((i * 11 + 3) & 0xFF for i in range(600000))})
            for label, sanitize in (("clang", False), ("asan", True)):
                executable = fsimg.build_host_test(
                    base / f"conf_{label}",
                    ["openboot/src/openboot_fat32.c", "efi/tests/test_fat32_conformance.c"],
                    sanitize=sanitize)
                run = subprocess.run([str(executable), str(image)], capture_output=True, text=True,
                                     timeout=300)
                self.assertEqual(run.returncode, 0, f"{label}: {run.stderr}{run.stdout}")
                self.assertIn("FAT32 conformance tests OK", run.stdout)


if __name__ == "__main__":
    unittest.main()
