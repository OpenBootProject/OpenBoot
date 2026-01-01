# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Strict, minimal DER readers for IM4P (payload container) and IM4M (manifest ticket)."""


class Img4Error(ValueError):
    pass


def der_read(buf: bytes, off: int):
    """Return (tag, value, end). Single-byte tags, definite lengths, bounds checked."""
    if off + 2 > len(buf):
        raise Img4Error("DER truncated")
    tag = buf[off]
    if tag & 0x1F == 0x1F:
        raise Img4Error("multi-byte DER tag")
    first = buf[off + 1]
    off += 2
    if first & 0x80:
        n = first & 0x7F
        if n == 0 or n > 4 or off + n > len(buf):
            raise Img4Error("bad DER length")
        length = int.from_bytes(buf[off:off + n], "big")
        off += n
    else:
        length = first
    end = off + length
    if end > len(buf):
        raise Img4Error("DER element overruns the buffer")
    return tag, buf[off:end], end


def _seq_fields(data: bytes, want: int):
    tag, body, end = der_read(data, 0)
    if tag != 0x30:
        raise Img4Error("outer element is not a SEQUENCE")
    if end != len(data):
        raise Img4Error("trailing bytes after the outer SEQUENCE")
    fields, off = [], 0
    while off < len(body) and len(fields) < want:
        t, v, off = der_read(body, off)
        fields.append((t, v))
    return fields


def parse_im4p(data: bytes):
    """-> (type, version, payload). The payload is returned as stored (compressed payloads are refused)."""
    f = _seq_fields(data, 4)
    if len(f) < 4:
        raise Img4Error("IM4P has fewer than 4 fields")
    (t0, v0), (_, v1), (_, v2), (t3, v3) = f
    if t0 not in (0x16, 0x0C, 0x13) or v0 != b"IM4P":
        raise Img4Error("not an IM4P")
    if t3 != 0x04:
        raise Img4Error("IM4P payload is not an OCTET STRING")
    for magic in (b"bvx", b"complzss"):
        if v3.startswith(magic):
            raise Img4Error("compressed payload")
    return v1.decode("ascii", "replace"), v2.decode("ascii", "replace"), bytes(v3)


def check_im4m(data: bytes) -> None:
    """A manifest ticket: DER SEQUENCE whose first field is IA5String 'IM4M'. Nothing more is claimed."""
    f = _seq_fields(data, 1)
    if not f or f[0][1] != b"IM4M":
        raise Img4Error("not an IM4M")


def der(tag: int, value: bytes) -> bytes:
    n = len(value)
    if n < 0x80:
        h = bytes([tag, n])
    else:
        nb = n.to_bytes((n.bit_length() + 7) // 8, "big")
        h = bytes([tag, 0x80 | len(nb)]) + nb
    return h + value
