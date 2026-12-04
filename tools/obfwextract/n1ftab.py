# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""N1 (Wi-Fi/Bluetooth) firmware table with manifest: ftab.bin + board IM4M, header words 4/5 patched."""
import struct

import img4

# split so that this parser is not itself matched by tools/release/scan_no_firmware.py (which looks for the contiguous magic)
FTAB_TAG = b"rkos" + b"ftab"
MIN_ENTRIES = 1


class FtabError(ValueError):
    pass


def check_ftab(ftab: bytes) -> int:
    """Magic 'rkos' 'ftab' at 0x20 (after the 32-byte header), entry count word at 0x28; returns the count."""
    if len(ftab) < 0x40:
        raise FtabError("ftab too short")
    if ftab[0x20:0x28] != FTAB_TAG:
        raise FtabError("bad ftab magic")
    n = struct.unpack_from("<I", ftab, 0x28)[0]
    if n < MIN_ENTRIES or 0x30 + n * 16 > len(ftab):
        raise FtabError("implausible ftab entry count")
    return n


def add_manifest(ftab: bytes, im4m: bytes) -> bytes:
    check_ftab(ftab)
    try:
        img4.check_im4m(im4m)
    except img4.Img4Error as e:
        raise FtabError(str(e))
    hdr = struct.unpack_from("<8I", ftab, 0)
    if hdr[4] != 0 or hdr[5] != 0:
        raise FtabError("ftab already carries a manifest")
    out = bytearray(ftab)
    struct.pack_into("<II", out, 16, len(ftab), len(im4m))
    return bytes(out) + im4m
