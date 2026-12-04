# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Payload of an IM4P (or an IMG4 that wraps one): a read-only DER walk, as tools/install/extract-fuos.py does it.

An installed `kernelcache.custom.<coih>` file is such a wrapper around the boot object. [ASSUMED: the payload is stored
uncompressed, so the object's slot sits at its usual offset inside it. If it is not, the slot reader finds no slot magic
there and refuses; nothing is guessed.]
"""
SEQ, OCT, IA5 = 0x30, 0x04, 0x16


class Im4pError(Exception):
    pass


def _tlv(b, o):
    if o + 2 > len(b):
        raise Im4pError("truncated DER")
    tag, n, o = b[o], b[o + 1], o + 2
    if n & 0x80:
        k = n & 0x7F
        if k == 0 or k > 4 or o + k > len(b):
            raise Im4pError("bad DER length")
        n, o = int.from_bytes(b[o:o + k], "big"), o + k
    if o + n > len(b):
        raise Im4pError("truncated DER")
    return tag, o, o + n


def _items(b, o, end):
    while o < end:
        tag, s, e = _tlv(b, o)
        yield tag, s, e
        o = e


def is_der(data):
    return len(data) > 2 and data[0] == SEQ


def payload(b):
    tag, s, e = _tlv(b, 0)
    if tag != SEQ:
        raise Im4pError("not DER")
    kids = list(_items(b, s, e))
    if kids and kids[0][0] == IA5 and b[kids[0][1]:kids[0][2]] == b"IMG4" and len(kids) > 1:
        tag, s, e = kids[1]
        kids = list(_items(b, s, e))
    if len(kids) < 4 or [k[0] for k in kids[:4]] != [IA5, IA5, IA5, OCT] or b[kids[0][1]:kids[0][2]] != b"IM4P":
        raise Im4pError("not an IM4P")
    return b[kids[3][1]:kids[3][2]]
