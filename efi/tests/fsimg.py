# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Build exFAT / NTFS test images with independent tools (see fetch_fs_tools.sh).

The images are produced and cross-checked by third-party code (exfatprogs,
exfat-fuse, ntfs-3g/libntfs-3g) so the in-tree readers are never tested only
against what they themselves would write.
"""

import os
import struct
import subprocess
import tempfile
import zlib
from pathlib import Path

TOOLS = Path(os.environ.get("OPENBOOT_FSTOOLS", "/tmp/openboot/fstools"))
EXFAT_MKFS = TOOLS / "exfatprogs/usr/sbin/mkfs.exfat"
EXFAT_FSCK = TOOLS / "exfatprogs/usr/sbin/fsck.exfat"
NTFS_LIB = TOOLS / "libntfs-3g89t64/usr/lib/x86_64-linux-gnu"
NTFS_MKFS = TOOLS / "ntfs-3g/usr/sbin/mkntfs"
NTFS_LS = TOOLS / "ntfs-3g/usr/bin/ntfsls"
NTFS_CAT = TOOLS / "ntfs-3g/usr/bin/ntfscat"
NTFS_POPULATE = TOOLS / "ntfs_populate"


def exfat_available():
    return all(p.exists() for p in (EXFAT_MKFS, EXFAT_FSCK))


def ntfs_available():
    return all(p.exists() for p in (NTFS_MKFS, NTFS_POPULATE, NTFS_LS, NTFS_CAT))


def _ntfs_env():
    env = dict(os.environ)
    env["LD_LIBRARY_PATH"] = str(NTFS_LIB)
    return env


def pattern(length, mul=37, add=11):
    """Deterministic byte pattern; fs_conformance.h recomputes the same bytes."""
    return bytes((i * mul + add) & 0xFF for i in range(length))


# --- the fixture every filesystem reader must serve identically ---------------------
LONG_NAME = "Very Long Boot File Name With Mixed Case.txt"
WIM_SIZE = 70001
FRAG_SIZE = 40000
NAME_COUNT = 150


class HostSink:
    """Materialise the fixture as a host directory tree (staging area for NTFS)."""

    def __init__(self, root):
        self.root = Path(root)

    def mkdir(self, path, **hints):
        (self.root / path).mkdir(parents=True, exist_ok=True)

    def file(self, path, data, **hints):
        (self.root / path).write_bytes(data)

    def interleaved(self, items):
        for path, data in items:
            self.file(path, data)


class ExfatSink:
    def __init__(self, writer):
        self.writer = writer

    def mkdir(self, path, contiguous=False, **hints):
        self.writer.mkdir(path, contiguous=contiguous)

    def file(self, path, data, chained=False, **hints):
        self.writer.write_file(path, data, chained=chained)

    def interleaved(self, items):
        self.writer.write_interleaved(items)


def write_standard_tree(sink, name_count=NAME_COUNT, unicode_names=True):
    """The shared fixture; fs_conformance.h recomputes every expectation."""
    sink.mkdir("EFI")
    sink.mkdir("EFI/BOOT")
    sink.file("EFI/BOOT/BOOTAA64.EFI", b"OpenBoot fake bootmgfw\n")
    sink.mkdir("SOURCES")
    sink.file("SOURCES/BOOT.WIM", pattern(WIM_SIZE))
    for index in range(name_count):
        sink.file(f"LONGNAME{index:03d}.TXT", bytes([index & 0xFF]) * 512)
    sink.file(LONG_NAME, b"long-name-content")
    sink.file("small.txt", b"abc")
    sink.file("EMPTY.TXT", b"")
    for path in ("dir", "dir/deeper", "dir/deeper/than", "dir/deeper/than/usual"):
        sink.mkdir(path, contiguous=True)  # exFAT: NoFatChain directories
    sink.file("dir/deeper/than/usual/file.bin", pattern(3000, 7, 3))
    if unicode_names:
        sink.file("\u041f\u0420\u0418\u0412\u0415\u0422.txt", b"cyrillic")
    sink.interleaved([("FRAG_A.BIN", pattern(FRAG_SIZE, 13, 5)),
                      ("FRAG_B.BIN", pattern(FRAG_SIZE, 29, 17))])


def make_exfat(image, size, writer=write_standard_tree, cluster=None, sector=None):
    """mkfs.exfat -> populate (exfat_writer) -> fsck.exfat. *writer* gets an ExfatSink and,
    as a second argument, the underlying ExfatWriter for exFAT-only extras."""
    from exfat_writer import ExfatWriter

    image = Path(image)
    with open(image, "wb") as handle:
        handle.truncate(size)
    command = [str(EXFAT_MKFS), "-q", "-L", "OPENBOOT"]
    if cluster:
        command += ["-c", str(cluster)]
    if sector:
        command += ["-s", str(sector)]
    subprocess.run(command + [str(image)], check=True, capture_output=True)
    populator = ExfatWriter(str(image))
    try:
        writer(ExfatSink(populator)) if writer is write_standard_tree else writer(populator)
    finally:
        populator.close()
    check = subprocess.run([str(EXFAT_FSCK), "-n", str(image)], capture_output=True, text=True)
    if check.returncode:
        raise RuntimeError("fsck.exfat rejected the image:\n" + check.stdout + check.stderr)
    return image


def fragment_fat32_pair(image, name_a=b"FRAG_A  BIN", name_b=b"FRAG_B  BIN"):
    """Re-lay two contiguous FAT32 files so their clusters alternate (A, B, A, B, ...): data is
    moved and both FAT copies rewritten, giving genuinely fragmented chains. fsck.fat verifies it."""
    data = bytearray(Path(image).read_bytes())
    bps = struct.unpack_from("<H", data, 11)[0]
    spc = data[13]
    reserved = struct.unpack_from("<H", data, 14)[0]
    fats = data[16]
    fat_sectors = struct.unpack_from("<I", data, 36)[0]
    cluster = bps * spc
    fat_off = reserved * bps
    heap_off = (reserved + fats * fat_sectors) * bps

    def locate(name):
        position = bytes(data).find(name, heap_off)
        assert position >= 0 and position % 32 == 0, name
        first = (struct.unpack_from("<H", data, position + 20)[0] << 16) | \
            struct.unpack_from("<H", data, position + 26)[0]
        size = struct.unpack_from("<I", data, position + 28)[0]
        return first, size

    (first_a, size_a), (first_b, size_b) = locate(name_a), locate(name_b)
    count = -(-size_a // cluster)
    assert count == -(-size_b // cluster) and first_b == first_a + count, "expected a contiguous pair"

    def read_cluster(number):
        start = heap_off + (number - 2) * cluster
        return bytes(data[start:start + cluster])

    blocks_a = [read_cluster(first_a + i) for i in range(count)]
    blocks_b = [read_cluster(first_b + i) for i in range(count)]
    chain_a = [first_a + 2 * i for i in range(count)]
    chain_b = [first_a + 2 * i + 1 for i in range(count)]
    for chain, blocks in ((chain_a, blocks_a), (chain_b, blocks_b)):
        for number, block in zip(chain, blocks):
            start = heap_off + (number - 2) * cluster
            data[start:start + cluster] = block
        for index, number in enumerate(chain):
            following = chain[index + 1] if index + 1 < len(chain) else 0x0FFFFFFF
            for copy in range(fats):
                struct.pack_into("<I", data, fat_off + copy * fat_sectors * bps + number * 4,
                                 following)
    # point directory entry B at its new first cluster
    position_b = bytes(data).find(name_b, heap_off)
    struct.pack_into("<H", data, position_b + 20, chain_b[0] >> 16)
    struct.pack_into("<H", data, position_b + 26, chain_b[0] & 0xFFFF)
    Path(image).write_bytes(data)


def make_fat32_standard(image, size, sector=512, extra=None):
    """The standard fixture on a FAT32 volume (mkfs.fat + mtools), plus *extra* {path: bytes}."""
    image = Path(image)
    with open(image, "wb") as handle:
        handle.truncate(size)
    subprocess.run(["/usr/sbin/mkfs.fat", "-F", "32", "-S", str(sector), "-s", "1", "-n",
                    "OPENBOOT", str(image)], check=True, capture_output=True)
    with tempfile.TemporaryDirectory() as staging:
        write_standard_tree(HostSink(staging), unicode_names=False)  # mtools has no Cyrillic codepage
        for path, data in (extra or {}).items():
            (Path(staging) / path).write_bytes(data)
        entries = sorted(str(p) for p in Path(staging).iterdir())
        subprocess.run([str(MTOOLS / "mcopy"), "-s", "-i", str(image), *entries, "::/"], check=True,
                       env={"PATH": str(MTOOLS)}, capture_output=True)
    fragment_fat32_pair(image)
    subprocess.run(["/usr/sbin/fsck.fat", "-n", str(image)], check=True, capture_output=True)
    return image


def make_ntfs(image, size, writer=write_standard_tree, cluster=None, sector=None):
    """mkntfs -> libntfs-3g copy of a staged tree -> ntfsls sanity check."""
    image = Path(image)
    with open(image, "wb") as handle:
        handle.truncate(size)
    command = [str(NTFS_MKFS), "-F", "-Q", "-q", "-L", "OPENBOOT"]
    if cluster:
        command += ["-c", str(cluster)]
    if sector:
        command += ["-s", str(sector)]
    env = _ntfs_env()
    subprocess.run(command + [str(image)], check=True, capture_output=True, env=env)
    with tempfile.TemporaryDirectory() as staging:
        writer(HostSink(staging)) if writer is write_standard_tree else writer(Path(staging))
        subprocess.run([str(NTFS_POPULATE), str(image), staging], check=True,
                       capture_output=True, env=env)
    subprocess.run([str(NTFS_LS), str(image)], check=True, capture_output=True, env=env)
    return image


# --- host-side test builds --------------------------------------------------------------
ROOT = Path(__file__).resolve().parents[2]
COMMON_FLAGS = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-DRAW_USB_HOST", "-DOPENBOOT_HOST_TEST",
                "-D_FILE_OFFSET_BITS=64", "-Iefi/include", "-Iopenboot/src", "-Iefi/tests"]


def build_host_test(output, sources, sanitize=False, optimize=False, defines=()):
    """Compile production sources + a test main for the host.

    The plain build uses clang (as the existing suites do); sanitize=True uses gcc with
    ASan+UBSan so out-of-bounds reads in a reader fail loudly on hostile images.
    """
    if sanitize:
        command = ["gcc", *COMMON_FLAGS, "-O1", "-g", "-fsanitize=address,undefined",
                   "-fno-sanitize-recover=undefined", "-fno-omit-frame-pointer"]
    else:
        command = ["clang", *COMMON_FLAGS] + (["-O2"] if optimize else [])
    command += [f"-D{define}" for define in defines]
    result = subprocess.run([*command, *sources, "-o", str(output)], cwd=ROOT,
                            capture_output=True, text=True)
    if result.returncode:
        raise RuntimeError(result.stderr + result.stdout)
    return output


def require(test_case, available, what):
    """Fail (not skip) when a cross-check tool is missing: a silent skip hides regressions."""
    test_case.assertTrue(
        available(), f"{what} test tools missing: run efi/tests/fetch_fs_tools.sh "
                     f"(then export OPENBOOT_FSTOOLS=<dest> if not {TOOLS})")


# --- FAT images (dosfstools + mtools, as the existing FAT32 tests) ----------------------
MTOOLS = Path(os.environ.get("OPENBOOT_MTOOLS", "/tmp/openboot/mtools/usr/bin"))

# Partition type GUIDs, mixed-endian on disk
GPT_ESP = bytes.fromhex("28732ac11ff8d211ba4b00a0c93ec93b")      # C12A7328-F81F-11D2-BA4B-00A0C93EC93B
GPT_BASIC_DATA = bytes.fromhex("a2a0d0ebe5b9334487c068b6b72699c7")  # EBD0A0A2-B9E5-4433-87C0-68B6B72699C7
GPT_LINUX = bytes.fromhex("af3dc60f838472478e793d69d8477de4")     # 0FC63DAF-8483-4772-8E79-3D69D8477DE4


def make_fat(image, size, bits, files, sector=512):
    """FAT12/16/32 image holding *files* ({path: bytes}); mkfs.fat + mtools."""
    image = Path(image)
    with open(image, "wb") as handle:
        handle.truncate(size)
    command = ["/usr/sbin/mkfs.fat", "-F", str(bits), "-S", str(sector), "-n", "OPENBOOT"]
    if bits == 32:
        command += ["-s", "1"]  # small test volumes: let FAT32 have enough clusters
    subprocess.run(command + [str(image)], check=True, capture_output=True)
    env = {"PATH": str(MTOOLS)}
    made = set()
    with tempfile.TemporaryDirectory() as staging:
        for number, (path, data) in enumerate(files.items()):
            parts = path.strip("/").split("/")
            for depth in range(1, len(parts)):
                directory = "/".join(parts[:depth])
                if directory not in made:
                    subprocess.run([str(MTOOLS / "mmd"), "-i", str(image), f"::/{directory}"],
                                   check=True, env=env, capture_output=True)
                    made.add(directory)
            source = Path(staging) / f"f{number}"
            source.write_bytes(data)
            subprocess.run([str(MTOOLS / "mcopy"), "-i", str(image), str(source), f"::/{path}"],
                           check=True, env=env, capture_output=True)
    return image


def loader_files(marker):
    return {"EFI/BOOT/BOOTAA64.EFI": marker.encode()}


def _copy_sparse(source, handle, offset, chunk=8 << 20):
    """Copy a (possibly multi-GiB) image into *handle* at *offset*, leaving all-zero chunks as holes."""
    zeros = bytes(chunk)
    with open(source, "rb") as src:
        position = 0
        while True:
            block = src.read(chunk)
            if not block:
                break
            if block != zeros[:len(block)]:
                handle.seek(offset + position)
                handle.write(block)
            position += len(block)


# --- partitioned disks ----------------------------------------------------------------------
def build_disk(path, parts, scheme, sector=512):
    """Assemble a disk from partition images.

    parts: [{"image": Path | None, "size": bytes (if no image), "mbr": type byte, "gpt": GUID}]
    scheme: "mbr" | "gpt" | "none" (partition images are placed back to back, no table).
    GPT follows the UEFI layout exactly (primary header at LBA 1, entries at LBA 2, backup at the
    end) and is written independently of the reader under test.
    """
    align = (1 << 20) // sector
    layout, lba = [], (0 if scheme == "none" else align)  # "none": filesystem starts at LBA 0
    for part in parts:
        size = Path(part["image"]).stat().st_size if part.get("image") else part["size"]
        assert size % sector == 0
        layout.append((lba, size // sector))
        lba += -(-(size // sector) // align) * align
    total = lba + align
    entry_sectors = -(-16384 // sector)
    disk = bytearray()
    with open(path, "wb") as handle:
        handle.truncate(total * sector)
        for (start, _), part in zip(layout, parts):
            if part.get("image"):
                _copy_sparse(part["image"], handle, start * sector)
        if scheme == "mbr":
            mbr = bytearray(512)
            assert len(parts) <= 4
            for index, ((start, count), part) in enumerate(zip(layout, parts)):
                entry = bytearray(16)
                entry[0] = 0x80 if index == 0 else 0
                entry[1:4] = b"\xfe\xff\xff"
                entry[4] = part["mbr"]
                entry[5:8] = b"\xfe\xff\xff"
                struct.pack_into("<II", entry, 8, start, count)
                mbr[446 + 16 * index:446 + 16 * index + 16] = entry
            mbr[510:512] = b"\x55\xaa"
            handle.seek(0)
            handle.write(mbr)
        elif scheme == "gpt":
            mbr = bytearray(512)
            mbr[446 + 1:446 + 4] = b"\x00\x02\x00"
            mbr[446 + 4] = 0xEE
            mbr[446 + 5:446 + 8] = b"\xff\xff\xff"
            struct.pack_into("<II", mbr, 446 + 8, 1, min(total - 1, 0xFFFFFFFF))
            mbr[510:512] = b"\x55\xaa"
            handle.seek(0)
            handle.write(mbr)
            entries = bytearray(16384)
            for index, ((start, count), part) in enumerate(zip(layout, parts)):
                entry = bytearray(128)
                entry[0:16] = part["gpt"]
                entry[16:32] = bytes([0x10 + index]) * 16
                struct.pack_into("<QQQ", entry, 32, start, start + count - 1, 0)
                label = f"part{index}".encode("utf-16-le")
                entry[56:56 + len(label)] = label
                entries[128 * index:128 * index + 128] = entry
            entries_crc = zlib.crc32(entries)
            first_usable, last_usable = 2 + entry_sectors, total - 2 - entry_sectors

            def header(my_lba, alternate, entries_lba):
                block = bytearray(sector)
                block[:8] = b"EFI PART"
                struct.pack_into("<IIII", block, 8, 0x10000, 92, 0, 0)
                struct.pack_into("<QQQQ", block, 24, my_lba, alternate, first_usable, last_usable)
                block[56:72] = bytes.fromhex("f00dfacecafebeef0123456789abcdef")
                struct.pack_into("<QIII", block, 72, entries_lba, 128, 128, entries_crc)
                struct.pack_into("<I", block, 16, zlib.crc32(bytes(block[:92])))
                return block

            handle.seek(sector)
            handle.write(header(1, total - 1, 2))
            handle.seek(2 * sector)
            handle.write(entries)
            handle.seek((total - 1 - entry_sectors) * sector)
            handle.write(entries)
            handle.seek((total - 1) * sector)
            handle.write(header(total - 1, 1, total - 1 - entry_sectors))
        elif scheme != "none":
            raise ValueError(scheme)
    return Path(path), layout
