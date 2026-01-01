#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Compute the PE Authenticode authentihash (SHA-256) of a driver .sys — the digest the
CKS signing step reproduces in the signature. Standard MS PE signing layout:
headers minus the CheckSum field and the Certificate-Table data-directory entry, then
every section's raw data in section-table order, then zero padding to an 8-byte boundary.
Validated against signify 0.9.3's authentihash on the obbt 1.1.0 package.
Usage: authenticode_digest.py <pe-file>"""
import hashlib
import sys

import pefile


def authenticode_sha256(path):
    pe = pefile.PE(path)
    with open(path, "rb") as f:
        data = f.read()

    oh_off = pe.OPTIONAL_HEADER.get_file_offset()
    checksum_off = oh_off + 64  # CheckSum is at offset 64 in both PE32 and PE32+
    sec_entry_off = pe.OPTIONAL_HEADER.DATA_DIRECTORY[
        pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_SECURITY"]].get_file_offset()

    h = hashlib.sha256()
    h.update(data[:checksum_off])
    h.update(data[checksum_off + 4:sec_entry_off])
    h.update(data[sec_entry_off + 8:pe.OPTIONAL_HEADER.SizeOfHeaders])

    hashed = pe.OPTIONAL_HEADER.SizeOfHeaders
    for section in pe.sections:  # section-table order, per the spec
        if section.SizeOfRawData == 0:
            continue
        h.update(data[section.PointerToRawData:section.PointerToRawData + section.SizeOfRawData])
        hashed += section.SizeOfRawData

    pad = (8 - hashed % 8) % 8
    if pad:
        h.update(data[hashed:hashed + pad])  # the padding bytes are hashed too
    return h.hexdigest().upper()


if __name__ == "__main__":
    print(authenticode_sha256(sys.argv[1]))
