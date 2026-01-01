#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# usage: analyze.py <capdir>   -- find CDM launch (word3 0x40000001 with 0x60000160 barrier/0x40000000 end) and ESL end markers
import sys, glob, struct, os
d = sys.argv[1]
for f in sorted(glob.glob(os.path.join(d, 'd*', '*.bin'))):
    b = open(f, 'rb').read()
    n = len(b) // 4
    w = struct.unpack('<%dI' % n, b[:n*4])
    for i in range(n - 12):
        # 10-word launch: w[i+3] low default 0x40000001, then barrier 0x60000160 at i+10
        if (w[i+3] & 0xff000001) == 0x40000001 and w[i+10] == 0x60000160 and w[i] >> 29 == 0:
            print(f, hex(i*4), ' '.join('%08x' % x for x in w[max(0,i-4):i+14]))
