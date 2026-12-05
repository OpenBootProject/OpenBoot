#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""hist-bg.py: the format colour packs of the history-form background programs (PERF.md 11.7), assembled on Apple's MC emitter and compared with the tables in agxumd_gen1.c.

    ./scratch/agxmetal-g17x/emu/uv/bin/python tools/agxfill/hist-bg.py      (needs unicorn: tools/agx3asm/agx3mcasm.py)

Each table is 40 bytes: the instructions below, `end` (0e 00), zero bytes up to 40.  The rgba8 rows are r2_clrdraw_C_S's captured bytes (code/7c6af222 +0x80, code/3d1c9fb5 +0xd2):
assembling them must give the captured bytes (round trip).  The variants change only the colour pack: packflt mode 0x10 / 0x11 for sRGB (Apple's sRGB epilogue, r_fmt_srgb8),
packflt 14568 + lstcol 13995 #0x12 for rgb10a2 (r_fmt_rgb10a2); the wait field of the first instruction is the rgba8 program's.  Exit 1 on a difference.
"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'agx3asm'))
import agx3mc        # noqa: E402
import agx3mcasm     # noqa: E402

LST_8 = 'op13971 R0, #0x10, #0xf0, #0x0, #0x1, #0x0, #0x0, #0x0'
LST_32 = 'op13995 R0, #0x10, #0x12, #0x0, #0x1, #0x0, #0x0, #0x0'
SEQ = {
    'hist_bg_rgba8': ['op10246 R0L, #0x40, #0x4, U2/4, #0x0, U3/4, #0x0', 'op10246 R0H, #0x0, #0x4, U4/4, #0x0, U5/4, #0x0', LST_8],
    'hist_ld_rgba8': ['op10246 R0L, #0x1000000, #0x4, R0, #0x10, R1, #0x10', 'op10246 R0H, #0x0, #0x4, R2, #0x10, R3, #0x10', LST_8],
    'hist_bg_srgb': ['op10246 R0L, #0x40, #0x10, U2/4, #0x0, U3/4, #0x0', 'op10246 R0H, #0x0, #0x11, U4/4, #0x0, U5/4, #0x0', LST_8],
    'hist_ld_srgb': ['op10246 R0L, #0x1000000, #0x10, R0, #0x10, R1, #0x10', 'op10246 R0H, #0x0, #0x11, R2, #0x10, R3, #0x10', LST_8],
    'hist_bg_rgb10a2': ['op14568 R0, #0x40, #0x8, U2/4, #0x0, U3/4, #0x0, U4/4, #0x0, U5/4, #0x0', LST_32],
    'hist_ld_rgb10a2': ['op14568 R0, #0x1000000, #0x8, R0, #0x10, R1, #0x10, R2, #0x10, R3, #0x10', LST_32],
}
src = open(os.path.join(HERE, '..', '..', 'win', 'gpu', 'agxumd', 'agxumd_gen1.c')).read()
asm = agx3mcasm.McAsm(agx3mc.AGX3MC())
bad = 0
for name, lines in SEQ.items():
    b = b''.join(asm.assemble_line(x) for x in lines) + b'\x0e\x00'
    b += b'\0' * (40 - len(b))
    m = re.search(r'static const uint8_t %s\[HIST_PATCH_LEN\] = \{(.*?)\};' % name, src, re.S)
    t = bytes(int(x, 16) for x in re.findall(r'0x([0-9a-f]{2})', m.group(1))) if m else b''
    t += b'\0' * (40 - len(t))
    ok = t == b
    bad += not ok
    print('%-16s %s %s' % (name, 'equal' if ok else 'DIFFERENT', b.hex()))
sys.exit(1 if bad else 0)
