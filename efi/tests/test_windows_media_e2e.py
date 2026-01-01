#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""End to end on REAL Windows media: the Windows 11 ARM64 ISO fixture, laid out the way Rufus lays
out an NTFS/exFAT + UEFI stick (big data partition with the ISO tree + tiny FAT shim), then read
back through the loader's own discovery code and the UEFI File protocol in 1 MiB requests.
Every file's SHA-256 must equal the original's, including the multi-GiB install.wim (> 4 GiB).

Heavy (writes ~9 GiB per image; needs RAM-backed /tmp headroom): opt in with OPENBOOT_E2E=1.
"""

import hashlib
import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import fsimg  # noqa: E402

ROOT = fsimg.ROOT
ISO = Path(os.environ.get("OPENBOOT_TEST_ISO",
                          ROOT / "windows-arm64.iso"))
NTFS_C = os.environ.get("OPENBOOT_NTFS_C", "openboot/src/openboot_ntfs.c")
FILES = ["efi/boot/bootaa64.efi", "efi/microsoft/boot/bcd", "sources/setup.exe",
         "sources/boot.wim", "sources/install.wim"]
SOURCES = ["openboot/src/openboot_boot_media.c", "openboot/src/openboot_disk.c",
           "openboot/src/openboot_gpt.c", "openboot/src/openboot_uefi_storage.c",
           "openboot/src/openboot_udf.c", "openboot/src/openboot_fat32.c",
           "openboot/src/openboot_exfat.c", NTFS_C, "efi/tests/test_file_hash.c"]
GIB = 1 << 30


def sha256(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        while True:
            block = handle.read(8 << 20)
            if not block:
                return digest.hexdigest()
            digest.update(block)


@unittest.skipUnless(os.environ.get("OPENBOOT_E2E") == "1",
                     "heavy end-to-end test: set OPENBOOT_E2E=1 (needs the Windows ISO fixture)")
class WindowsMediaTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        fsimg.require(cls, fsimg.exfat_available, "exFAT")
        assert ISO.exists(), f"Windows ISO fixture missing: {ISO}"
        cls.temporary = tempfile.TemporaryDirectory()
        cls.base = Path(cls.temporary.name)
        cls.dump = fsimg.build_host_test(cls.base / "udf_dump",
                                         ["openboot/src/openboot_udf.c", "efi/tests/udf_dump.c"])
        # Expected digests are computed streaming straight from the ISO (nothing written to disk):
        # tmpfs headroom is the scarce resource here.
        cls.expected = {}
        for name in FILES:
            digest = hashlib.sha256()
            size = 0
            process = subprocess.Popen([str(cls.dump), str(ISO), "/" + name], stdout=subprocess.PIPE)
            while True:
                block = process.stdout.read(8 << 20)
                if not block:
                    break
                digest.update(block)
                size += len(block)
            process.stdout.close()
            assert process.wait() == 0, name
            cls.expected[name] = (size, digest.hexdigest())
        cls.hasher = fsimg.build_host_test(cls.base / "hash", SOURCES, optimize=True)

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def read_back(self, disk, sector, label):
        run = subprocess.run([str(self.hasher), str(disk), str(sector), *FILES],
                             capture_output=True, text=True, timeout=3600)
        self.assertEqual(run.returncode, 0, f"{label}: {run.stderr}{run.stdout}")
        seen = {}
        for line in run.stdout.splitlines():
            fields = line.split()
            if len(fields) == 3 and fields[0] in FILES:
                seen[fields[0]] = (int(fields[1]), fields[2])
        for name in FILES:  # visible evidence: size and digest as read through the loader vs the ISO
            print(f"  {label}: {name:28s} {seen.get(name, ('-', '-'))[0]:>12} bytes  "
                  f"{seen.get(name, ('-', '-'))[1][:16]}…  "
                  f"{'== ISO' if seen.get(name) == self.expected[name] else '!= ISO'}")
        self.assertEqual(seen, self.expected, label)
        moved = int(re.search(r"device transfers: (\d+)", run.stderr).group(1))
        total = sum(size for size, _ in self.expected.values())
        # whole-disk reads in <= 16 KiB transfers: never one block per transfer
        self.assertLess(moved, total // 16384 * 1.5 + 50000, f"{label}: {moved} transfers")
        return run.stdout

    def extract(self, destination):
        """Unpack the media files into *destination*; callers delete the tree as soon as the image
        is built so the peak stays at (tree + image) or (image + disk), never all three."""
        for name in FILES:
            target = destination / name
            target.parent.mkdir(parents=True, exist_ok=True)
            with open(target, "wb") as out:
                subprocess.run([str(self.dump), str(ISO), "/" + name], stdout=out, check=True)

    def shim(self, name):
        return fsimg.make_fat(self.base / f"{name}-shim.img", 2 << 20, 12,
                              fsimg.loader_files("UEFI:NTFS-SHIM"))

    def test_rufus_exfat_mbr(self):
        tree = self.base / "tree-exfat"

        def populate(w):
            self.extract(tree)
            for directory in ("efi", "efi/boot", "efi/microsoft", "efi/microsoft/boot", "sources"):
                w.mkdir(directory)
            for name in FILES:
                w.write_file_stream(name, tree / name)
                (tree / name).unlink()  # keep the peak down: this copy is in the image now
        data = fsimg.make_exfat(self.base / "data-exfat.img", 9 * GIB, writer=populate,
                                cluster=128 * 1024)
        disk, _ = fsimg.build_disk(self.base / "exfat.disk",
                                   [{"image": data, "mbr": 0x07, "gpt": fsimg.GPT_BASIC_DATA},
                                    {"image": self.shim("exfat"), "mbr": 0xEF, "gpt": fsimg.GPT_ESP}],
                                   "mbr")
        data.unlink()
        out = self.read_back(disk, 512, "exFAT/MBR")
        self.assertIn("partition=1 kind=3", out)  # the big exFAT partition, not the shim
        disk.unlink()

    def test_rufus_ntfs_gpt(self):
        def populate(root):
            self.extract(root)  # libntfs-3g copies from this staging dir, which is then removed
        data = fsimg.make_ntfs(self.base / "data-ntfs.img", 9 * GIB, writer=populate)
        disk, _ = fsimg.build_disk(self.base / "ntfs.disk",
                                   [{"image": data, "mbr": 0x07, "gpt": fsimg.GPT_BASIC_DATA},
                                    {"image": self.shim("ntfs"), "mbr": 0xEF, "gpt": fsimg.GPT_ESP}],
                                   "gpt")
        data.unlink()
        out = self.read_back(disk, 512, "NTFS/GPT")
        self.assertIn("partition=1 kind=4", out)
        disk.unlink()


if __name__ == "__main__":
    unittest.main()
