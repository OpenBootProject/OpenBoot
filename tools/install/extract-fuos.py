#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Write the payload of an IM4P (or IMG4) of type fuos: extract-fuos.py <kernelcache.custom.*> -o proxy-e9e9637.bin
The payload must be 5,046,272 bytes (the proxy stage of commit e9e9637) or nothing is written."""
import argparse, hashlib, sys

PROXY_SIZE = 5046272
SEQ, OCT, IA5 = 0x30, 0x04, 0x16


def tlv(b, o):
    tag, n, o = b[o], b[o + 1], o + 2
    if n & 0x80:
        k = n & 0x7F
        n, o = int.from_bytes(b[o:o + k], "big"), o + k
    if o + n > len(b):
        raise ValueError("truncated DER")
    return tag, o, o + n


def items(b, o, end):
    while o < end:
        tag, s, e = tlv(b, o)
        yield tag, s, e
        o = e


def payload(b):
    tag, s, e = tlv(b, 0)
    if tag != SEQ:
        raise ValueError("not DER")
    kids = list(items(b, s, e))
    if kids[0][0] == IA5 and b[kids[0][1]:kids[0][2]] == b"IMG4":
        tag, s, e = kids[1]
        kids = list(items(b, s, e))
    if [k[0] for k in kids[:4]] != [IA5, IA5, IA5, OCT] or b[kids[0][1]:kids[0][2]] != b"IM4P":
        raise ValueError("not an IM4P")
    typ = b[kids[1][1]:kids[1][2]]
    if typ != b"fuos":
        raise ValueError("type %r, not fuos" % typ)
    return b[kids[3][1]:kids[3][2]]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("im4p")
    ap.add_argument("-o", required=True)
    a = ap.parse_args()
    raw = open(a.im4p, "rb").read()
    try:
        data = payload(raw)
    except (ValueError, IndexError) as e:
        sys.exit("extract-fuos: %s" % e)
    if len(data) != PROXY_SIZE:
        sys.exit("extract-fuos: payload is %d bytes, not %d" % (len(data), PROXY_SIZE))
    open(a.o, "wb").write(data)
    print("input  sha256 %s" % hashlib.sha256(raw).hexdigest())
    print("output sha256 %s" % hashlib.sha256(data).hexdigest())


main()
