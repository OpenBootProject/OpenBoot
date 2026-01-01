# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""GPT fixture builder and views for the derive model. Synthetic, 4096-byte LBAs by default."""
import struct
import zlib
from dataclasses import dataclass
from typing import List, Optional

ENTRY_SIZE = 128
ENTRY_COUNT = 128
HDR_SIZE = 92
REV = 0x00010000


def guid_bytes(s: str) -> bytes:
    """Textual GUID -> on-disk mixed-endian bytes."""
    import uuid
    return uuid.UUID(s).bytes_le


T_ESP = guid_bytes("C12A7328-F81F-11D2-BA4B-00A0C93EC93B")
T_MSR = guid_bytes("E3C9E316-0B5C-4DB8-817D-F92DF00215AE")
T_BASIC = guid_bytes("EBD0A0A2-B9E5-4433-87C0-68B6B72699C7")
T_WINRE = guid_bytes("DE94BBA4-06D1-4D40-A16A-BFD50179D6AC")
T_APFS = guid_bytes("7C3457EF-0000-11AA-AA11-00306543ECAC")
T_APFS_ISC = guid_bytes("69646961-6700-11AA-AA11-00306543ECAC")
T_RECOVERY = guid_bytes("52637672-7900-11AA-AA11-00306543ECAC")
T_LOG = guid_bytes("0A1B2C3D-4E5F-4A6B-8C7D-9E0F1A2B3C4D")


def entry(type_guid: bytes, unique: bytes, first: int, last: int, attr: int = 0, name: str = "") -> bytes:
    nm = name.encode("utf-16-le")[:72]
    return struct.pack("<16s16sQQQ72s", type_guid, unique, first, last, attr, nm.ljust(72, b"\0"))


def uid(n: int) -> bytes:
    return struct.pack("<Q", n) + b"\xA5" * 8


@dataclass
class GptView:
    pri_hdr: bytes
    pri_entries: bytes
    bak_hdr: bytes
    bak_entries: bytes


@dataclass
class Geometry:
    nsze: int
    lba_bytes: int = 4096
    nn: int = 1
    nguid: bytes = b"\x11" * 16
    eui64: bytes = b"\x22" * 8
    nsid: int = 1


def header(my: int, alt: int, first_usable: int, last_usable: int, disk_guid: bytes, entries_lba: int,
           array: bytes, count: int = ENTRY_COUNT, esize: int = ENTRY_SIZE, rev: int = REV, hsize: int = HDR_SIZE,
           lba_bytes: int = 4096) -> bytes:
    h = bytearray(lba_bytes)
    h[0:8] = b"EFI PART"
    struct.pack_into("<IIII", h, 8, rev, hsize, 0, 0)
    struct.pack_into("<QQQQ", h, 24, my, alt, first_usable, last_usable)
    h[56:72] = disk_guid
    struct.pack_into("<QIII", h, 72, entries_lba, count, esize, zlib.crc32(array) & 0xFFFFFFFF)
    crc = zlib.crc32(bytes(h[:hsize])) & 0xFFFFFFFF
    struct.pack_into("<I", h, 16, crc)
    return bytes(h)


def build(entries: List[bytes], nsze: int, disk_guid: bytes = b"\x77" * 16, lba_bytes: int = 4096) -> GptView:
    arr = b"".join(entries).ljust(ENTRY_COUNT * ENTRY_SIZE, b"\0")
    alen = len(arr) // lba_bytes
    first_usable = 2 + alen
    last_usable = nsze - 1 - alen - 1
    pri = header(1, nsze - 1, first_usable, last_usable, disk_guid, 2, arr, lba_bytes=lba_bytes)
    bak = header(nsze - 1, 1, first_usable, last_usable, disk_guid, nsze - 1 - alen, arr, lba_bytes=lba_bytes)
    return GptView(pri, arr, bak, arr)


def fix_crcs(hdr: bytes, array: bytes, hsize: int = HDR_SIZE) -> bytes:
    h = bytearray(hdr)
    struct.pack_into("<I", h, 88, zlib.crc32(array) & 0xFFFFFFFF)
    struct.pack_into("<I", h, 16, 0)
    struct.pack_into("<I", h, 16, zlib.crc32(bytes(h[:hsize])) & 0xFFFFFFFF)
    return bytes(h)


RAW_LBAS = 11


def load_raw(data: bytes):
    """A dump of the 11 GPT blocks of a 4096-byte-LBA disk (block 0 PMBR, 1 primary header, 2-5 array, 6-9 backup array, 10 backup header) as
    (GptView, nsze). Either the bare 11 x 4096 bytes (nsze from the primary header's alt_lba) or the C test dumps that carry two u64 backup LBAs
    in front (tests/dbg_host/fixtures/j716s_gpt_raw.bin; nsze = backup header LBA + 1)."""
    blk = 4096
    if len(data) == RAW_LBAS * blk + 16:
        bak_hdr = struct.unpack_from("<Q", data, 8)[0]
        data = data[16:]
        nsze = bak_hdr + 1
    elif len(data) == RAW_LBAS * blk:
        nsze = struct.unpack_from("<Q", data, blk + 32)[0] + 1
    else:
        raise ValueError("a GPT dump is 11 blocks of 4096 bytes (+16 bytes of backup LBAs)")
    pri_hdr, bak_hdr = data[blk:blk + HDR_SIZE], data[10 * blk:10 * blk + HDR_SIZE]
    pri_arr, bak_arr = data[2 * blk:6 * blk], data[6 * blk:10 * blk]
    return GptView(data[blk:2 * blk], pri_arr, data[10 * blk:11 * blk], bak_arr), nsze
