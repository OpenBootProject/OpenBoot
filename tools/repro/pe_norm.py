#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""pe_norm.py: copy a PE image with its build-time varying header fields zeroed, so two builds of the same sources compare equal.

usage: pe_norm.py <in.sys|.dll|.exe> <out>
       pe_norm.py --inf <in.inf> <out>

Zeroed: COFF TimeDateStamp, optional-header CheckSum, the certificate-table data-directory entry (the file is truncated at the
certificate table when that is at the end), TimeDateStamp of every debug-directory entry, the CodeView RSDS GUID and Age, the
export-directory and resource-directory TimeDateStamp when present. Code and data bytes are never touched.
--inf drops the DriverVer line.
"""
import re
import struct
import sys


def normalise_pe(data: bytes) -> bytes:
    b = bytearray(data)
    if b[:2] != b"MZ":
        raise ValueError("not a PE image (no MZ)")
    pe = struct.unpack_from("<I", b, 0x3C)[0]
    if b[pe:pe + 4] != b"PE\0\0":
        raise ValueError("not a PE image (no PE signature)")
    coff = pe + 4
    nsec, = struct.unpack_from("<H", b, coff + 2)
    opt_size, = struct.unpack_from("<H", b, coff + 16)
    struct.pack_into("<I", b, coff + 4, 0)  # TimeDateStamp
    opt = coff + 20
    magic, = struct.unpack_from("<H", b, opt)
    if magic == 0x20B:
        dd = opt + 112
    elif magic == 0x10B:
        dd = opt + 96
    else:
        raise ValueError("unknown optional-header magic 0x%x" % magic)
    struct.pack_into("<I", b, opt + 64, 0)  # CheckSum
    ndd, = struct.unpack_from("<I", b, dd - 4)
    secs = []
    sec = opt + opt_size
    for i in range(nsec):
        o = sec + 40 * i
        vsize, va, rawsize, rawptr = struct.unpack_from("<IIII", b, o + 8)
        secs.append((va, max(vsize, rawsize), rawptr))

    def rva2off(rva):
        for va, size, raw in secs:
            if va <= rva < va + size:
                return raw + rva - va
        return None

    def entry(i):
        if i >= ndd:
            return 0, 0
        return struct.unpack_from("<II", b, dd + 8 * i)

    # export directory (0): TimeDateStamp at +4
    rva, size = entry(0)
    if rva and size:
        off = rva2off(rva)
        if off is not None and off + 8 <= len(b):
            struct.pack_into("<I", b, off + 4, 0)
    # resource directory (2): TimeDateStamp of the root table at +4
    rva, size = entry(2)
    if rva and size:
        off = rva2off(rva)
        if off is not None and off + 8 <= len(b):
            struct.pack_into("<I", b, off + 4, 0)
    # debug directory (6): entries of 28 bytes; the table is addressed by RVA
    rva, size = entry(6)
    if rva and size:
        off = rva2off(rva)
        if off is not None:
            for k in range(size // 28):
                e = off + 28 * k
                if e + 28 > len(b):
                    break
                struct.pack_into("<I", b, e + 4, 0)  # TimeDateStamp
                typ, dsize, _addr, ptr = struct.unpack_from("<IIII", b, e + 12)
                if typ == 2 and dsize >= 24 and ptr and b[ptr:ptr + 4] == b"RSDS":
                    b[ptr + 4:ptr + 20] = bytes(16)  # GUID
                    struct.pack_into("<I", b, ptr + 20, 0)  # Age
    # certificate table (4): the data-directory entry holds a FILE OFFSET
    cert_off, cert_size = entry(4)
    if cert_off or cert_size:
        struct.pack_into("<II", b, dd + 8 * 4, 0, 0)
        if cert_off and cert_off + cert_size >= len(b) - 8 and cert_off <= len(b):
            del b[cert_off:]
    return bytes(b)


def normalise_inf(data: bytes) -> bytes:
    lines = data.splitlines(keepends=True)
    keep = [ln for ln in lines if not re.match(rb"^\s*DriverVer\s*=", ln)]
    return b"".join(keep)


def main(argv):
    if len(argv) == 4 and argv[1] == "--inf":
        fn, src, dst = normalise_inf, argv[2], argv[3]
    elif len(argv) == 3:
        fn, src, dst = normalise_pe, argv[1], argv[2]
    else:
        sys.stderr.write(__doc__)
        return 64
    with open(src, "rb") as f:
        data = f.read()
    try:
        out = fn(data)
    except ValueError as e:
        sys.stderr.write("pe_norm: %s: %s\n" % (src, e))
        return 1
    with open(dst, "wb") as f:
        f.write(out)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
