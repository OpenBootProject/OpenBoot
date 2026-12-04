#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Write a sparse raw disk image with a synthetic GPT in the shape stage 1 leaves: 4096-byte logical blocks, an Apple-style
container pair at the start, the four Windows partitions (ESP, MSR, Basic Data, WinRE) after them, a Recovery container at the end.

usage: mkdisk.py OUT [--nsze LBAS] [--winre-attrs 0xN]

Every number here is synthetic. The WinRE attribute bits stage 1's tool leaves on a real disk are not known to this tree: the
default is 0 and --winre-attrs takes the value of a capture. Prints "nsze=N bs=4096" for the runner."""
import argparse
import struct
import sys
import uuid
import zlib

BS = 4096
T_ESP = "c12a7328-f81f-11d2-ba4b-00a0c93ec93b"
T_MSR = "e3c9e316-0b5c-4db8-817d-f92df00215ae"
T_BASIC = "ebd0a0a2-b9e5-4433-87c0-68b6b72699c7"
T_WINRE = "de94bba4-06d1-4d40-a16a-bfd50179d6ac"
T_ISC = "69646961-6700-11aa-aa11-00306543ecac"
T_APFS = "7c3457ef-0000-11aa-aa11-00306543ecac"
T_RECOVERY = "52637672-7900-11aa-aa11-00306543ecac"
MIB = 256  # LBAs per MiB


def layout(nsze, winre_attrs):
    """[(type, first, last, attrs, name)] for a disk of nsze LBAs. Windows area: ESP 260 MiB, MSR 16 MiB, Windows 40 GiB, WinRE 1 GiB."""
    p = []
    last_usable = nsze - 7
    rec_size = 8 * 1024 * MIB
    win = [(T_ESP, 260 * MIB, 0), (T_MSR, 16 * MIB, 0), (T_BASIC, 40 * 1024 * MIB, 0), (T_WINRE, 1024 * MIB, winre_attrs)]
    rec_first = (last_usable - rec_size + 1) - (last_usable - rec_size + 1) % 8
    esp_first = rec_first - sum(w[1] for w in win)
    isc = 500 * MIB
    if esp_first < 6 + isc + MIB:
        raise ValueError("disk too small for the layout")
    p.append((T_ISC, 6, 6 + isc - 1, 0, "iBootSystemContainer"))
    p.append((T_APFS, 6 + isc, esp_first - 1, 0, "Container"))
    cur = esp_first
    for t, size, attrs in win:
        p.append((t, cur, cur + size - 1, attrs, ""))
        cur += size
    p.append((T_RECOVERY, rec_first, last_usable, 0, "RecoveryOSContainer"))
    return p


def build(nsze, winre_attrs=0, seed=1):
    parts = layout(nsze, winre_attrs)
    n, esz = 128, 128
    arr = bytearray(n * esz)
    for i, (t, f, l, a, name) in enumerate(parts):
        u = uuid.UUID(int=(0x5A5A0000 << 64) | (seed << 32) | (i + 1))
        e = struct.pack("<16s16sQQQ", uuid.UUID(t).bytes_le, u.bytes_le, f, l, a) + name.encode("utf-16-le").ljust(72, b"\0")
        arr[i * esz:(i + 1) * esz] = e
    acrc = zlib.crc32(bytes(arr)) & 0xFFFFFFFF
    arr_blocks = len(arr) // BS  # 4
    last_usable = nsze - 1 - 1 - arr_blocks
    disk_guid = uuid.UUID(int=(0xA5A50000 << 64) | seed).bytes_le

    def header(my, alt, ent_lba):
        h = bytearray(92)
        struct.pack_into("<8sIIIIQQQQ16sQIII", h, 0, b"EFI PART", 0x10000, 92, 0, 0, my, alt, 6, last_usable, disk_guid, ent_lba, n, esz, acrc)
        struct.pack_into("<I", h, 16, zlib.crc32(bytes(h)) & 0xFFFFFFFF)
        return bytes(h)

    bak_arr = nsze - 1 - arr_blocks
    pmbr = bytearray(BS)
    pmbr[446:462] = struct.pack("<BBBBBBBBII", 0, 0, 2, 0, 0xEE, 0xFF, 0xFF, 0xFF, 1, min(nsze * BS // 512 - 1, 0xFFFFFFFF))
    pmbr[510:512] = b"\x55\xaa"
    return {0: bytes(pmbr), 1: header(1, nsze - 1, 2).ljust(BS, b"\0"), 2: bytes(arr), bak_arr: bytes(arr),
            nsze - 1: header(nsze - 1, 1, bak_arr).ljust(BS, b"\0")}, parts


def write_image(path, nsze, winre_attrs=0):
    blocks, parts = build(nsze, winre_attrs)
    with open(path, "wb") as f:
        f.truncate(nsze * BS)
        for lba, data in blocks.items():
            f.seek(lba * BS)
            f.write(data)
    return parts


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("out")
    ap.add_argument("--nsze", type=int, default=32 * 1024 * 1024)
    ap.add_argument("--winre-attrs", type=lambda s: int(s, 0), default=0)
    a = ap.parse_args()
    write_image(a.out, a.nsze, a.winre_attrs)
    print("nsze=%d bs=%d" % (a.nsze, BS))
