# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Trackpad (multi-touch) firmware image: mtfw payload plist -> CBOR blob.

The encoder mirrors AppleHIDTransportBootloaderCBOR::encodeObject as implemented in tools/ui/gen_mtfw_blob.py
(kept byte-identical; tests/installer_host/test_obfwextract.py compares both on synthetic input).
"""
import os
import sys
from typing import Any, Dict, List, Optional

ALIGN_TAG = 0xD3
DATA_ALIGN = 4
PERSONALITY_PREFIX = "C1FD"


class MtfwError(ValueError):
    pass


def varuint_size(v: int) -> int:
    if v < 0:
        raise MtfwError("negative")
    if v < 0x18:
        return 1
    if v < 0x100:
        return 2
    if v < 0x10000:
        return 3
    if v >> 32 == 0:
        return 5
    return 9


def head(major_bits: int, v: int) -> bytes:
    n = varuint_size(v)
    if n == 1:
        return bytes([major_bits | v])
    return bytes([major_bits | {2: 0x18, 3: 0x19, 5: 0x1A, 9: 0x1B}[n]]) + v.to_bytes(n - 1, "big")


def align_pad(pos: int, length: int, align: int = DATA_ALIGN) -> int:
    return (align - 1) & -(pos + varuint_size(length))


def encode(obj: Any, out: Optional[bytearray] = None) -> bytearray:
    if out is None:
        out = bytearray()
    if isinstance(obj, bool):
        out.append(0xF5 if obj else 0xF4)
    elif isinstance(obj, int):
        if obj < 0 or obj >= 1 << 32:
            raise MtfwError("integer %d not representable (unsigned 32-bit only)" % obj)
        out += head(0x00, obj)
    elif isinstance(obj, str):
        raw = obj.encode("utf-8") + b"\x00"
        out += head(0x60, len(raw))
        out += raw
    elif isinstance(obj, (bytes, bytearray, memoryview)):
        data = bytes(obj)
        out += bytes([ALIGN_TAG]) * align_pad(len(out), len(data))
        out += head(0x40, len(data))
        out += data
    elif isinstance(obj, (list, tuple)):
        out += head(0x80, len(obj))
        for item in obj:
            encode(item, out)
    elif isinstance(obj, dict):
        out += head(0xA0, len(obj))
        for k, v in obj.items():
            if not isinstance(k, str):
                raise MtfwError("map keys must be strings")
            encode(k, out)
            encode(v, out)
    else:
        raise MtfwError("cannot encode %s" % type(obj).__name__)
    return out


def plist_to_blob(plist: Dict[str, Any]) -> bytes:
    """The blob for the one C1FD* personality array of a parsed mtfw payload."""
    keys = [k for k in plist if k.startswith(PERSONALITY_PREFIX)]
    if len(keys) != 1:
        raise MtfwError("expected exactly one %s* personality, found %d" % (PERSONALITY_PREFIX, len(keys)))
    arr = plist[keys[0]]
    if not isinstance(arr, list) or not arr:
        raise MtfwError("personality is not a non-empty array")
    for e in arr:
        if isinstance(e, dict) and "Requirements" in e:
            raise MtfwError("Requirements filtering is not implemented")
    return bytes(encode(arr))


def check_blob(blob: bytes) -> int:
    """Structure check: a CBOR definite array head whose length is plausible. Returns the entry count."""
    if not blob:
        raise MtfwError("empty blob")
    b0 = blob[0]
    if b0 >> 5 != 4:
        raise MtfwError("blob is not a CBOR array")
    info = b0 & 0x1F
    if info < 0x18:
        n = info
    elif info in (0x18, 0x19, 0x1A, 0x1B):
        sz = 1 << (info - 0x18)
        if len(blob) < 1 + sz:
            raise MtfwError("truncated array head")
        n = int.from_bytes(blob[1:1 + sz], "big")
    else:
        raise MtfwError("indefinite array")
    if n == 0 or n > len(blob):
        raise MtfwError("implausible entry count")
    return n


def payload_to_blob(payload: bytes) -> bytes:
    sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
    try:
        import ui_mtp_mtfw as M
    finally:
        sys.path.pop(0)
    try:
        parsed = M.parse_mtfw(payload)
    except ValueError as e:
        raise MtfwError(str(e))
    blob = plist_to_blob(parsed)
    check_blob(blob)
    return blob
