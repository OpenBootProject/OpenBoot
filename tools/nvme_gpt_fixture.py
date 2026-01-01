#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Turn the `gpt-hex:` lines of a console or `monitor nvme gpt-hex` capture back into the bytes of struct gpt_raw.

usage: python3 -I nvme_gpt_fixture.py <console.txt> <out.bin>

out.bin is bak_arr_lba and bak_hdr_lba (two u64 LE) followed by the 11 blocks of 4096 bytes. Fails (exit 1, nothing written) when a
line of the 11 x 128 is missing or appears twice, or when the LBAs do not follow the layout (blocks 0-5 at LBA 0-5, 6-9 on four
consecutive backup array LBAs, 10 the backup header)."""
import re
import struct
import sys

LINE = re.compile(r"gpt-hex: (\d+) lba=([0-9a-f]+) off=([0-9a-f]{4}) ([0-9a-f]{64})\s*$")


def main(src, dst):
    blocks = [bytearray(4096) for _ in range(11)]
    lbas = {}
    seen = set()
    for text in open(src, errors="replace"):
        m = LINE.search(text)
        if not m:
            continue
        idx, lba, off = int(m.group(1)), int(m.group(2), 16), int(m.group(3), 16)
        if idx > 10 or off % 32 or off >= 4096:
            sys.exit("bad line: " + text.strip())
        if (idx, off) in seen:
            sys.exit("duplicate line: block %d offset 0x%04x" % (idx, off))
        if lbas.setdefault(idx, lba) != lba:
            sys.exit("block %d has two LBAs" % idx)
        seen.add((idx, off))
        blocks[idx][off:off + 32] = bytes.fromhex(m.group(4))
    missing = [(i, o) for i in range(11) for o in range(0, 4096, 32) if (i, o) not in seen]
    if missing:
        sys.exit("%d lines missing, first: block %d offset 0x%04x" % (len(missing), *missing[0]))
    bak_arr, bak_hdr = lbas[6], lbas[10]
    want = [0, 1, 2, 3, 4, 5, bak_arr, bak_arr + 1, bak_arr + 2, bak_arr + 3, bak_hdr]
    if [lbas[i] for i in range(11)] != want:
        sys.exit("LBAs do not follow the GPT layout: %s" % [hex(lbas[i]) for i in range(11)])
    with open(dst, "wb") as f:
        f.write(struct.pack("<QQ", bak_arr, bak_hdr))
        for b in blocks:
            f.write(b)


if len(sys.argv) != 3:
    sys.exit(__doc__)
main(sys.argv[1], sys.argv[2])
