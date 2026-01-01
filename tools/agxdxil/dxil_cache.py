#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Shader cache (AGXSHC01) for real DXIL containers: key = FNV-1a 64 of the REAL container bytes the D3D12 runtime would hand to CreateVertexShader / CreatePixelShader.

    python3 -I tools/agxdxil/dxil_cache.py OUT.bin [--out-dir ./scratch/agxdxil-build/out]

Reads DIR/tri_vs.dxil + DIR/rec/tri_vs.vs.rec.bin and DIR/tri_ps.dxil + DIR/rec/tri_ps.fs.rec.bin (made by dxil2rec.py), checks that each container is a DXBC container with a
DXIL part and a non-zero (signed) digest, and writes the cache with tests/agxumd_host/tools/agxumd_shcache.py's own build() (format unchanged).  The cache holds our compiler's
records (they contain captured template bytes): a build product, never committed.  Prints the key table.  Exit 3 when the inputs are absent (callers skip).
"""
import argparse
import importlib.util
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import dxil2rec  # noqa: E402


def load_shcache():
    p = os.path.join(HERE, '..', '..', 'tests', 'agxumd_host', 'tools', 'agxumd_shcache.py')
    spec = importlib.util.spec_from_file_location('agxumd_shcache', p)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('out')
    ap.add_argument('--out-dir', default='./scratch/agxdxil-build/out')
    a = ap.parse_args(argv)
    sc = load_shcache()
    need = [(0, 'tri_vs.dxil', 'rec/tri_vs.vs.rec.bin'), (1, 'tri_ps.dxil', 'rec/tri_ps.fs.rec.bin')]
    for _s, c, r in need:
        for f in (c, r):
            if not os.access(os.path.join(a.out_dir, f), os.R_OK):
                print('dxil_cache: %s not readable (run tools/agxdxil/dxil2rec.py)' % os.path.join(a.out_dir, f), file=sys.stderr)
                return 3
    entries = []
    for stage, c, r in need:
        blob = open(os.path.join(a.out_dir, c), 'rb').read()
        p = dxil2rec.parts(blob)
        if not any(x[0] == 'DXIL' for x in p) or blob[4:20] == b'\0' * 16:
            raise SystemExit('%s: not a signed DXBC container with a DXIL part' % c)
        key = sc.key_of(blob)
        assert key == dxil2rec.fnv1a64(blob)
        entries.append((key, stage, open(os.path.join(a.out_dir, r), 'rb').read()))
        print('%s  %-6s key %016x  container %d bytes, parts %s' % (c, ('vertex', 'pixel')[stage], key, len(blob), ','.join(x[0] for x in p)))
    open(a.out, 'wb').write(sc.build(entries))
    return 0


if __name__ == '__main__':
    sys.exit(main())
