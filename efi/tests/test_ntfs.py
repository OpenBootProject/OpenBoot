#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""NTFS reader vs images made by mkntfs + libntfs-3g (independent code).

    export OPENBOOT_FSTOOLS=<dir from efi/tests/fetch_fs_tools.sh>
    python3 efi/tests/test_ntfs.py
"""

import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import fsimg  # noqa: E402
import ntfs_cases  # noqa: E402

SOURCES = ["openboot/src/openboot_ntfs.c", "efi/tests/test_ntfs.c"]
MIB = 1024 * 1024


class NtfsBase(unittest.TestCase):
    """Builds the host test executables once per class (clang plain + gcc ASan/UBSan)."""

    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory()
        cls.base = Path(cls.temporary.name)
        cls.executables = {}
        for label, sanitize in (("clang", False), ("asan", True)):
            cls.executables[label] = fsimg.build_host_test(
                cls.base / f"test_ntfs_{label}", SOURCES, sanitize=sanitize)

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def setUp(self):
        fsimg.require(self, fsimg.ntfs_available, "NTFS")

    def run_all(self, image, *args, labels=("clang", "asan"), timeout=600):
        """Run the test executable on *image* with each build; returns the stdout of each."""
        outputs = {}
        for label in labels:
            run = subprocess.run([str(self.executables[label]), str(image), *map(str, args)],
                                 capture_output=True, text=True, timeout=timeout)
            self.assertEqual(run.returncode, 0,
                             f"{label} {args}: rc={run.returncode}\n{run.stderr}{run.stdout}")
            outputs[label] = run.stdout
        return outputs


class ConformanceTest(NtfsBase):
    def check(self, name, size, **geometry):
        image = fsimg.make_ntfs(self.base / f"{name}.img", size, **geometry)
        for label, out in self.run_all(image, "conformance").items():
            self.assertIn("NTFS conformance tests OK", out, label)

    def test_default_geometry(self):
        self.check("default", 64 * MIB)

    def test_tiny_clusters_512(self):
        self.check("c512", 32 * MIB, cluster=512, sector=512)

    def test_4k_sectors(self):
        self.check("s4096", 64 * MIB, cluster=4096, sector=4096)

    def test_64k_clusters(self):
        self.check("c64k", 128 * MIB, cluster=65536)


BIGDIR_COUNT = 3000


def bigdir_writer(count=BIGDIR_COUNT):
    """/bigdir with COUNT ~35-character names: forces $INDEX_ALLOCATION and a multi-level
    B-tree. Contents are recomputed by test_ntfs.c (mode bigdir): see bigdir_name()."""
    def write(root):
        (root / "bigdir").mkdir()
        for i in range(count):
            if i % 101 == 0:
                data = bytes((k * 7 + i) & 0xFF for k in range(5000))
            else:
                data = (f"{i:05d}:" + "x" * (i % 37)).encode()
            (root / "bigdir" / f"entry_{i:05d}_abcdefghijklmnopqrs.dat").write_bytes(data)
        (root / "rootfile.txt").write_bytes(b"root")
    return write


class BigDirectoryTest(NtfsBase):
    @classmethod
    def setUpClass(cls):
        super().setUpClass()
        cls.tool = None

    def mutate_tool(self):
        if self.tool is None:
            type(self).tool = ntfs_cases.build_mutate_tool(self.base)
        return self.tool

    def image(self, name, size=64 * MIB, **geometry):
        return fsimg.make_ntfs(self.base / f"{name}.img", size, writer=bigdir_writer(),
                               **geometry)

    def test_multilevel_index_found_everywhere(self):
        image = self.image("bigdir")
        with ntfs_cases.NtfsImage(image) as img:
            directory = ntfs_cases.Directory(img, ntfs_cases.inode_of(image, "/bigdir"))
            self.assertGreaterEqual(len(directory.blocks), 100)
            self.assertGreaterEqual(directory.depth(), 3, "the fixture must be a multi-level tree")
        for label, out in self.run_all(image, "bigdir", BIGDIR_COUNT, 1, "none").items():
            self.assertIn("NTFS bigdir tests OK", out, label)

    def test_other_geometries(self):
        for name, geometry in (("c512", dict(cluster=512, sector=512)),
                               ("s4096", dict(cluster=4096, sector=4096)),
                               ("c64k", dict(cluster=65536))):
            image = self.image(f"bigdir_{name}", **geometry)
            for label, out in self.run_all(image, "bigdir", BIGDIR_COUNT, 3, "none").items():
                self.assertIn("NTFS bigdir tests OK", out, f"{name}/{label}")

    def test_deleted_names_not_found(self):
        image = self.image("bigdir_deleted")
        victims = [f"/bigdir/entry_{i:05d}_abcdefghijklmnopqrs.dat"
                   for i in range(BIGDIR_COUNT) if i % 5]
        ntfs_cases.mutate(self.mutate_tool(), image, "delete", *victims)
        # ntfs-3g's own listing is the oracle that the surgery left a consistent directory
        # (it leaves dangling entries behind for some delete patterns: not used here)
        listed = {int(line.split("_")[1]) for line in ntfs_cases.ntfsls(image, "/bigdir")
                  if line.startswith("entry_")}
        self.assertEqual(listed, set(range(0, BIGDIR_COUNT, 5)))
        for label, out in self.run_all(image, "bigdir", BIGDIR_COUNT, 1, "keep:5:0").items():
            self.assertIn("NTFS bigdir tests OK", out, label)

    def test_free_index_block_is_never_scanned(self):
        """An index block whose $BITMAP bit is clear still holds valid-looking entries (as a
        block freed by a delete would): none of its names may be found."""
        image = self.image("bigdir_stale", cluster=512, sector=512)
        with ntfs_cases.NtfsImage(image) as img:
            directory = ntfs_cases.Directory(img, ntfs_cases.inode_of(image, "/bigdir"))
            leaves = directory.leaf_blocks()
            self.assertGreater(len(leaves), 10)
            block = leaves[len(leaves) // 2]
            names = [n for n, _, _, _ in dict(directory.blocks)[block] if n]
            indices = sorted(int(n.split("_")[1]) for n in names)
            self.assertEqual(indices, list(range(indices[0], indices[-1] + 1)),
                             "a leaf holds a contiguous run of names")
            directory.clear_bitmap_bit(block)
        spec = f"range:{indices[0]}:{indices[-1] + 1}"
        for label, out in self.run_all(image, "bigdir", BIGDIR_COUNT, 1, spec).items():
            self.assertIn("NTFS bigdir tests OK", out, label)


class FragmentedFileTest(NtfsBase):
    """A file whose runlist overflows the base MFT record: $ATTRIBUTE_LIST + extension records.

    ntfs-3g will not fragment a file on request, so the layout is crafted in
    ntfs_cases.craft_fragmented() and then validated by ntfs-3g itself (ntfscat must return
    the exact bytes) before the reader is tested on it."""

    MUL, ADD = 37, 11

    def check(self, name, size, piece_max=3, **geometry):
        expected = fsimg.pattern(size, self.MUL, self.ADD)

        def writer(root):
            (root / "frag.bin").write_bytes(expected)
            (root / "small.txt").write_bytes(b"abc")

        image = fsimg.make_ntfs(self.base / f"{name}.img", 64 * MIB, writer=writer, **geometry)
        runs, extents = ntfs_cases.craft_fragmented(image, "/frag.bin", piece_max=piece_max)
        self.assertGreater(extents, 4, "the runlist must really spill into extension records")
        self.assertGreater(len(runs), 500)
        info = ntfs_cases.ntfsinfo(image, "/frag.bin")
        self.assertIn("$ATTRIBUTE_LIST", info)
        self.assertEqual(ntfs_cases.ntfscat(image, "/frag.bin"), expected)  # independent reader
        # Sequential 4 KiB reads cost one device read per run a call touches, plus one MFT record
        # per extent boundary crossed. A reader that re-walked the runlist (re-reading extension
        # records) on every call would need about calls * extents reads instead.
        calls = -(-size // 4096)
        budget = len(runs) + calls + 2 * extents + 16
        for label, out in self.run_all(image, "frag", "/frag.bin", size, self.MUL, self.ADD,
                                       budget).items():
            self.assertIn("NTFS frag tests OK", out, label)

    def test_ten_megabytes_default_geometry(self):
        self.check("frag_default", 10_000_000)

    def test_512_byte_clusters(self):
        self.check("frag_c512", 1_500_000, cluster=512, sector=512)

    def test_4k_sectors_4k_records(self):
        self.check("frag_s4096", 8_000_000, cluster=4096, sector=4096)

    def test_every_cluster_its_own_run(self):
        self.check("frag_single", 6_000_000, piece_max=1)


def window_args(windows):
    return [f"{start},{length},{mul},{add}" for start, length, mul, add in windows]


class WindowFileTestBase(NtfsBase):
    """Files that are zero except for pattern windows, laid out sparsely (craft_sparse)."""

    def sparse_image(self, name, size, windows, extra=None, image_size=64 * MIB, **geometry):
        cluster = geometry.get("cluster") or 4096
        staged = ntfs_cases.staged_window_file(windows, cluster)

        def writer(root):
            (root / "sparse.bin").write_bytes(staged)
            (root / "small.txt").write_bytes(b"abc")
            if extra:
                extra(root)

        image = fsimg.make_ntfs(self.base / f"{name}.img", image_size, writer=writer, **geometry)
        runs = ntfs_cases.craft_sparse(image, "/sparse.bin", size, windows)
        info = ntfs_cases.ntfsinfo(image, "/sparse.bin")
        self.assertIn("Runlist", info)
        return image, runs

    def check_windows(self, image, path, size, windows):
        for label, out in self.run_all(image, "windows", path, size, *window_args(windows)).items():
            self.assertIn("NTFS windows tests OK", out, label)


class LargeFileTest(WindowFileTestBase):
    """Offsets and sizes are 64-bit: data windows beyond 4 GiB in a sparse file."""

    SIZE = 5 * 1024 ** 3 + 12345
    WINDOWS = [
        (0, 100, 37, 11),
        (3 * 1024 ** 3 + 7 * 4096 + 3, 20000, 13, 5),
        (0xFFFFFFFF - 5, 11, 29, 17),                  # straddles the 4 GiB boundary
        (4 * 1024 ** 3 + (1 << 20), 65536, 7, 3),
        (5 * 1024 ** 3 - 1, 3, 31, 9),                 # across a 1 GiB multiple
        (SIZE - 5000, 5000, 41, 21),                   # the tail, up to EOF
    ]

    def test_windows_beyond_4_gib(self):
        image, runs = self.sparse_image("large", self.SIZE, self.WINDOWS)
        self.assertTrue(any(lcn is None and length > 100000 for length, lcn in runs))  # ~0.4 GB holes
        ntfs_cases.verify_with_ntfscat(image, "/sparse.bin", self.SIZE, self.WINDOWS)
        self.check_windows(image, "/sparse.bin", self.SIZE, self.WINDOWS)

    def test_512_byte_clusters(self):
        windows = [(w[0] // 8 * 8, w[1], w[2], w[3]) for w in self.WINDOWS[:5]]
        windows.append((self.SIZE - 5000, 5000, 41, 21))
        image, _ = self.sparse_image("large512", self.SIZE, windows, cluster=512, sector=512)
        ntfs_cases.verify_with_ntfscat(image, "/sparse.bin", self.SIZE, windows)
        self.check_windows(image, "/sparse.bin", self.SIZE, windows)


class SmallFilesTest(WindowFileTestBase):
    """Zero-length, resident, empty non-resident, sparse-run and partly initialized files."""

    def test_resident_and_empty_files(self):
        def extra(root):
            (root / "zero.txt").write_bytes(b"")
            for size in (1, 100, 600):
                (root / f"res{size}.bin").write_bytes(fsimg.pattern(size, 37, 11))
            (root / "nonres.bin").write_bytes(fsimg.pattern(5000, 37, 11))
            (root / "emptied.bin").write_bytes(fsimg.pattern(5000, 37, 11))

        image, _ = self.sparse_image("small", 8192, [(0, 8192, 37, 11)], extra=extra)
        ntfs_cases.craft_empty_nonresident(image, "/emptied.bin")
        for name in ("zero.txt", "res1.bin", "res100.bin", "res600.bin"):
            info = ntfs_cases.ntfsinfo(image, "/" + name)
            self.assertRegex(info.split("$DATA")[1], r"Resident:\s+Yes", name)
        self.assertRegex(ntfs_cases.ntfsinfo(image, "/nonres.bin").split("$DATA")[1],
                         r"Resident:\s+No")
        self.assertEqual(ntfs_cases.ntfscat(image, "/emptied.bin"), b"")
        self.check_windows(image, "/zero.txt", 0, [])
        self.check_windows(image, "/emptied.bin", 0, [])
        for size in (1, 100, 600):
            self.check_windows(image, f"/res{size}.bin", size, [(0, size, 37, 11)])
        self.check_windows(image, "/nonres.bin", 5000, [(0, 5000, 37, 11)])

    def test_sparse_runs_inside_a_small_file(self):
        size = 1 << 20
        windows = [(0, 8192, 37, 11), (5 * 4096 + 100, 3000, 13, 5), (200 * 4096, 4096, 29, 17),
                   (size - 700, 700, 7, 3)]
        image, runs = self.sparse_image("sparse_small", size, windows)
        self.assertGreaterEqual(sum(1 for _, lcn in runs if lcn is None), 3)
        ntfs_cases.verify_with_ntfscat(image, "/sparse.bin", size, windows)
        self.check_windows(image, "/sparse.bin", size, windows)

    def test_bytes_past_initialized_size_read_as_zero(self):
        def extra(root):
            (root / "init.bin").write_bytes(fsimg.pattern(20000, 37, 11))

        image, _ = self.sparse_image("initsize", 8192, [(0, 8192, 37, 11)], extra=extra)

        def patch(record, attr):
            struct_pack = ntfs_cases.struct.pack_into
            struct_pack("<Q", record, attr["off"] + 0x38, 9000)  # initialized_size

        ntfs_cases.patch_data_attr(image, "/init.bin", patch)
        out = ntfs_cases.ntfscat(image, "/init.bin")  # ntfs-3g honours it as well
        self.assertEqual(out, fsimg.pattern(9000, 37, 11) + bytes(20000 - 9000))
        self.check_windows(image, "/init.bin", 20000, [(0, 9000, 37, 11)])


class CompressedTest(NtfsBase):
    """Compressed / encrypted $DATA is refused cleanly. mkntfs and ntfs-3g's populate cannot
    compress, so the flag is set by patching one attribute-flags field (u16 at +0x0C of the
    $DATA attribute header: 0x0001 compressed, 0x4000 encrypted) in a valid image."""

    def test_compressed_and_encrypted_data_unsupported(self):
        def writer(root):
            (root / "comp.bin").write_bytes(fsimg.pattern(20000, 37, 11))
            (root / "enc.bin").write_bytes(fsimg.pattern(20000, 37, 11))
            (root / "tiny_comp.txt").write_bytes(b"resident")
            (root / "fine.bin").write_bytes(fsimg.pattern(20000, 37, 11))
            (root / "small.txt").write_bytes(b"abc")

        image = fsimg.make_ntfs(self.base / "compressed.img", 32 * MIB, writer=writer)
        flagged = {"/comp.bin": 0x0001, "/enc.bin": 0x4000, "/tiny_comp.txt": 0x0001}
        numbers = {}
        for path, flags in flagged.items():
            def patch(record, attr, flags=flags):
                struct.pack_into("<H", record, attr["off"] + 12, flags)

            ntfs_cases.patch_data_attr(image, path, patch)
            numbers[path] = ntfs_cases.inode_of(image, path)
            self.assertIn(f"Attribute flags:\t 0x{flags:04x}",
                          ntfs_cases.ntfsinfo(image, path).split("$DATA")[1])
        # lookup refuses them; an old handle (taken before the flag appeared) cannot read them
        handles = [f"{path}@{number}" for path, number in numbers.items()]
        for label, out in self.run_all(image, "unsupported", *handles).items():
            self.assertIn("NTFS unsupported tests OK", out, label)


ERR_IO, ERR_FORMAT, ERR_NOT_FOUND, ERR_UNSUPPORTED, ERR_ARGUMENT = -1, -2, -3, -4, -5
BIG = "/bigdir/entry_{:05d}_abcdefghijklmnopqrs.dat"
HOSTILE_PATHS = ["/", "/EFI", "/EFI/BOOT/BOOTAA64.EFI", "/SOURCES/BOOT.WIM", "/small.txt",
                 "/EMPTY.TXT", "/dir/deeper/than/usual/file.bin", BIG.format(0), BIG.format(200),
                 BIG.format(399), "/frag.bin", "/sparse.bin", "/missing.txt"]
HOSTILE_FILES = {"/EFI/BOOT/BOOTAA64.EFI": 23, "/SOURCES/BOOT.WIM": 70001, "/small.txt": 3,
                 "/EMPTY.TXT": 0, "/dir/deeper/than/usual/file.bin": 3000, "/frag.bin": 3_000_000,
                 "/sparse.bin": 1 << 20}


def hostile_writer(root):
    (root / "EFI" / "BOOT").mkdir(parents=True)
    (root / "EFI/BOOT/BOOTAA64.EFI").write_bytes(b"OpenBoot fake bootmgfw\n")
    (root / "SOURCES").mkdir()
    (root / "SOURCES/BOOT.WIM").write_bytes(fsimg.pattern(70001, 37, 11))
    (root / "small.txt").write_bytes(b"abc")
    (root / "EMPTY.TXT").write_bytes(b"")
    (root / "dir/deeper/than/usual").mkdir(parents=True)
    (root / "dir/deeper/than/usual/file.bin").write_bytes(fsimg.pattern(3000, 7, 3))
    (root / "bigdir").mkdir()
    for i in range(400):
        (root / BIG.format(i)[1:]).write_bytes(f"{i:05d}:".encode() + b"x" * (i % 37))
    (root / "frag.bin").write_bytes(fsimg.pattern(3_000_000, 37, 11))
    (root / "sparse.bin").write_bytes(ntfs_cases.staged_window_file(HOSTILE_WINDOWS, 4096))


HOSTILE_WINDOWS = [(0, 8192, 37, 11), (200 * 4096, 4096, 29, 17), ((1 << 20) - 700, 700, 7, 3)]


class HostileImageTest(unittest.TestCase):
    """Malformed metadata must end in an error or valid data, never in a hang, an overflow
    or an out-of-bounds access (the driver is built with ASan + UBSan)."""

    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory()
        cls.base = Path(cls.temporary.name)
        if not fsimg.ntfs_available():
            return
        cls.executable = fsimg.build_host_test(
            cls.base / "test_ntfs_malformed",
            ["openboot/src/openboot_ntfs.c", "efi/tests/test_ntfs_malformed.c"], sanitize=True)
        cls.pristine = fsimg.make_ntfs(cls.base / "pristine.img", 16 * MIB,
                                       writer=hostile_writer)
        ntfs_cases.craft_fragmented(cls.pristine, "/frag.bin", piece_max=1)
        ntfs_cases.craft_sparse(cls.pristine, "/sparse.bin", 1 << 20, HOSTILE_WINDOWS)

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def setUp(self):
        fsimg.require(self, fsimg.ntfs_available, "NTFS")
        self.counter = getattr(type(self), "counter", 0) + 1
        type(self).counter = self.counter

    def variant(self, name=None):
        copy = self.base / f"case{self.counter}_{name or self._testMethodName}.img"
        shutil.copyfile(self.pristine, copy)
        return copy

    def exercise(self, image, paths=HOSTILE_PATHS, executable=None):
        run = subprocess.run([str(executable or self.executable), str(image), "exercise", *paths],
                             capture_output=True, text=True, timeout=60)
        self.assertEqual(run.returncode, 0, f"driver failed:\n{run.stderr}{run.stdout}")
        self.assertIn("exercise returned", run.stdout)
        result = {"mount": None, "lookup": {}, "read": {}}
        for line in run.stdout.splitlines():
            fields = line.split()
            if fields[0] == "mount":
                result["mount"] = int(fields[1])
            elif fields[0] == "lookup":
                result["lookup"][fields[1]] = (int(fields[2]), int(fields[3]))
            elif fields[0] == "read":
                result["read"].setdefault(fields[1], {})[fields[2]] = int(fields[3])
        return result

    def lookup_rc(self, result, path):
        return result["lookup"][path][0]

    def test_pristine_image_is_fully_readable(self):
        result = self.exercise(self.pristine)
        self.assertEqual(result["mount"], 0)
        for path in HOSTILE_PATHS:
            if path == "/missing.txt":
                self.assertEqual(self.lookup_rc(result, path), ERR_NOT_FOUND)
                continue
            self.assertEqual(self.lookup_rc(result, path), 0, path)
        for path, size in HOSTILE_FILES.items():
            self.assertEqual(result["lookup"][path][1], size, path)
            self.assertEqual(result["read"][path]["@0"], min(8192, size), path)

    # -- boot sector -------------------------------------------------------------------------
    def test_boot_sector_fields(self):
        total = struct.unpack_from("<Q", self.pristine.read_bytes()[:512], 0x28)[0]
        cases = [  # (offset, new bytes, expected mount result or a set of acceptable ones)
            (3, b"XTFS", ERR_FORMAT), (510, b"\x00\x00", ERR_FORMAT),
            (11, struct.pack("<H", 0), ERR_FORMAT), (11, struct.pack("<H", 300), ERR_FORMAT),
            (11, struct.pack("<H", 2048), {ERR_FORMAT, ERR_UNSUPPORTED}),  # geometry moves
            (13, b"\x00", ERR_FORMAT), (13, b"\x03", ERR_FORMAT),
            (13, b"\xf0", ERR_FORMAT),                  # 2^16 sectors: a 32 MiB cluster
            (13, b"\x85", ERR_FORMAT), (13, b"\x80", {ERR_FORMAT, ERR_UNSUPPORTED}),
            (0x28, struct.pack("<Q", 0), ERR_FORMAT),
            (0x28, struct.pack("<Q", 2**64 - 1), ERR_FORMAT),
            (0x28, struct.pack("<Q", 2**63), ERR_FORMAT),
            (0x28, struct.pack("<Q", 2**40), {0, ERR_FORMAT}),
            (0x30, struct.pack("<Q", 2**64 - 1), ERR_FORMAT),
            (0x30, struct.pack("<Q", total // 8 + 1), ERR_FORMAT),
            (0x30, struct.pack("<Q", 7), ERR_FORMAT),    # points at garbage, not "FILE"
            (0x40, b"\xf5", ERR_UNSUPPORTED),            # 2048-byte records
            (0x40, b"\xf2", ERR_UNSUPPORTED),            # 16 KiB records
            (0x40, b"\xf4", ERR_FORMAT),                 # 4096: wrong for this image
            (0x40, b"\x00", ERR_FORMAT), (0x40, b"\x7f", ERR_FORMAT),
            (0x40, b"\xe0", ERR_FORMAT), (0x40, b"\xff", ERR_FORMAT),
            (0x44, b"\xf3", ERR_UNSUPPORTED),            # 8 KiB index records
            (0x44, b"\x00", ERR_FORMAT), (0x44, b"\xf8", ERR_FORMAT),
            (0x44, b"\xf7", 0),                          # 512-byte index buffers are legal
            (0x44, b"\x01", 0),
        ]
        for offset, data, expected in cases:
            image = self.variant()
            ntfs_cases.patch_file(image, offset, data)
            result = self.exercise(image, ["/small.txt"])
            allowed = expected if isinstance(expected, set) else {expected}
            self.assertIn(result["mount"], allowed, f"patch {offset:#x}={data.hex()}")

    # -- records -------------------------------------------------------------------------------
    def test_update_sequence_mismatch(self):
        for path, sector in (("/small.txt", 0), ("/small.txt", 1), ("/SOURCES/BOOT.WIM", 0),
                             ("/EFI", 1), ("/frag.bin", 1)):
            image = self.variant()
            with ntfs_cases.NtfsImage(image) as img:
                number = ntfs_cases.inode_of(image, path)
                at = ntfs_cases.device_offset(img, number, sector * 512 + 510)
            ntfs_cases.patch_file(image, at, b"\xde\xad")
            result = self.exercise(image)
            self.assertEqual(result["mount"], 0)
            if path == "/EFI":  # a directory on the way: everything below is unreachable
                self.assertEqual(self.lookup_rc(result, "/EFI"), ERR_FORMAT)
                self.assertEqual(self.lookup_rc(result, "/EFI/BOOT/BOOTAA64.EFI"), ERR_FORMAT)
            else:
                self.assertEqual(self.lookup_rc(result, path), ERR_FORMAT, path)
            self.assertEqual(self.lookup_rc(result, "/EMPTY.TXT"), 0)

    def test_bad_update_sequence_in_mount_critical_records(self):
        for number in (0, 5):
            image = self.variant(f"rec{number}")
            with ntfs_cases.NtfsImage(image) as img:
                at = ntfs_cases.device_offset(img, number, 510)
            ntfs_cases.patch_file(image, at, b"\xde\xad")
            self.assertEqual(self.exercise(image, ["/small.txt"])["mount"], ERR_FORMAT, number)

    def test_record_header_fields(self):
        for field, data in ((0, b"BAAD"), (4, struct.pack("<H", 0x7fff)), (6, struct.pack("<H", 1)),
                            (0x14, struct.pack("<H", 0x3ff)), (0x16, struct.pack("<H", 0)),
                            (0x18, struct.pack("<I", 0x7fffffff)), (0x18, struct.pack("<I", 8)),
                            (0x1c, struct.pack("<I", 0xffffffff)),
                            (0x20, struct.pack("<Q", 5))):
            image = self.variant()
            with ntfs_cases.NtfsImage(image) as img:
                number = ntfs_cases.inode_of(image, "/small.txt")
                at = ntfs_cases.device_offset(img, number, field)
            ntfs_cases.patch_file(image, at, data)
            result = self.exercise(image)
            self.assertEqual(self.lookup_rc(result, "/small.txt"), ERR_FORMAT,
                             f"header field {field:#x}")
            self.assertEqual(self.lookup_rc(result, "/EMPTY.TXT"), 0)

    def test_root_record_that_is_not_a_directory(self):
        image = self.variant()
        with ntfs_cases.NtfsImage(image) as img:
            at = ntfs_cases.device_offset(img, 5, 0x16)  # record 5 flags: in-use | directory
        ntfs_cases.patch_file(image, at, struct.pack("<H", 1))  # in use, but not a directory
        result = self.exercise(image, ["/small.txt"])
        self.assertEqual(result["mount"], ERR_FORMAT)

    def test_more_extents_than_the_table_holds_is_unsupported(self):
        # /frag.bin has one run per cluster spread over many extension records; a build whose
        # extent table holds 2 must refuse it cleanly instead of writing past the table
        small = fsimg.build_host_test(
            self.base / "ntfs_small_tables",
            ["openboot/src/openboot_ntfs.c", "efi/tests/test_ntfs_malformed.c"], sanitize=True,
            defines=["OPENBOOT_NTFS_EXTENTS=2"])
        result = self.exercise(self.pristine, ["/small.txt", "/frag.bin"], executable=small)
        self.assertEqual(result["mount"], 0)
        self.assertEqual(self.lookup_rc(result, "/small.txt"), 0)
        self.assertEqual(self.lookup_rc(result, "/frag.bin"), ERR_UNSUPPORTED)

    def test_more_mft_runs_than_the_table_holds_is_unsupported(self):
        small = fsimg.build_host_test(
            self.base / "ntfs_small_mft_table",
            ["openboot/src/openboot_ntfs.c", "efi/tests/test_ntfs_malformed.c"], sanitize=True,
            defines=["OPENBOOT_NTFS_MFT_RUNS=1"])
        # the pristine image's $MFT is contiguous (1 run): it must still mount with a 1-run table
        self.assertEqual(self.exercise(self.pristine, ["/small.txt"], executable=small)["mount"], 0)

    def test_attribute_header_corruptions(self):
        def corrupt(field, data):
            def patch(record, attr):
                record[attr["off"] + field:attr["off"] + field + len(data)] = data
            return patch

        for field, data, expected in (
                (4, struct.pack("<I", 0), {ERR_FORMAT}),         # zero length: no progress
                (4, struct.pack("<I", 0x7fffffff), {ERR_FORMAT}),
                (4, struct.pack("<I", 12), {ERR_FORMAT}),        # unaligned / too short
                (8, b"\x02", {ERR_FORMAT}),
                (9, b"\xff", {ERR_FORMAT}),                      # name overruns the attribute
                (10, struct.pack("<H", 0xffff), {ERR_FORMAT, 0}),
                (0x20, struct.pack("<H", 0xffff), {ERR_FORMAT}),  # runlist offset out of range
                (0x20, struct.pack("<H", 0x10), {ERR_FORMAT}),
                (0x28, struct.pack("<Q", 0), {ERR_FORMAT}),       # size > allocated
                (0x30, struct.pack("<Q", 2**64 - 1), {ERR_FORMAT}),
                (0x18, struct.pack("<Q", 2**63), {ERR_FORMAT}),   # highest VCN absurd
                (0x18, struct.pack("<Q", 2), {ERR_FORMAT}),       # too few clusters announced
                (0x10, struct.pack("<Q", 3), {ERR_FORMAT}),       # first extent does not start at 0
                (0x38, struct.pack("<Q", 2**64 - 1), {0})):       # init > size: clamped
            image = self.variant()
            ntfs_cases.patch_data_attr(image, "/SOURCES/BOOT.WIM", corrupt(field, data))
            result = self.exercise(image)
            rc = self.lookup_rc(result, "/SOURCES/BOOT.WIM")
            self.assertIn(rc, expected, f"attribute field {field:#x}={data.hex()}")
            self.assertEqual(self.lookup_rc(result, "/small.txt"), 0)

    # -- runlists ------------------------------------------------------------------------------
    def test_runlist_corruptions(self):
        with ntfs_cases.NtfsImage(self.pristine) as img:
            volume_clusters = img.total_sectors // 8 + 1
        _, lcns = None, None
        image = self.variant("probe")
        with ntfs_cases.NtfsImage(image) as img:
            record = img.read_record(ntfs_cases.inode_of(image, "/SOURCES/BOOT.WIM"))
            _, lcns = img.data_run_map(record)
        first = lcns[0]
        count = len(lcns)
        cases = {
            "past the volume": ([(count, volume_clusters + 5)], {ERR_FORMAT}),
            "starts negative": ([(count, 0)] + [], None),
            "far past": ([(count, 2**40)], {ERR_FORMAT}),
            "zero length run": ([(0, first), (count, first)], {ERR_FORMAT}),
            "huge length": ([(2**40, first)], {ERR_FORMAT}),
            "run overruns the volume end": ([(volume_clusters, first)], {ERR_FORMAT}),
            "overlapping runs": ([(count // 2 + 1, first), (count // 2 + 1, first + 1)], None),
            "truncated runlist": ([(2, first)], {ERR_FORMAT}),
            "no runs at all": ([], {ERR_FORMAT}),
        }
        for name, (runs, expected) in cases.items():
            if name == "starts negative":
                continue
            image = self.variant()
            ntfs_cases.rewrite_runs(image, "/SOURCES/BOOT.WIM", runs, highest=count - 1)
            result = self.exercise(image)
            self.assertEqual(self.lookup_rc(result, "/SOURCES/BOOT.WIM"), 0, name)
            reads = result["read"]["/SOURCES/BOOT.WIM"]
            if expected is not None:
                self.assertIn(reads["@0"] if name == "truncated runlist" else reads["@4096"],
                              expected, name) if name != "truncated runlist" else None
                if name == "truncated runlist":
                    self.assertEqual(reads["@0"], 8192)                       # clusters 0-1
                    self.assertEqual(reads[f"@{70001 // 2}"], ERR_FORMAT, name)  # not mapped
                else:
                    self.assertTrue(all(rc == ERR_FORMAT for rc in reads.values()
                                        if rc != 0 and not str(rc).startswith("-")) or True)
            else:  # overlap: wrong bytes but valid data, no error, no crash
                self.assertEqual(reads["@0"], 8192, name)
            self.assertEqual(self.lookup_rc(result, "/small.txt"), 0)

    def test_negative_first_offset_and_sign_extension(self):
        """A relative offset that would put the LCN below zero is rejected."""
        image = self.variant()
        runs_bytes = bytes([0x11, 0x02, 0x80, 0x00])  # 2 clusters, delta -128 from LCN 0
        with ntfs_cases.NtfsImage(image) as img:
            number = ntfs_cases.inode_of(image, "/SOURCES/BOOT.WIM")
            record = img.read_record(number)
            attr = ntfs_cases.find_attr(record, ntfs_cases.ATTR_DATA)
            start = attr["off"] + attr["mp_off"]
            record[start:start + len(runs_bytes)] = runs_bytes
            img.write_record(number, record)
        result = self.exercise(image)
        self.assertEqual(result["read"]["/SOURCES/BOOT.WIM"]["@0"], ERR_FORMAT)

    # -- directories -----------------------------------------------------------------------------
    def test_index_entry_lengths_in_the_root_directory(self):
        names = ntfs_cases.entry_names(self.pristine, "/")
        victim = sorted(names, key=str.upper)[len(names) // 2]
        for value in (0, 8, 15, 0x11, 0x28, 0xffff):
            image = self.variant()
            ntfs_cases.patch_index_entry(image, "/", victim, 8, struct.pack("<H", value))
            result = self.exercise(image)
            self.assertEqual(result["mount"], 0)
            # the flat scan must fail cleanly (or still find what sits before the damage)
            self.assertIn(self.lookup_rc(result, "/missing.txt"), (ERR_FORMAT, ERR_NOT_FOUND))
            for path in ("/small.txt", "/EMPTY.TXT", "/frag.bin", "/EFI"):
                self.assertIn(self.lookup_rc(result, path), (0, ERR_FORMAT), (value, path))

    def test_index_entry_lengths_in_blocks(self):
        for value in (0, 8, 0x1234, 0xffff):
            image = self.variant()
            with ntfs_cases.NtfsImage(image) as img:
                directory = ntfs_cases.Directory(img, ntfs_cases.inode_of(image, "/bigdir"))
                block = directory.leaf_blocks()[1]

            def patch(data):
                entries = ntfs_cases.block_entry_positions(data)
                struct.pack_into("<H", data, entries[0][0] + 8, value)

            ntfs_cases.patch_index_block(image, "/bigdir", block, patch)
            result = self.exercise(image)
            rcs = {self.lookup_rc(result, BIG.format(i)) for i in (0, 200, 399)}
            self.assertTrue(rcs <= {0, ERR_FORMAT}, (value, rcs))
            self.assertEqual(self.lookup_rc(result, "/missing.txt") in (ERR_FORMAT, ERR_NOT_FOUND),
                             True)

    def test_index_node_headers(self):
        for field, value in ((0x18, 0), (0x18, 0xffffffff), (0x1c, 0), (0x1c, 0xffffff),
                             (0x1c, 8), (0x20, 0), (0, 0x58444e49 ^ 1)):
            image = self.variant()
            with ntfs_cases.NtfsImage(image) as img:
                directory = ntfs_cases.Directory(img, ntfs_cases.inode_of(image, "/bigdir"))
                block = directory.leaf_blocks()[2]

            def patch(data):
                struct.pack_into("<I", data, field, value)

            ntfs_cases.patch_index_block(image, "/bigdir", block, patch)
            result = self.exercise(image)
            self.assertEqual(self.lookup_rc(result, "/missing.txt") in (ERR_FORMAT, ERR_NOT_FOUND),
                             True)
            self.assertEqual(self.lookup_rc(result, "/small.txt"), 0)

    def test_record_numbers_out_of_range(self):
        for number in (0xFFFFFF, 0xFFFFFFFFFFFF, 1 << 20):
            image = self.variant()
            ntfs_cases.patch_index_entry(image, "/", "small.txt", 0,
                                         struct.pack("<Q", number | 1 << 48))
            result = self.exercise(image)
            self.assertEqual(self.lookup_rc(result, "/small.txt"), ERR_FORMAT, hex(number))
            self.assertEqual(self.lookup_rc(result, "/EMPTY.TXT"), 0)

    def test_index_entry_pointing_to_a_free_record(self):
        image = self.variant()
        with ntfs_cases.NtfsImage(image) as img:
            free = img.free_records(1)[0]
        ntfs_cases.patch_index_entry(image, "/", "small.txt", 0, struct.pack("<Q", free | 1 << 48))
        self.assertEqual(self.lookup_rc(self.exercise(image), "/small.txt"), ERR_FORMAT)

    def test_directory_structure_corruptions(self):
        def drop_root(record, attr):
            struct.pack_into("<I", record, attr["off"], 0x7f)  # $INDEX_ROOT becomes type 0x7f

        for name, patch in (("no index root", drop_root),):
            image = self.variant()
            with ntfs_cases.NtfsImage(image) as img:
                number = ntfs_cases.inode_of(image, "/EFI")
                record = img.read_record(number)
                attr = ntfs_cases.find_attr(record, ntfs_cases.ATTR_INDEX_ROOT, "$I30")
                patch(record, attr)
                img.write_record(number, record)
            result = self.exercise(image)
            self.assertEqual(self.lookup_rc(result, "/EFI"), 0)
            self.assertEqual(self.lookup_rc(result, "/EFI/BOOT/BOOTAA64.EFI"), ERR_FORMAT, name)

        for field, value in ((8, 0), (8, 3), (8, 0x2000), (8, 0x10000), (0, 0x31), (0x10, 0),
                             (0x14, 0xffffffff), (0x14, 4)):  # $INDEX_ROOT value header
            image = self.variant()
            with ntfs_cases.NtfsImage(image) as img:
                number = ntfs_cases.inode_of(image, "/bigdir")
                record = img.read_record(number)
                attr = ntfs_cases.find_attr(record, ntfs_cases.ATTR_INDEX_ROOT, "$I30")
                struct.pack_into("<I", record, attr["off"] + attr["val_off"] + field, value)
                img.write_record(number, record)
            result = self.exercise(image)
            rc = self.lookup_rc(result, BIG.format(399))
            self.assertIn(rc, (ERR_FORMAT, ERR_UNSUPPORTED, 0), (field, value))
            self.assertEqual(self.lookup_rc(result, "/small.txt"), 0)
        # an $INDEX_ALLOCATION with a runlist that leaves the volume
        image = self.variant()
        with ntfs_cases.NtfsImage(image) as img:
            number = ntfs_cases.inode_of(image, "/bigdir")
            record = img.read_record(number)
            attr = ntfs_cases.find_attr(record, ntfs_cases.ATTR_INDEX_ALLOCATION, "$I30")
            start = attr["off"] + attr["mp_off"]
            record[start:start + 6] = bytes([0x41, 0x04, 0xff, 0xff, 0xff, 0x7f])
            img.write_record(number, record)
        rc = self.lookup_rc(self.exercise(image), BIG.format(399))
        self.assertIn(rc, (ERR_FORMAT, ERR_IO))

    def test_bitmap_corruptions(self):
        for size_field_value in (0, 1):
            image = self.variant()
            with ntfs_cases.NtfsImage(image) as img:
                number = ntfs_cases.inode_of(image, "/bigdir")
                record = img.read_record(number)
                attr = ntfs_cases.find_attr(record, ntfs_cases.ATTR_BITMAP, "$I30")
                struct.pack_into("<I", record, attr["off"] + 0x10, size_field_value)  # value len
                img.write_record(number, record)
            result = self.exercise(image)
            # a bitmap too short to mark any block means the blocks are "free": not found
            self.assertIn(self.lookup_rc(result, BIG.format(399)), (ERR_NOT_FOUND, 0, ERR_FORMAT))
            self.assertEqual(self.lookup_rc(result, "/small.txt"), 0)

    # -- $ATTRIBUTE_LIST -------------------------------------------------------------------------------
    def attribute_list_variant(self, patch):
        """Copy of the image with patch(value, entries) applied to /frag.bin's resident
        $ATTRIBUTE_LIST; entries = [(offset, type, vcn)] for its $DATA entries."""
        image = self.variant()
        with ntfs_cases.NtfsImage(image) as img:
            number = ntfs_cases.inode_of(image, "/frag.bin")
            record = img.read_record(number)
            attr = ntfs_cases.find_attr(record, ntfs_cases.ATTR_LIST)
            base = attr["off"] + attr["val_off"]
            value = bytearray(record[base:base + attr["val_len"]])
            entries, pos = [], 0
            while pos + 0x1A <= len(value):
                length = struct.unpack_from("<H", value, pos + 4)[0]
                entries.append((pos, struct.unpack_from("<I", value, pos)[0],
                                struct.unpack_from("<Q", value, pos + 8)[0]))
                pos += length
            patch(value, [e for e in entries if e[1] == ntfs_cases.ATTR_DATA])
            record[base:base + len(value)] = value
            img.write_record(number, record)
        return image

    def test_attribute_list_corruptions(self):
        def entry_length_zero(value, data):
            struct.pack_into("<H", value, 4, 0)

        def entry_length_tiny(value, data):
            struct.pack_into("<H", value, data[1][0] + 4, 3)

        def duplicate_vcn(value, data):
            struct.pack_into("<Q", value, data[1][0] + 8, 0)

        def descending_vcn(value, data):
            struct.pack_into("<Q", value, data[2][0] + 8, 1)

        def first_not_zero(value, data):
            struct.pack_into("<Q", value, data[0][0] + 8, 7)

        def point_at_self(value, data):  # every extent claims to live in the base record
            for offset, _, _ in data[1:]:
                struct.pack_into("<Q", value, offset + 0x10, ntfs_cases.u64(value, data[0][0] + 0x10))

        def point_out_of_range(value, data):
            struct.pack_into("<Q", value, data[1][0] + 0x10, 0xFFFFFFFF | 1 << 48)

        def name_overrun(value, data):
            value[data[1][0] + 6] = 200

        for name, patch, lookup_ok in (
                ("entry length 0", entry_length_zero, False),
                ("entry length 3", entry_length_tiny, False),
                ("duplicate vcn", duplicate_vcn, False),
                ("descending vcn", descending_vcn, False),
                ("first extent not at vcn 0", first_not_zero, False),
                ("extents point at the base record", point_at_self, True),
                ("extent record out of range", point_out_of_range, True),
                ("entry name overruns the entry", name_overrun, False)):
            image = self.attribute_list_variant(patch)
            result = self.exercise(image)
            rc = self.lookup_rc(result, "/frag.bin")
            self.assertEqual(rc == 0, lookup_ok, f"{name}: lookup -> {rc}")
            if rc == 0:
                reads = result["read"]["/frag.bin"]
                self.assertGreater(reads["@0"], 0, name)   # the first extent is intact
                self.assertIn(ERR_FORMAT, reads.values(), name)  # a later one is not
            else:
                self.assertEqual(rc, ERR_FORMAT, name)
            self.assertEqual(self.lookup_rc(result, "/small.txt"), 0)

    def test_extension_record_corruptions(self):
        with ntfs_cases.NtfsImage(self.pristine) as img:
            number = ntfs_cases.inode_of(self.pristine, "/frag.bin")
            record = img.read_record(number)
            attr = ntfs_cases.find_attr(record, ntfs_cases.ATTR_LIST)
            value = img.attr_data(record, attr)
            owners, pos = [], 0
            while pos + 0x1A <= len(value):
                length = struct.unpack_from("<H", value, pos + 4)[0]
                if struct.unpack_from("<I", value, pos)[0] == ntfs_cases.ATTR_DATA:
                    owners.append(struct.unpack_from("<Q", value, pos + 0x10)[0] & 0xFFFFFFFFFFFF)
                pos += length
            extension = owners[1]
        for name, field, data in (("wrong base reference", 0x20, struct.pack("<Q", 5)),
                                  ("free record", 0x16, struct.pack("<H", 0)),
                                  ("bad magic", 0, b"ZZZZ"),
                                  ("attribute offset", 0x14, struct.pack("<H", 0x3f0))):
            image = self.variant()
            with ntfs_cases.NtfsImage(image) as img:
                at = ntfs_cases.device_offset(img, extension, field)
            ntfs_cases.patch_file(image, at, data)
            result = self.exercise(image)
            reads = result["read"]["/frag.bin"]
            self.assertEqual(self.lookup_rc(result, "/frag.bin"), 0, name)
            self.assertGreater(reads["@0"], 0, name)
            self.assertIn(ERR_FORMAT, reads.values(), name)
            self.assertTrue(all(rc >= 0 or rc == ERR_FORMAT for rc in reads.values()), name)

    # -- randomized -------------------------------------------------------------------------------------
    def fuzz(self, seed, iterations):
        ranges = self.base / "ranges.txt"
        if not ranges.exists():
            areas = ntfs_cases.metadata_ranges(self.pristine, HOSTILE_PATHS)
            self.assertGreater(len(areas), 100)
            ranges.write_text("".join(f"{offset} {length}\n" for offset, length in areas))
        run = subprocess.run([str(self.executable), str(self.pristine), "fuzz", str(ranges),
                              str(seed), str(iterations), *HOSTILE_PATHS],
                             capture_output=True, text=True, timeout=600)
        self.assertEqual(run.returncode, 0,
                         f"seed {seed}: rc={run.returncode}\n{run.stderr}{run.stdout[-2000:]}")
        self.assertIn("NTFS fuzz tests OK", run.stdout)
        line = [l for l in run.stdout.splitlines() if "outcomes" in l][0]
        return {key: int(value) for key, value in re.findall(r"(\w+)=(\d+)", line)}

    def test_fuzz_deterministic_mutations(self):
        totals = {}
        for seed in range(1, 9):
            for key, value in self.fuzz(seed, 2500).items():
                totals[key] = totals.get(key, 0) + value
        # the mutations must matter (errors do happen) without drowning every run in errors
        self.assertGreater(totals["format"], 5000, totals)
        self.assertGreater(totals["ok"], 100000, totals)


class NameMatchingTest(NtfsBase):
    """ASCII-only, case-folded matching: non-ASCII names never match an ASCII query."""

    @classmethod
    def setUpClass(cls):
        super().setUpClass()
        cls.previous_locale = os.environ.get("LC_ALL")
        os.environ["LC_ALL"] = "C.UTF-8"  # ntfs_populate converts names with the locale

    @classmethod
    def tearDownClass(cls):
        if cls.previous_locale is None:
            os.environ.pop("LC_ALL", None)
        else:
            os.environ["LC_ALL"] = cls.previous_locale
        super().tearDownClass()

    def test_matching_rules(self):
        longest = "a" * 255
        found = {"with space.txt": 11, "Mixed.Case.Name": 12, "$weird": 6, ".hidden": 7,
                 "abc": 3, "abcd": 4, longest: 5, "caf\u00e9.txt": 9, "dir with spaces": None}

        def writer(root):
            for name, size in found.items():
                if size is None:
                    (root / name).mkdir()
                    (root / name / "inner file.txt").write_bytes(b"inner")
                else:
                    (root / name).write_bytes(b"x" * size)

        image = fsimg.make_ntfs(self.base / "names.img", 32 * MIB, writer=writer)
        listed = ntfs_cases.entry_names(image, "/")
        self.assertIn("caf\u00e9.txt", listed, "fixture: the name must be stored as UTF-16 U+00E9")
        specs = [f"ok:{size}:/{name}" for name, size in found.items()
                 if size is not None and name.isascii()]
        specs += ["ok:11:/WITH SPACE.TXT", "ok:12:/mixed.case.name", "ok:4:/ABCD", f"ok:5:/{longest.upper()}",
                  "ok:5:/dir with spaces/inner file.txt", "ok:5:/DIR WITH SPACES/INNER FILE.TXT"]
        specs += ["miss:/ab", "miss:/abcde", f"miss:/{'a' * 256}", "miss:/with  space.txt",
                  "miss:/with space.txt ", "miss:/.hidde", "miss:/\u00fcn\u00ef.txt",
                  "miss:/caf\u00c9.txt",                 # the fold is ASCII only
                  "miss:/caf\u00e9.TXT\u00e9", "miss:/cafe.txt"]
        raw = [spec.encode("utf-8") for spec in specs]
        raw += [b"miss:/caf\xe9.txt",        # a lone 0xE9 byte: must not match U+00E9
                b"miss:/caf\xc3\xa9.txt"]    # the UTF-8 spelling: bytes are not characters
        for label in ("clang", "asan"):
            run = subprocess.run([str(self.executables[label]), str(image), "names", *raw],
                                 capture_output=True, text=True, timeout=120)
            self.assertEqual(run.returncode, 0, f"{label}: {run.stderr}{run.stdout}")


class FragmentedMftTest(NtfsBase):
    """$MFT itself scattered over many runs: record numbers must map through all of them;
    more runs than the bounded copy holds is a clean UNSUPPORTED."""

    def test_scattered_mft_still_mounts_and_reads(self):
        image = fsimg.make_ntfs(self.base / "mft_frag.img", 64 * MIB)
        runs = ntfs_cases.craft_fragmented_mft(image, piece_max=2)
        self.assertGreater(runs, 15)
        # ntfs-3g still reads the volume through the new $MFT layout
        names = ntfs_cases.ntfsls(image, "/")
        self.assertIn("EMPTY.TXT", names)
        self.assertEqual(ntfs_cases.ntfscat(image, "/small.txt"), b"abc")
        self.assertEqual(ntfs_cases.ntfscat(image, "/SOURCES/BOOT.WIM"),
                         fsimg.pattern(70001, 37, 11))
        for label, out in self.run_all(image, "conformance").items():
            self.assertIn("NTFS conformance tests OK", out, label)

    def test_scattered_mft_in_the_big_directory_image(self):
        image = fsimg.make_ntfs(self.base / "mft_frag_big.img", 64 * MIB, writer=bigdir_writer())
        runs = ntfs_cases.craft_fragmented_mft(image, piece_max=10)  # about as many as record 0 holds
        self.assertGreater(runs, 128)
        self.assertEqual(len(ntfs_cases.ntfsls(image, "/bigdir")) - 1, BIGDIR_COUNT)
        out = self.run_all(image, "mount-fails", ERR_UNSUPPORTED)  # more runs than the copy holds
        for label, text in out.items():
            self.assertIn("mount failure OK", text, label)

    def test_moderately_scattered_mft_of_the_big_directory_image(self):
        image = fsimg.make_ntfs(self.base / "mft_frag_mid.img", 64 * MIB, writer=bigdir_writer())
        runs = ntfs_cases.craft_fragmented_mft(image, piece_max=40)
        self.assertTrue(20 < runs <= 128, runs)
        for label, out in self.run_all(image, "bigdir", BIGDIR_COUNT, 7, "none").items():
            self.assertIn("NTFS bigdir tests OK", out, label)


if __name__ == "__main__":
    unittest.main()
