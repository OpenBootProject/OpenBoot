#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Write tripwire for the Windows Setup QEMU run.

The VM disk is opened through QEMU's `blklogwrites` driver, which appends every write, write-zeroes and discard to a log
(dm-log-writes layout). This tool reads that log and reports every write that touches the GPT areas: LBA 0-5 at the start and the
last six LBAs (backup array and backup header) of the disk. It also dumps and diffs the partition entries of two disk images.

    gptwatch.py report --log writes.log --nsze N [--bs 4096] [--before disk-before.raw]
    gptwatch.py gpt IMAGE [--bs 4096]
    gptwatch.py diff BEFORE AFTER [--bs 4096]

report exits 1 when a protected area was written, 0 otherwise. A write whose bytes equal the `--before` image is marked
"identical": still a GPT write, but a different finding from a changed table.
"""
import argparse
import struct
import sys
import uuid
import zlib

LOG_MAGIC = 0x6A736677736872
FLAG_FLUSH = 1
FLAG_FUA = 2
FLAG_DISCARD = 4
PROTECT_HEAD = 6  # LBA 0-5: PMBR, header, 4 array blocks
PROTECT_TAIL = 6  # nsze-6 .. nsze-1: backup array (4), backup header, one spare


class LogError(Exception):
    pass


def parse_log(data):
    """Return [(kind, byte_offset, length, payload-or-None)] with kind in write/discard/flush. Walks to the end of the file and
    does not trust the entry count of the header: a killed VM leaves a stale count."""
    if not data:
        return []  # blklogwrites writes the header with the first record: an empty file is a run without writes
    if len(data) < 28:
        raise LogError("log shorter than its header")
    if struct.unpack_from("<Q", data, 0)[0] != LOG_MAGIC:
        raise LogError("bad log magic")
    sector = struct.unpack_from("<I", data, 24)[0]
    if sector < 512 or sector & (sector - 1):
        raise LogError("bad log sector size %d" % sector)
    out = []
    pos = sector
    while pos + 32 <= len(data):
        lba, nsec, flags, _dlen = struct.unpack_from("<4Q", data, pos)
        pos += sector
        if flags & FLAG_FLUSH and not nsec:
            out.append(("flush", 0, 0, None))
            continue
        if flags & FLAG_DISCARD:
            out.append(("discard", lba * sector, nsec * sector, None))
            continue
        n = nsec * sector
        if pos + n > len(data):
            break  # truncated last record: the VM was killed mid-write
        out.append(("write", lba * sector, n, data[pos:pos + n]))
        pos += n
    return out


def protected(nsze, bs):
    if nsze <= PROTECT_HEAD + PROTECT_TAIL:
        raise ValueError("disk too small")
    return [(0, PROTECT_HEAD * bs), ((nsze - PROTECT_TAIL) * bs, nsze * bs)]


def violations(entries, nsze, bs=4096, before=None):
    """Writes and discards that overlap a protected area. before: bytes-like image (or None) to flag identical rewrites."""
    areas = protected(nsze, bs)
    bad = []
    for kind, off, n, payload in entries:
        if kind == "flush" or n == 0:
            continue
        for a, b in areas:
            if off < b and off + n > a:
                ident = False
                if kind == "write" and before is not None:
                    ident = bytes(before[off:off + n]) == payload
                bad.append({"kind": kind, "offset": off, "length": n, "lba": off // bs,
                            "area": "head" if a == 0 else "tail", "identical": ident})
                break
    return bad


def read_gpt(img, bs=4096):
    """Parse the primary GPT of a bytes-like image. Returns (header dict, [entry dict])."""
    h = bytes(img[bs:bs + 92])
    if h[:8] != b"EFI PART":
        raise ValueError("no GPT header at LBA 1")
    (_rev, _hsz, crc, _res, cur, bak, first, last, guid, arr, n, esz, acrc) = struct.unpack_from("<IIIIQQQQ16sQIII", h, 8)
    hdr = {"crc": crc, "my_lba": cur, "alt_lba": bak, "first_usable": first, "last_usable": last,
           "disk_guid": str(uuid.UUID(bytes_le=guid)), "entries": n, "entry_size": esz, "array_crc": acrc,
           "array_lba": arr}
    raw = bytes(img[arr * bs:arr * bs + n * esz])
    ents = []
    for i in range(n):
        e = raw[i * esz:(i + 1) * esz]
        if e[:16] == b"\0" * 16:
            continue
        t, u, f, l, attr = struct.unpack_from("<16s16sQQQ", e, 0)
        ents.append({"index": i, "type": str(uuid.UUID(bytes_le=t)), "uniq": str(uuid.UUID(bytes_le=u)),
                     "first": f, "last": l, "attrs": attr,
                     "name": e[56:128].decode("utf-16-le", "replace").rstrip("\0")})
    z = bytearray(h)
    z[16:20] = b"\0\0\0\0"
    hdr["header_crc_ok"] = (zlib.crc32(bytes(z)) & 0xFFFFFFFF) == crc
    hdr["array_crc_ok"] = (zlib.crc32(raw) & 0xFFFFFFFF) == acrc
    return hdr, ents


def diff_gpt(a, b, bs=4096):
    ha, ea = read_gpt(a, bs)
    hb, eb = read_gpt(b, bs)
    out = []
    for k in ("disk_guid", "first_usable", "last_usable", "entries"):
        if ha[k] != hb[k]:
            out.append("header %s: %s -> %s" % (k, ha[k], hb[k]))
    ma = {e["index"]: e for e in ea}
    mb = {e["index"]: e for e in eb}
    for i in sorted(set(ma) | set(mb)):
        if ma.get(i) != mb.get(i):
            out.append("entry %d: %s -> %s" % (i, ma.get(i), mb.get(i)))
    return out


def _mmap(path):
    import mmap
    f = open(path, "rb")
    return mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("report")
    r.add_argument("--log", required=True)
    r.add_argument("--nsze", required=True, type=int)
    r.add_argument("--bs", type=int, default=4096)
    r.add_argument("--before")
    g = sub.add_parser("gpt")
    g.add_argument("image")
    g.add_argument("--bs", type=int, default=4096)
    d = sub.add_parser("diff")
    d.add_argument("before")
    d.add_argument("after")
    d.add_argument("--bs", type=int, default=4096)
    a = ap.parse_args(argv)
    if a.cmd == "report":
        ent = parse_log(open(a.log, "rb").read())
        before = _mmap(a.before) if a.before else None
        bad = violations(ent, a.nsze, a.bs, before)
        nw = sum(1 for e in ent if e[0] == "write")
        print("tripwire: %d log records, %d writes, %d GPT-area hits" % (len(ent), nw, len(bad)))
        for v in bad:
            print("tripwire: HIT %s %s lba=%d len=%d%s" % (v["area"], v["kind"], v["lba"], v["length"],
                                                          " identical-bytes" if v["identical"] else ""))
        return 1 if bad else 0
    if a.cmd == "gpt":
        h, es = read_gpt(_mmap(a.image), a.bs)
        print(h)
        for e in es:
            print(e)
        return 0
    lines = diff_gpt(_mmap(a.before), _mmap(a.after), a.bs)
    for ln in lines:
        print(ln)
    print("gpt diff: %d differences" % len(lines))
    return 1 if lines else 0


if __name__ == "__main__":
    sys.exit(main())
