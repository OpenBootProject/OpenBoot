#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Offline tool of the agxumd shader cache (win/gpu/agxumd/agxumd_gen.h, file format AGXSHC01).

  agxumd_shcache.py key FILE                    print the cache key of the bytes of FILE: FNV-1a 64, 16 hex digits (same as agx_shader_key)
  agxumd_shcache.py build OUT [--vs SRC=REC]... [--ps SRC=REC]...
                                                write the cache OUT; SRC = the file whose bytes the runtime would hand over (its hash is the key),
                                                REC = a code record of our compiler (./scratch/agx3c-build/s2/*.rec.bin); --vs vertex stage, --ps fragment
  agxumd_shcache.py dump FILE                   list the entries

The records are the compiler's output and contain captured bytes (templates of Apple's user-driver code): the cache is a build product, never committed.
"""
import struct
import sys
import zlib

MAGIC = b'AGXSHC01'


def key_of(data):
    h = 0xcbf29ce484222325
    for b in data:
        h ^= b
        h = (h * 0x100000001b3) & 0xffffffffffffffff
    return h


def build(entries):
    body = b''
    for key, stage, rec in entries:
        if len(rec) < 0x40 or len(rec) > 0x4000 or len(rec) % 0x40 or struct.unpack_from('<H', rec)[0] != len(rec):
            raise SystemExit('record of %d bytes: not a 0x40-multiple code record whose first u16 is its size' % len(rec))
        body += struct.pack('<QII', key, stage, len(rec)) + rec
        body += b'\0' * (-len(body) % 8)
    total = 32 + len(body)
    return MAGIC + struct.pack('<IIII', 1, len(entries), total, zlib.crc32(body)) + b'\0' * 8 + body


def parse(data):
    assert data[:8] == MAGIC and struct.unpack_from('<I', data, 8)[0] == 1
    n, total, crc = struct.unpack_from('<III', data, 12)
    assert total == len(data) and zlib.crc32(data[32:]) == crc
    off, out = 32, []
    for _ in range(n):
        key, stage, rl = struct.unpack_from('<QII', data, off)
        out.append((key, stage, data[off + 16:off + 16 + rl]))
        off = (off + 16 + rl + 7) & ~7
    assert off == len(data)
    return out


def main(argv):
    if len(argv) >= 3 and argv[1] == 'key':
        print('%016x' % key_of(open(argv[2], 'rb').read()))
        return 0
    if len(argv) >= 3 and argv[1] == 'dump':
        for key, stage, rec in parse(open(argv[2], 'rb').read()):
            print('%016x %s %d bytes' % (key, ('vertex', 'fragment')[stage], len(rec)))
        return 0
    if len(argv) >= 3 and argv[1] == 'build':
        entries = []
        a = argv[3:]
        while a:
            if a[0] not in ('--vs', '--ps') or len(a) < 2 or '=' not in a[1]:
                raise SystemExit(__doc__)
            src, rec = a[1].split('=', 1)
            entries.append((key_of(open(src, 'rb').read()), 0 if a[0] == '--vs' else 1, open(rec, 'rb').read()))
            a = a[2:]
        open(argv[2], 'wb').write(build(entries))
        return 0
    print(__doc__)
    return 2


if __name__ == '__main__':
    sys.exit(main(sys.argv))
