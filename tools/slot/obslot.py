# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Independent Python model of the install slot (openboot/src/obslot.h): pack and parse.

Written from the layout table of the .2 interface text (the comment block of obslot.h), not from obslot.c. The slot is a 0x40000-byte region:
a fixed part of OBSLOT_FIXED bytes (fields, then reserved zero), an area for blobs, and a sha256 trailer over everything before it; `size` is the
number of bytes the hash covers plus the trailer, the region after `size` is zero.

parse(bytes) -> dict | str : a dict (the slot fields, the keys of derive.py's slot plus the rest) or the reason name of the refusal:
slot-empty slot-magic slot-version slot-size slot-hash slot-field.
Versions 1 and 2 are parsed. Version 2 adds, at 2320, `n1_size` (u32), `n1_sha256` (32) and `esp_guid` (16); n1_size != 0 requires both nonzero, n1_size == 0
requires both zero; a v1 slot parses with n1_size 0. pack(fields) writes version fields["version"] (default 1; 2 when n1_size is given).
pack(fields) -> bytes : the region (always REGION_SIZE bytes). reseal(bytes, size=None) -> bytes : rewrite `size` and the trailer after a hand edit.
"""
import hashlib
import struct

MAGIC = b"OBSLOT01"
VERSION = 2
VERSION_V1 = 1
REGION_SIZE = 0x40000
FIXED_SIZE = 0x4000
TP_MAX = REGION_SIZE - FIXED_SIZE
MAX_APPLE = 16
ENTRY = 128

OFF = dict(version=8, size=12, flags=16, install_id=20, vgid=36, disk_guid=52, nguid=68, eui64=84, rsv0=92, nsze=96, lba_bytes=104, mode=108,
           area_first=112, area_last=120, apple_count=128, entries=132, apple_sha256=2180, log_guid=2212, rsv1=2228, log_first=2232,
           log_last=2240, tp_off=2248, tp_size=2252, tp_sha256=2256, sealed_by=2288, rsv2=2320, n1_size=2320, n1_sha256=2324, esp_guid=2356, rsv3=2372)
assert OFF["entries"] + MAX_APPLE * ENTRY == OFF["apple_sha256"]

ZERO = b"\0"


def _u32(b, k):
    return struct.unpack_from("<I", b, OFF[k])[0]


def _u64(b, k):
    return struct.unpack_from("<Q", b, OFF[k])[0]


def pack(f: dict) -> bytes:
    apple = list(f.get("apple_entries", []))
    if len(apple) > MAX_APPLE or any(len(e) != ENTRY for e in apple):
        raise ValueError("apple_entries: at most %d entries of %d bytes" % (MAX_APPLE, ENTRY))
    tp = f.get("tp") or b""
    if len(tp) > TP_MAX:
        raise ValueError("trackpad image over %d bytes" % TP_MAX)
    size = FIXED_SIZE + len(tp) + 32
    ver = f.get("version", VERSION if f.get("n1_size") else VERSION_V1)
    if ver not in (VERSION_V1, VERSION):
        raise ValueError("version must be 1 or 2")
    b = bytearray(REGION_SIZE)
    b[0:8] = MAGIC
    struct.pack_into("<III", b, OFF["version"], ver, size, f.get("flags", 0))
    if ver == VERSION:
        n1_size = f.get("n1_size", 0)
        n1_sha, esp = f.get("n1_sha256", bytes(32)), f.get("esp_guid", bytes(16))
        if len(n1_sha) != 32 or len(esp) != 16:
            raise ValueError("n1_sha256 is 32 bytes, esp_guid is 16 bytes")
        struct.pack_into("<I", b, OFF["n1_size"], n1_size)
        b[OFF["n1_sha256"]:OFF["n1_sha256"] + 32] = n1_sha
        b[OFF["esp_guid"]:OFF["esp_guid"] + 16] = esp
    elif f.get("n1_size") or any(f.get("n1_sha256", b"")) or any(f.get("esp_guid", b"")):
        raise ValueError("n1 fields need version 2")
    for k, n in (("install_id", 16), ("vgid", 16), ("disk_guid", 16), ("nguid", 16), ("eui64", 8)):
        v = f.get(k, bytes(n))
        if len(v) != n:
            raise ValueError("%s must be %d bytes" % (k, n))
        b[OFF[k]:OFF[k] + n] = v
    struct.pack_into("<Q", b, OFF["nsze"], f["nsze"])
    struct.pack_into("<II", b, OFF["lba_bytes"], f.get("lba_bytes", 4096), f["mode"])
    struct.pack_into("<QQ", b, OFF["area_first"], f.get("area_first", 0), f.get("area_last", 0))
    struct.pack_into("<I", b, OFF["apple_count"], len(apple))
    for i, e in enumerate(apple):
        b[OFF["entries"] + i * ENTRY:OFF["entries"] + (i + 1) * ENTRY] = e
    b[OFF["apple_sha256"]:OFF["apple_sha256"] + 32] = hashlib.sha256(b"".join(apple)).digest()
    lg = f.get("log_guid", bytes(16))
    b[OFF["log_guid"]:OFF["log_guid"] + 16] = lg
    struct.pack_into("<QQ", b, OFF["log_first"], f.get("log_first", 0), f.get("log_last", 0))
    if tp:
        struct.pack_into("<II", b, OFF["tp_off"], FIXED_SIZE, len(tp))
        b[OFF["tp_sha256"]:OFF["tp_sha256"] + 32] = hashlib.sha256(tp).digest()
        b[FIXED_SIZE:FIXED_SIZE + len(tp)] = tp
    sb = f.get("sealed_by", "").encode("ascii")
    if len(sb) > 31:
        raise ValueError("sealed_by over 31 bytes")
    b[OFF["sealed_by"]:OFF["sealed_by"] + len(sb)] = sb
    b[size - 32:size] = hashlib.sha256(bytes(b[:size - 32])).digest()
    return bytes(b)


def reseal(b: bytes, size=None) -> bytes:
    """Set `size` (default: the current one), zero what lies behind it, rewrite the trailer."""
    b = bytearray(b)
    if size is None:
        size = _u32(b, "size")
    struct.pack_into("<I", b, OFF["size"], size)
    b[size:] = bytes(len(b) - size)
    b[size - 32:size] = hashlib.sha256(bytes(b[:size - 32])).digest()
    return bytes(b)


def parse(b: bytes):
    if not b or not any(b[:REGION_SIZE]):
        return "slot-empty" if b else "slot-size"
    if len(b) < OFF["install_id"]:
        return "slot-size"
    if b[:8] != MAGIC:
        return "slot-magic"
    ver = _u32(b, "version")
    if ver not in (VERSION_V1, VERSION):
        return "slot-version"
    size = _u32(b, "size")
    if size < FIXED_SIZE + 32 or size > REGION_SIZE or size > len(b):
        return "slot-size"
    if hashlib.sha256(b[:size - 32]).digest() != b[size - 32:size]:
        return "slot-hash"
    if len(b) < REGION_SIZE:
        return "slot-size"
    b = bytes(b[:REGION_SIZE])
    s = dict(empty=False, version=ver, size=size, flags=_u32(b, "flags"))
    rsv = OFF["rsv3"] if ver == VERSION else OFF["rsv2"]
    if s["flags"] or _u32(b, "rsv0") or _u32(b, "rsv1") or any(b[rsv:FIXED_SIZE]) or any(b[size:]):
        return "slot-field"
    s["n1_size"], s["n1_sha256"], s["esp_guid"] = 0, bytes(32), bytes(16)
    if ver == VERSION:
        s["n1_size"] = _u32(b, "n1_size")
        s["n1_sha256"] = b[OFF["n1_sha256"]:OFF["n1_sha256"] + 32]
        s["esp_guid"] = b[OFF["esp_guid"]:OFF["esp_guid"] + 16]
        if s["n1_size"]:
            if not any(s["n1_sha256"]) or not any(s["esp_guid"]):
                return "slot-field"
        elif any(s["n1_sha256"]) or any(s["esp_guid"]):
            return "slot-field"
    for k, n in (("install_id", 16), ("vgid", 16), ("disk_guid", 16), ("nguid", 16), ("eui64", 8)):
        s[k] = b[OFF[k]:OFF[k] + n]
    s["nsze"] = _u64(b, "nsze")
    s["lba_bytes"] = _u32(b, "lba_bytes")
    s["mode"] = _u32(b, "mode")
    s["area_first"], s["area_last"] = _u64(b, "area_first"), _u64(b, "area_last")
    n = _u32(b, "apple_count")
    if s["lba_bytes"] != 4096 or s["mode"] > 2 or s["area_first"] > s["area_last"] or n > MAX_APPLE:
        return "slot-field"
    if s["mode"] != 0 and not s["nsze"]:
        return "slot-field"
    if s["mode"] != 0 and (s["vgid"] == bytes(16) or s["disk_guid"] == bytes(16)):
        return "slot-field"
    ents = [b[OFF["entries"] + i * ENTRY:OFF["entries"] + (i + 1) * ENTRY] for i in range(MAX_APPLE)]
    if any(any(e) for e in ents[n:]):
        return "slot-field"
    s["apple_entries"] = ents[:n]
    s["apple_sha256"] = b[OFF["apple_sha256"]:OFF["apple_sha256"] + 32]
    if hashlib.sha256(b"".join(ents[:n])).digest() != s["apple_sha256"]:
        return "slot-field"
    s["log_guid"] = b[OFF["log_guid"]:OFF["log_guid"] + 16]
    s["log_first"], s["log_last"] = _u64(b, "log_first"), _u64(b, "log_last")
    if s["mode"] == 2:
        if s["log_guid"] == bytes(16) or s["log_first"] > s["log_last"]:
            return "slot-field"
    elif s["log_guid"] != bytes(16) or s["log_first"] or s["log_last"]:
        return "slot-field"
    s["tp_off"], s["tp_size"] = _u32(b, "tp_off"), _u32(b, "tp_size")
    s["tp_sha256"] = b[OFF["tp_sha256"]:OFF["tp_sha256"] + 32]
    s["tp"] = None
    if s["tp_size"] == 0:
        if s["tp_off"] or any(s["tp_sha256"]):
            return "slot-field"
    else:
        if s["tp_size"] > TP_MAX or s["tp_off"] < FIXED_SIZE or s["tp_off"] + s["tp_size"] > size - 32:
            return "slot-field"
        s["tp"] = b[s["tp_off"]:s["tp_off"] + s["tp_size"]]
        if hashlib.sha256(s["tp"]).digest() != s["tp_sha256"]:
            return "slot-field"
    raw = b[OFF["sealed_by"]:OFF["sealed_by"] + 32]
    if raw[31] != 0:
        return "slot-field"
    s["sealed_by"] = raw.split(ZERO, 1)[0].decode("ascii", "replace")
    s["sha256"] = b[size - 32:size]
    return s
