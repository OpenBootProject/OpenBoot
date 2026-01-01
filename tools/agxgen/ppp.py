#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen PPP state records: typed decode / encode by record header word, and the header presence-bit fit.

A PPP record is reached through a stream pair {size in words << 8 | VA hi, VA lo}; its word 0 is the record header.  One generated struct
(agx3_cmd.xml) per observed header value; `RECORDS` maps header -> struct name.

Header word as a presence mask (task T4 question): the word count of a record is (1 + sum of per-bit payload weights) if the header is a
presence mask.  `fit_presence_weights` solves that linear system exactly over the observed (header, words) pairs.  Result over the three
corpora (see tests/test_ppp.py): the system has as many independent equations as it has solved bit groups, so it is consistent but NOT
over-determined, i.e. it cannot confirm the model; the only extra equation (header 0x00840001, 5 words, bits 0+18+23) contradicts it
(bit 0 is 5 words in 0x00000001); and the same bits (5, 6, 25) carry words of different meaning in FR (0x020000e0) and FR2 (0x02000062).
Hence one struct per observed header value; the fitted weights are kept here only as documentation (WEIGHT_GROUPS).
"""
import struct
from fractions import Fraction

try:
    from .gen import agx3_pack as P
except ImportError:                        # run as a script from tools/agxgen
    from gen import agx3_pack as P

RECORDS = {
    0x00000001: 'PppPassInit',
    0x000000e1: 'PppRec000000e1',
    0x00000300: 'PppIpf',
    0x00000400: 'PppRec00000400',
    0x00003000: 'PppViewport',
    0x00007000: 'PppViewportArray2',
    0x00800000: 'PppCull',
    0x00840001: 'PppRec00840001',
    0x00840002: 'PppRec00840002',
    0x01000000: 'PppFs',
    0x02000062: 'PppFr2',
    0x020000e0: 'PppFr',
    0x0c280000: 'PppOs',
    0x10100000: 'PppVaryingCounts',
    0x13d03760: 'PppFullState',
    0x13d03762: 'PppFullState',
}

# Stream order of the state records that open every pass (Q2 / Q6, 271 of 271 scenes): the constant block, then the two full-state records
PASS_STATE_RECORD_ORDER = (0x00000001, 0x13d03762, 0x13d03760)


def viewport_header(n):
    """header token of the viewport record for n viewports (Q8): 0x3000 for one, 0x7000 for two (r3_scis_array); other counts are not covered by any scene"""
    try:
        return {1: P.ENUMS['ViewportToken']['OneViewport'], 2: P.ENUMS['ViewportToken']['TwoViewports']}[n]
    except KeyError:
        raise PppError('no header token known for %r viewports' % (n,))


# presence-bit groups whose word sum is fixed by the corpus when the header is read as a mask (payload words, header excluded)
WEIGHT_GROUPS = {
    (0,): 5, (1,): 0, (5, 6): 2, (7,): 2, (8, 9): 4, (10,): 2, (12, 13): 9, (14,): 8, (18,): 1,
    (19, 21, 26, 27): 4, (20, 28): 4, (22,): 2, (23,): 1, (24,): 6, (25,): 2,
}


class PppError(ValueError):
    pass


def record_class(header):
    try:
        return getattr(P, RECORDS[header])
    except KeyError:
        raise PppError('PPP record header %08x not in the corpus table' % header)


def decode_record(data, symbolizer=None):
    """data = the record's bytes (size words * 4); returns the typed object. The size must equal the struct size."""
    if len(data) < 4 or len(data) % 4:
        raise PppError('record of %d bytes' % len(data))
    h = struct.unpack_from('<I', data, 0)[0]
    cls = record_class(h)
    n = cls.SIZE
    if n != len(data):
        raise PppError('record %08x: %d bytes, struct %s is %d' % (h, len(data), cls.__name__, n))
    return cls.unpack(data, symbolizer)


def encode_record(obj, addr_map=None):
    """-> (bytes, relocs)"""
    return obj.pack_ex(addr_map or {})


def fit_presence_weights(observed):
    """observed: {header: total words including the header}. Reads each header as a presence mask with a fixed word weight per set bit.
    Returns (solved, free, residual): solved = {bit-group tuple: payload words} (bits that cannot be separated come out as one group),
    free = bits not constrained at all (none when every bit appears), residual = the equations the solution cannot satisfy.
    Exact (Fractions); no data access."""
    bits = sorted({b for h in observed for b in range(32) if h >> b & 1})
    rows = [[Fraction(h >> b & 1) for b in bits] + [Fraction(n - 1)] for h, n in sorted(observed.items())]
    m = len(bits)
    r = 0
    piv = []
    for c in range(m):
        p = next((i for i in range(r, len(rows)) if rows[i][c] != 0), None)
        if p is None: continue
        rows[r], rows[p] = rows[p], rows[r]
        rows[r] = [x / rows[r][c] for x in rows[r]]
        for i in range(len(rows)):
            if i != r and rows[i][c] != 0:
                f = rows[i][c]
                rows[i] = [a - f * b for a, b in zip(rows[i], rows[r])]
        piv.append(c)
        r += 1
    solved = {}
    for i in range(r):
        grp = tuple(bits[c] for c in range(m) if rows[i][c] != 0)
        solved[grp] = rows[i][m]
    residual = [rows[i][m] for i in range(r, len(rows)) if rows[i][m] != 0]
    return solved, residual
