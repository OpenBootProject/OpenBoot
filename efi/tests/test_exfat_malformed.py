#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Hostile exFAT images: targeted metadata corruption and deterministic fuzzing (ASan+UBSan)."""

import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import fsimg  # noqa: E402
from exfat_writer import ExfatWriter  # noqa: E402

SOURCES = ["openboot/src/openboot_exfat.c", "efi/tests/test_exfat_malformed.c"]
MIB = 1024 * 1024


class Image:
    """A mutable copy of a valid exFAT image with helpers to locate and rewrite entry sets."""

    def __init__(self, path):
        self.data = bytearray(Path(path).read_bytes())
        vbr = self.data
        self.bps = 1 << vbr[108]
        self.cs = self.bps << vbr[109]
        self.fat_off = struct.unpack_from("<I", vbr, 80)[0] * self.bps
        self.heap_off = struct.unpack_from("<I", vbr, 88)[0] * self.bps

    def primary(self, name):
        """Offset of the 0x85 entry of the set holding *name* (names up to 15 characters)."""
        needle = name.encode("utf-16-le")
        position = self.data.find(needle)
        assert position > 0 and len(needle) <= 30, name
        primary = position - 2 - 64
        assert self.data[primary] == 0x85 and self.data[position - 2] == 0xC1, name
        return primary

    def seal(self, primary):
        count = self.data[primary + 1] + 1
        chunk = bytes(self.data[primary:primary + 32 * count])
        struct.pack_into("<H", self.data, primary + 2, ExfatWriter._set_checksum(chunk))

    def stream(self, name):
        return self.primary(name) + 32

    def save(self, path):
        Path(path).write_bytes(self.data)
        return path


class ExfatMalformedTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        fsimg.require(cls, fsimg.exfat_available, "exFAT")
        cls.temporary = tempfile.TemporaryDirectory()
        cls.base = Path(cls.temporary.name)
        cls.good = fsimg.make_exfat(cls.base / "good.img", 8 * MIB, cluster=512, sector=512)
        cls.exe = fsimg.build_host_test(cls.base / "malformed", SOURCES, sanitize=True)

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def run_expect(self, image, *tokens):
        path = self.base / "mutated.img"
        image.save(path)
        run = subprocess.run([str(self.exe), str(path), "expect", *tokens], capture_output=True,
                             text=True, timeout=120)
        self.assertEqual(run.returncode, 0, f"{tokens}: {run.stderr}{run.stdout}")

    def mutated(self):
        return Image(self.good)

    # --- entry-set integrity: a set is only trusted if its checksum verifies -----------
    def test_bad_set_checksum_hides_only_that_file(self):
        image = self.mutated()
        image.data[image.primary("small.txt") + 2] ^= 0xFF
        self.run_expect(image, "mount:OK", "lookup:/small.txt:NOT_FOUND", "lookup:/EMPTY.TXT:OK",
                        "lookup:/EFI/BOOT/BOOTAA64.EFI:OK")

    def test_corrupted_name_with_stale_checksum_is_not_matched(self):
        image = self.mutated()
        position = image.data.find("small.txt".encode("utf-16-le"))
        image.data[position] = ord("x")  # name edited without re-sealing: checksum no longer matches
        self.run_expect(image, "mount:OK", "lookup:/small.txt:NOT_FOUND", "lookup:/xmall.txt:NOT_FOUND")

    def test_deleted_entry_is_invisible(self):
        image = self.mutated()
        image.data[image.primary("small.txt")] = 0x05  # InUse bit cleared
        self.run_expect(image, "mount:OK", "lookup:/small.txt:NOT_FOUND", "lookup:/EMPTY.TXT:OK")

    def test_zero_length_name_is_ignored(self):
        image = self.mutated()
        stream = image.stream("small.txt")
        image.data[stream + 3] = 0
        image.seal(stream - 32)
        self.run_expect(image, "mount:OK", "lookup:/small.txt:NOT_FOUND")

    # --- sane checksum, insane contents -------------------------------------------------
    def test_first_cluster_out_of_range(self):
        image = self.mutated()
        stream = image.stream("small.txt")
        struct.pack_into("<I", image.data, stream + 20, 0xFFFF0000)
        image.seal(stream - 32)
        self.run_expect(image, "mount:OK", "lookup:/small.txt:FORMAT")

    def test_valid_length_beyond_data_length(self):
        image = self.mutated()
        stream = image.stream("small.txt")
        struct.pack_into("<Q", image.data, stream + 8, 4096)
        image.seal(stream - 32)
        self.run_expect(image, "mount:OK", "lookup:/small.txt:FORMAT")

    def test_contiguous_run_that_leaves_the_volume(self):
        image = self.mutated()
        stream = image.stream("small.txt")
        struct.pack_into("<Q", image.data, stream + 24, 1 << 40)
        struct.pack_into("<Q", image.data, stream + 8, 1 << 40)
        image.seal(stream - 32)
        self.run_expect(image, "mount:OK", "lookup:/small.txt:FORMAT")

    def test_chained_file_with_empty_fat_entries(self):
        # BOOT.WIM is contiguous with no FAT entries; claiming it is chained must not be followed
        image = self.mutated()
        stream = image.stream("BOOT.WIM")
        image.data[stream + 1] &= ~0x02
        image.seal(stream - 32)
        self.run_expect(image, "mount:OK", "lookup:/SOURCES/BOOT.WIM:OK", "read:/SOURCES/BOOT.WIM:ERR")

    def test_fat_cycle_terminates(self):
        image = self.mutated()
        stream = image.stream("FRAG_A.BIN")
        first = struct.unpack_from("<I", image.data, stream + 20)[0]
        struct.pack_into("<I", image.data, image.fat_off + 4 * first, first)  # self-loop
        self.run_expect(image, "mount:OK", "read:/FRAG_A.BIN:ANY")

    def test_fat_entry_pointing_outside_the_volume(self):
        for label, value in (("beyond heap", 0x00FFFFF0), ("reserved 1", 1),
                             ("bad cluster mark", 0xFFFFFFF7)):
            with self.subTest(label):
                image = self.mutated()
                stream = image.stream("FRAG_A.BIN")
                first = struct.unpack_from("<I", image.data, stream + 20)[0]
                struct.pack_into("<I", image.data, image.fat_off + 4 * first, value)
                # a 16-byte read inside the poisoned cluster never consults the FAT again, so only
                # the entry validation itself can say FORMAT (otherwise the device read fails: IO)
                self.run_expect(image, "mount:OK", "read:/FRAG_A.BIN:FORMAT",
                                "readat:/FRAG_A.BIN:512:FORMAT")

    def test_absurd_file_size_on_a_looping_chain_does_not_spin(self):
        # data/valid length 2**46 on a chain that loops: index arithmetic must be bounded by the
        # volume, not by the claimed size, or this walks ~2**37 FAT entries
        image = self.mutated()
        stream = image.stream("FRAG_A.BIN")
        first = struct.unpack_from("<I", image.data, stream + 20)[0]
        struct.pack_into("<I", image.data, image.fat_off + 4 * first, first)
        struct.pack_into("<Q", image.data, stream + 8, 1 << 46)
        struct.pack_into("<Q", image.data, stream + 24, 1 << 46)
        image.seal(stream - 32)
        self.run_expect(image, "mount:OK", f"readat:/FRAG_A.BIN:{(1 << 46) - 4096}:FORMAT")

    def test_root_directory_fat_cycle_terminates(self):
        image = self.mutated()
        root = struct.unpack_from("<I", image.data, 96)[0]
        struct.pack_into("<I", image.data, image.fat_off + 4 * root, root)
        self.run_expect(image, "mount:OK", "lookup:/definitely-not-here:NOT_FOUND")

    # --- boot sector ---------------------------------------------------------------------
    def test_boot_sector_validation(self):
        cases = {
            "sector shift 13": (lambda d: d.__setitem__(108, 13), "FORMAT"),
            "sector shift 8": (lambda d: d.__setitem__(108, 8), "FORMAT"),
            "cluster shift too big": (lambda d: d.__setitem__(109, 17), "FORMAT"),
            "three FATs": (lambda d: d.__setitem__(110, 3), "FORMAT"),
            "zero FATs": (lambda d: d.__setitem__(110, 0), "FORMAT"),
            "major revision 2": (lambda d: struct.pack_into("<H", d, 104, 0x0200), "UNSUPPORTED"),
            "MustBeZero polluted": (lambda d: d.__setitem__(20, 1), "FORMAT"),
            "no boot signature": (lambda d: d.__setitem__(510, 0), "FORMAT"),
            "root cluster 0": (lambda d: struct.pack_into("<I", d, 96, 0), "FORMAT"),
            "root cluster 1": (lambda d: struct.pack_into("<I", d, 96, 1), "FORMAT"),
            "root beyond heap": (lambda d: struct.pack_into("<I", d, 96, 0xFFFFFFF0), "FORMAT"),
            "zero clusters": (lambda d: struct.pack_into("<I", d, 92, 0), "FORMAT"),
            "huge cluster count": (lambda d: struct.pack_into("<I", d, 92, 0xFFFFFFFF), "FORMAT"),
            "heap beyond volume": (lambda d: struct.pack_into("<I", d, 88, 0x7FFFFFFF), "FORMAT"),
            "FAT too short": (lambda d: struct.pack_into("<I", d, 84, 1), "FORMAT"),
            "FAT inside boot region": (lambda d: struct.pack_into("<I", d, 80, 2), "FORMAT"),
            "volume length overflow": (lambda d: struct.pack_into("<Q", d, 72, 1 << 63), "FORMAT"),
            "not exFAT name": (lambda d: d.__setitem__(3, ord("N")), "FORMAT"),
        }
        for label, (mutate, expected) in cases.items():
            with self.subTest(label):
                image = self.mutated()
                mutate(image.data)
                self.run_expect(image, f"mount:{expected}")

    def test_fuzzed_metadata_never_crashes_or_hangs(self):
        run = subprocess.run([str(self.exe), str(self.good), "fuzz", "4000"], capture_output=True,
                             text=True, timeout=900)
        self.assertEqual(run.returncode, 0, run.stderr + run.stdout)
        self.assertIn("survived 4000", run.stdout)


if __name__ == "__main__":
    unittest.main()
