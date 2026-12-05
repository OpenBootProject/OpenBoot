# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Synthetic IM4P / mtfw payload / ftab / IM4M, generated at test time. No Apple bytes."""
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "tools", "obfwextract"))
import img4  # noqa: E402


def ia5(s: str) -> bytes:
    return img4.der(0x16, s.encode())


def im4p(tag: str, payload: bytes) -> bytes:
    return img4.der(0x30, ia5("IM4P") + ia5(tag) + ia5("synthetic") + img4.der(0x04, payload))


def im4m(extra: bytes = b"\x01\x02\x03") -> bytes:
    return img4.der(0x30, ia5("IM4M") + img4.der(0x04, extra))


def mtfw_payload(keys=("C1FD9,9",)) -> bytes:
    ent = ('<dict><key>Address</key><integer size="64">0x10003000</integer>'
           '<key>Mask</key><integer ID="0" size="64">0xffffffff</integer>'
           '<key>Type</key><string ID="1">ReadModifyWrite</string>'
           '<key>Value</key><integer size="64">0x2</integer></dict>'
           '<dict><key>Address</key><integer size="64">0x10003004</integer><key>Mask</key><integer IDREF="0"/>'
           '<key>Type</key><string IDREF="1"/><key>Value</key><integer size="64">0x7</integer></dict>'
           '<dict><key>Binary</key><data>AQIDBAUGBwg=</data></dict>')
    body = "".join("<key>%s</key><array>%s</array>" % (k, ent) for k in keys)
    return ("<dict>%s</dict>" % body).encode()


def ftab(entries: int = 3, size: int = 0x400) -> bytes:
    b = bytearray(size)
    struct.pack_into("<I", b, 0, 0x1A000000)
    b[0x20:0x28] = b"rkosftab"
    struct.pack_into("<I", b, 0x28, entries)
    return bytes(b)
