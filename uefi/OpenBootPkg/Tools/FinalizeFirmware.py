#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Finalize OPENBOOT.fd and emit the raw EL2 handoff address manifest."""

import argparse
import json
import re
import struct
from pathlib import Path

import handoff_abi


def u32(data, offset):
    return struct.unpack_from("<I", data, offset)[0]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--fd", type=Path, required=True)
    parser.add_argument("--sec-map", type=Path, required=True)
    parser.add_argument("--sec-autogen", type=Path, required=True)
    parser.add_argument("--sec-image", type=Path, required=True)
    parser.add_argument("--edk2-revision", required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()

    map_text = args.sec_map.read_text()
    match = re.search(r"BaseAddress=0x([0-9A-Fa-f]+), EntryPoint=0x([0-9A-Fa-f]+)", map_text)
    if not match:
        raise ValueError("SEC map has no fixed BaseAddress/EntryPoint")
    sec_base, entry = (int(value, 16) for value in match.groups())

    autogen = args.sec_autogen.read_text()
    def pcd(name, width):
        value = re.search(rf"#define _PCD_VALUE_{name}\s+0x([0-9A-Fa-f]+)", autogen)
        if not value:
            raise ValueError(f"missing {name}")
        return int(value.group(1), 16)

    fd_base = pcd("PcdFdBaseAddress", 64)
    fd_size = pcd("PcdFdSize", 32)
    fv_base = pcd("PcdFvBaseAddress", 64)
    fv_size = pcd("PcdFvSize", 32)
    if sec_base < fd_base or sec_base >= fd_base + fd_size:
        raise ValueError("SEC base is outside the FD")
    if entry < fd_base + 0x10000 or entry >= fd_base + 0x20000 or entry & 3:
        raise ValueError(f"invalid SEC entry offset {entry - fd_base:#x}")

    image = args.sec_image.read_bytes()
    pe = u32(image, 0x3C)
    if image[:2] != b"MZ" or image[pe:pe + 4] != b"PE\0\0" or struct.unpack_from("<H", image, pe + 4)[0] != 0xAA64:
        raise ValueError("SEC is not an AArch64 PE/COFF image")

    fd = bytearray(args.fd.read_bytes())
    if len(fd) != fd_size:
        raise ValueError(f"FD size {len(fd):#x} does not match PCD {fd_size:#x}")
    branch_offset = entry - fd_base
    branch = 0x14000000 | ((branch_offset >> 2) & 0x03FFFFFF)
    struct.pack_into("<I", fd, 4, branch)
    args.fd.write_bytes(fd)

    manifest = {
        "format": "OpenBootUefiHandoffAddresses/1",
        "edk2_revision": args.edk2_revision,
        "firmware_base": fd_base,
        "firmware_size": fd_size,
        "firmware_entry": entry,
        "sec_fv_base": sec_base,
        "fv_base": fv_base,
        "fv_size": fv_size,
        "handoff_size": 296,
        "handoff_version": 1,
        # the record sizes/versions the validator in this FD accepts (handoff_abi.py check refuses an EL2 object built from a different header)
        "ext_abi": handoff_abi.table(handoff_abi.read_header(handoff_abi.HEADER)),
    }
    args.output.write_text(json.dumps(manifest, indent=2) + "\n")
    print(f"OpenBoot SEC entry: {entry:#x} (FD+{branch_offset:#x})")


if __name__ == "__main__":
    main()
