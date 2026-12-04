# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Raw GPT reader and writer for the installer (pure, bytes in, bytes out).

Input is the 6 head blocks (LBA 0-5) and the 5 tail blocks (backup array + header) of a 4096-byte-LBA disk, as the
backup step dumps them. Everything is validated (CRCs, geometry, primary == backup); anything odd is a GptError.
`to_view` hands the table to the independent derive model (tools/slot/derive.py).
"""
import os
import struct
import sys
import zlib
from dataclasses import dataclass, replace
from typing import List, Optional, Tuple

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "slot"))
import gptmodel as G  # noqa: E402

LBA = 4096
ESIZE = G.ENTRY_SIZE
ECOUNT = G.ENTRY_COUNT
ALEN = ESIZE * ECOUNT // LBA  # array length in LBAs
HEAD_LBAS = 2 + ALEN  # 6: PMBR, header, array
TAIL_LBAS = ALEN + 1  # 5: backup array, backup header
MIB_LBAS = (1 << 20) // LBA
ZERO16 = b"\0" * 16


class GptError(Exception):
    pass


@dataclass(frozen=True)
class Entry:
    index: int
    raw: bytes

    @property
    def type_guid(self):
        return self.raw[:16]

    @property
    def unique(self):
        return self.raw[16:32]

    @property
    def first(self):
        return struct.unpack_from("<Q", self.raw, 32)[0]

    @property
    def last(self):
        return struct.unpack_from("<Q", self.raw, 40)[0]

    @property
    def name(self):
        return self.raw[56:128].decode("utf-16-le", "replace").rstrip("\0")


@dataclass(frozen=True)
class Gpt:
    nsze: int
    disk_guid: bytes
    entries: Tuple[Entry, ...]  # used entries only, in array order

    @property
    def first_usable(self):
        return HEAD_LBAS

    @property
    def last_usable(self):
        return self.nsze - 1 - ALEN - 1

    def by_unique(self, guid: bytes) -> Optional[Entry]:
        for e in self.entries:
            if e.unique == guid:
                return e
        return None


def check_lba(lba_bytes):
    """Only 4096-byte LBAs are supported; a test image may say otherwise with OB_TEST_IMAGE=1 (never set by the entry point)."""
    if lba_bytes != LBA and os.environ.get("OB_TEST_IMAGE") != "1":
        raise GptError("lba-size: %s-byte LBAs are not supported (4096 only)" % lba_bytes)
    if lba_bytes != LBA:
        raise GptError("lba-size: this reader parses 4096-byte LBAs only, even for test images")


def _hdr(h, my, alt, elba):
    if len(h) < G.HDR_SIZE or h[:8] != b"EFI PART":
        raise GptError("gpt-geometry: no GPT header")
    rev, hsize, crc = struct.unpack_from("<III", h, 8)
    if rev != G.REV or hsize != G.HDR_SIZE:
        raise GptError("gpt-header: unexpected revision or header size")
    raw = bytearray(h[:G.HDR_SIZE])
    struct.pack_into("<I", raw, 16, 0)
    if zlib.crc32(bytes(raw)) & 0xFFFFFFFF != crc:
        raise GptError("gpt-crc: header")
    m, a, fu, lu = struct.unpack_from("<QQQQ", h, 24)
    e_lba, cnt, esz, acrc = struct.unpack_from("<QIII", h, 72)
    if (m, a, e_lba, cnt, esz) != (my, alt, elba, ECOUNT, ESIZE):
        raise GptError("gpt-geometry: header fields do not match the disk geometry")
    return dict(fu=fu, lu=lu, guid=h[56:72], acrc=acrc)


def parse(head: bytes, tail: bytes, nsze: int, lba_bytes: int = LBA) -> Gpt:
    check_lba(lba_bytes)
    if len(head) < HEAD_LBAS * LBA or len(tail) < TAIL_LBAS * LBA:
        raise GptError("gpt-geometry: short dump (need %d head and %d tail blocks)" % (HEAD_LBAS, TAIL_LBAS))
    p = _hdr(head[LBA:2 * LBA], 1, nsze - 1, 2)
    barr = tail[:ALEN * LBA]
    b = _hdr(tail[ALEN * LBA:(ALEN + 1) * LBA], nsze - 1, 1, nsze - 1 - ALEN)
    parr = head[2 * LBA:(2 + ALEN) * LBA]
    for arr, d in ((parr, p), (barr, b)):
        if zlib.crc32(arr) & 0xFFFFFFFF != d["acrc"]:
            raise GptError("gpt-crc: entry array")
    if parr != barr or (p["guid"], p["fu"], p["lu"]) != (b["guid"], b["fu"], b["lu"]):
        raise GptError("gpt-mismatch: primary and backup differ")
    g = Gpt(nsze, p["guid"], tuple(Entry(i, parr[i * ESIZE:(i + 1) * ESIZE]) for i in range(ECOUNT)
                                   if parr[i * ESIZE:i * ESIZE + 16] != ZERO16))
    if (p["fu"], p["lu"]) != (g.first_usable, g.last_usable):
        raise GptError("gpt-geometry: usable range is not the canonical one")
    seen = set()
    for e in g.entries:
        if e.first > e.last or e.first < g.first_usable or e.last > g.last_usable:
            raise GptError("usable: entry %d outside the usable range" % e.index)
        if e.unique in seen or e.unique == ZERO16:
            raise GptError("dup-guid: entry %d" % e.index)
        seen.add(e.unique)
    ents = sorted(g.entries, key=lambda e: e.first)
    for a, c in zip(ents, ents[1:]):
        if c.first <= a.last:
            raise GptError("overlap: entries %d and %d" % (a.index, c.index))
    return g


def parse_dump(data: bytes) -> Gpt:
    """11 blocks: head 6 + tail 5 (the layout of tools/slot gptmodel.load_raw, bare form)."""
    if len(data) != (HEAD_LBAS + TAIL_LBAS) * LBA:
        raise GptError("gpt-geometry: a dump is 11 blocks of 4096 bytes")
    nsze = struct.unpack_from("<Q", data, LBA + 32)[0] + 1
    return parse(data[:HEAD_LBAS * LBA], data[HEAD_LBAS * LBA:], nsze)


def _array(g: Gpt) -> bytes:
    arr = bytearray(ECOUNT * ESIZE)
    for e in g.entries:
        arr[e.index * ESIZE:(e.index + 1) * ESIZE] = e.raw
    return bytes(arr)


def encode(g: Gpt) -> bytes:
    """Inverse of parse_dump (PMBR block is zero)."""
    arr = _array(g)
    pri = G.header(1, g.nsze - 1, g.first_usable, g.last_usable, g.disk_guid, 2, arr)
    bak = G.header(g.nsze - 1, 1, g.first_usable, g.last_usable, g.disk_guid, g.nsze - 1 - ALEN, arr)
    return bytes(LBA) + pri + arr + arr + bak


def to_view(g: Gpt) -> "G.GptView":
    arr = _array(g)
    pri = G.header(1, g.nsze - 1, g.first_usable, g.last_usable, g.disk_guid, 2, arr)
    bak = G.header(g.nsze - 1, 1, g.first_usable, g.last_usable, g.disk_guid, g.nsze - 1 - ALEN, arr)
    return G.GptView(pri, arr, bak, arr)


def with_entries(g: Gpt, entries: List[Entry]) -> Gpt:
    return replace(g, entries=tuple(sorted(entries, key=lambda e: e.index)))


def add_entry(g: Gpt, raw: bytes) -> Gpt:
    """Place raw in the lowest free array slot."""
    used = {e.index for e in g.entries}
    idx = next(i for i in range(ECOUNT) if i not in used)
    return with_entries(g, list(g.entries) + [Entry(idx, raw)])


def usable_range(g: Gpt) -> Tuple[int, int]:
    """Where the installer may place anything: one LBA more conservative than the GPT at the tail
    (LBAs 0-5 and nsze-6..nsze-1 are never touched)."""
    return g.first_usable, g.nsze - 1 - ALEN - 2


def free_gaps(g: Gpt) -> List[Tuple[int, int]]:
    """Free LBA ranges (first, last inclusive) inside the installer's usable range, MiB-aligned inside."""
    lo, hi = usable_range(g)
    out = []
    cur = lo
    for e in sorted(g.entries, key=lambda e: e.first):
        if e.first > cur:
            out.append((cur, e.first - 1))
        cur = max(cur, e.last + 1)
    if cur <= hi:
        out.append((cur, hi))
    res = []
    for f, l in out:
        af = (f + MIB_LBAS - 1) // MIB_LBAS * MIB_LBAS
        al = (l + 1) // MIB_LBAS * MIB_LBAS - 1
        if al >= af:
            res.append((af, al))
    return res
