#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Item 2: runs test_text_bytes (C text -> typed -> bytes) on the compiler corpus; the rows where the corpus bytes are the CAPTURED bytes (U-destination copies, E21.1: the black box drops the
token) are asked of the black box itself: the C bytes must equal the black box's bytes for the same text.
    python3 run_text_bytes.py BUILD/test_text_bytes [./scratch/agx3enc-corpus/compiler.tsv]"""
import os, re, subprocess, sys
sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(__file__), '../../../..')))
from tools.agx3c.asm import blackbox as BB
exe = sys.argv[1]
corpus = sys.argv[2] if len(sys.argv) > 2 else './scratch/agx3enc-corpus/compiler.tsv'
out = subprocess.run([exe, corpus], capture_output=True, text=True).stdout
print(out.splitlines()[-1])
bad = 0
n = 0
for ln in out.splitlines():
    m = re.match(r'DIFF (.*)  bb=([0-9a-f]+)  c=([0-9a-f]+)$', ln)
    if not m:
        continue
    n += 1
    bb = BB.tool_asm(m.group(1) + '\n').hex()
    if bb != m.group(3):
        bad += 1
        print('C differs from the black box:', m.group(1), bb, m.group(3))
print('rows whose corpus bytes are captured bytes: %d; of them equal to the black box output for the same text: %d' % (n, n - bad))
sys.exit(1 if bad else 0)
