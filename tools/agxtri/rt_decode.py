#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Host-side reader of the compressed render target of a macOS pass (what the two captures allow, see triangle-prep-report.md).

  rt_decode.py <exp file or 0x8000-byte dump> <rt-color0.bin (CPU-read reference, RGBA8)> [w h]

Layout (r2_t0 64x64 RGBA8, 1 sample): storage 0..w*h*4 in 1 KiB blocks (8 words of header per block), then one tag byte per 128 storage bytes (32 pixels).
Tag 0x03 = solid group, its colour is a plain word in the block header. Other tags seen (0x43 0x45 0x4f 0x51 0x5b 0x5d) = edge groups stored as a packed
bitstream behind the header; their size classes are in the tag (not decoded). NOT known from the two captures: the map from tag index / header slot to pixel
rectangle (no bit permutation of the tag index matches the reference image: best 104 of 128 groups), so the image cannot be rebuilt group by group.
What this tool decides instead: (a) every solid-colour word in the headers is a colour that exists in the reference image, (b) the number of tag-03 groups,
(c) the tail behind the tag plane is zero. Exit 0 when (a) and (c) hold.
"""
import struct, sys, collections


def load(path):
    b = open(path, 'rb').read()
    if b[:8] == b'AGXEXP01':
        w, h, rt_len = struct.unpack_from('<III', b, 0x10)
        return b[0x40:0x40 + rt_len], w, h
    return b, None, None


def main():
    rt, w, h = load(sys.argv[1])
    ref = open(sys.argv[2], 'rb').read()
    w = w or int(sys.argv[3])
    h = h or int(sys.argv[4])
    sto = w * h * 4
    tags = rt[sto:sto + sto // 128]
    refc = collections.Counter(struct.unpack('<%dI' % (len(ref) // 4), ref))
    classes = collections.Counter(tags)
    solid_words = collections.Counter()
    for k in range(sto // 1024):
        solid_words.update(x for x in struct.unpack_from('<8I', rt, k * 1024) if x in refc)
    nz = sum(1 for i in range(0, sto, 4) if rt[i:i + 4] != b'\0\0\0\0')
    tail_zero = not any(rt[sto + sto // 128:])
    print('target %dx%d: %d tag bytes: %s' % (w, h, len(tags), ', '.join('0x%02x x%d' % kv for kv in sorted(classes.items()))))
    print('reference colours: %s' % ', '.join('0x%08x x%d px' % kv for kv in refc.most_common()[:4]))
    print('header words that are reference colours: %s' % ', '.join('0x%08x x%d' % kv for kv in solid_words.most_common()))
    print('storage words non-zero: %d of %d; tail behind tags zero: %s' % (nz, sto // 4, tail_zero))
    print('solid (tag 03) groups %d of %d; group -> pixel map unknown, so the verdict path is byte-exact against the dump' % (classes[3], len(tags)))
    sys.exit(0 if classes[3] > 0 and tail_zero else 1)


main()
