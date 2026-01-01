#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Reference placement of a program pack by the Python reader (tools/agxgen blobpack.place), for the C reader's test (tests/agxumd_host/test_progpack.c).

  pack_place_ref.py <pack> [--agxgen DIR]     one line per item: <local> <length> <crc32 of the placed bytes, 8 hex digits>

The address plan is a fixed arbitrary one (so that every site is re-encoded to a value that differs from the canonical one) and is mirrored in the C test:
  role_va(role) = 0 for VA0, 2^40 for USC, else 2^40 + 0x1000000 * (1 + crc32(role) % 200)
  record_va(store name) = role_va(role of the first item with that store name) + that item's offset
Parameter sites keep the pack's own target offsets (param_targets = None)."""
import os
import sys
import zlib


def main(argv):
    root = '~/the generator tree'
    args = argv[1:]
    if '--agxgen' in args:
        i = args.index('--agxgen')
        root = args[i + 1]
        del args[i:i + 2]
    sys.path.insert(0, root)
    from tools.agxgen import blobpack
    with open(args[0], 'rb') as f:
        pk = blobpack.Pack(f.read())

    def role_va(r):
        if r == 'VA0':
            return 0
        if r == 'USC':
            return 1 << 40
        return (1 << 40) + 0x1000000 * (1 + zlib.crc32(r.encode()) % 200)
    roles = {s['role'] for s in pk.sites} | {it['role'] for it in pk.items}
    rv = {r: role_va(r) for r in roles}
    rec = {}
    for it in pk.items:
        rec.setdefault(it['name'], rv[it['role']] + it['offset'])
    for it in pk.items:
        b = blobpack.place(pk, it, rv, rec)
        print('%s %d %08x' % (it['local'], len(b), zlib.crc32(b) & 0xffffffff))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
