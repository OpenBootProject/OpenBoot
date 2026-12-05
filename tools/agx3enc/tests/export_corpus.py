#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Export the instruction corpora to flat TSVs for the C host tests (not committed: bulk data stays in ./scratch/agx3enc-corpus).

  capture.tsv   : group  source  id  hex  operands      -- every instruction of every captured (Apple-compiled) shader of the gpudb (insns table)
  ktab.tsv      : group  source  id  hex  operands      -- the 223 hardware-run kernels of win/gpu/agxkmd/core/agx_ktab_data.h, per instruction
  compiler.tsv  : group  source  id  hex  text          -- what the compiler + black box emitted: per-instruction (text, bytes) of the black-box bytes.json files and
                                                           of the s1 / s2 shader products (rec.bin ranges). source = byte source (blackbox / template / capture-verbatim ...)
Columns: group, source, id, hex, text (operand text; for capture.tsv the gpudb's own decoding).
"""
import glob
import json
import os
import sqlite3
import sys

OUT = sys.argv[1] if len(sys.argv) > 1 else './scratch/agx3enc-corpus'
DB = './scratch/gpudb/gpu.sqlite'
KT = 'inventory/enc-ktab-listings-from-dis.tsv'
os.makedirs(OUT, exist_ok=True)


def w(name, rows):
    with open(os.path.join(OUT, name), 'w') as f:
        for r in rows:
            f.write('\t'.join(str(x) for x in r) + '\n')
    print(name, len(rows))


c = sqlite3.connect('file:%s?mode=ro' % DB, uri=True)
sh = {r[0]: (r[1], r[2]) for r in c.execute("select sha256, role, scene from shaders")}
rows = []
for sha, off, oid, mn, ops, ln, bts, corp in c.execute("select shader_sha, offset, opcode_id, mnemonic, operands, length, bytes, corpus from insns order by shader_sha, offset"):
    role = None
    for k, v in sh.items():
        if k.startswith(sha) or sha.startswith(k[:12]):
            role = v[0]
            break
    rows.append(('capture-c%s' % corp, '%s@%d' % (sha, off), oid, bts, '%s %s' % (mn, ops)))
w('capture.tsv', rows)

passed = {r[0] for r in c.execute("select kernel_name from run_kernels where verdict in ('PASS','RETRY_PASS')")}
rows = []
for ln in open(KT):
    if ln.startswith('#') or ln.startswith('kernel\t'):
        continue
    a = ln.rstrip('\n').split('\t')
    kernel, idx, off, length, oid, hx = a[:6]
    dis = a[8]
    ops = dis.split(' ', 1)[1] if ' ' in dis else ''
    rows.append(('ktab-hw-pass' if kernel in passed else 'ktab-no-pass', '%s#%s' % (kernel, idx), oid, hx, 'op%s %s' % (oid, ops)))
w('ktab.tsv', rows)

rows = []
seen = set()
for f in sorted(glob.glob('./scratch/agxgen/**/*.bytes.json', recursive=True)):
    try:
        d = json.load(open(f))
    except Exception:
        continue
    grp = 'blackbox-' + os.path.relpath(os.path.dirname(f), './scratch/agxgen').split('/')[0]
    for i in d.get('instructions', []):
        if not isinstance(i, dict) or 'text' not in i or 'hex' not in i:
            continue
        key = (i['text'], i['hex'])
        if key in seen:
            continue
        seen.add(key)
        rows.append((grp, 'blackbox:' + os.path.basename(f), i['op'], i['hex'], i['text']))
nbb = len(rows)
for f in sorted(glob.glob('./scratch/agx3c-build/s*/*.json')):
    if f.endswith('products.json'):
        continue
    try:
        d = json.load(open(f))
        rec = open(f[:-5] + '.rec.bin', 'rb').read()
    except Exception:
        continue
    if 'bytes' not in d:
        continue
    grp = 'product-' + os.path.basename(os.path.dirname(f))
    for b in d['bytes']:
        if 'from' not in b or 'what' not in b:
            continue
        hx = rec[b['from']:b['to']].hex()
        text = b['what']
        key = (text, hx)
        if key in seen:
            continue
        seen.add(key)
        oid = text.split()[0][2:].split('.')[0]
        rows.append((grp, '%s:%s' % (b.get('source', '?'), os.path.basename(f)), oid, hx, text))
w('compiler.tsv', rows)
print('blackbox', nbb, 'products', len(rows) - nbb)
