#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Renumber the user-varying Location decorations of a SPIR-V module to a dense 0..n-1 range per
storage class (Input / Output), keeping their order.

Why: dxil-spirv numbers varyings by the DXIL signature register (SV_Position takes register 0 of a
pixel shader's input, so COLOR0 is `Location 1`; a vertex shader writing COLOR0 as its first user
output also says `Location 1`).  Our back end's vertex ABI (tools/agx3c/frag/vertex.py, Base.abi_out)
counts user varyings from 0 (`layout(location = 0) out vec4` is the colour of the captured block),
the glslang source of the same shader says location 0.  Vertex INPUT locations are not touched
(attribute location = vertex-buffer offset / 0x10 in the captured vs_main: POSITION 0, COLOR 1, which
dxil-spirv already gives).  Only Output of a vertex shader and Input of a fragment shader are
renumbered (`--stage`), the other class is left as it is.

No other word of the module changes.
"""
import argparse
import struct
import sys

OP_ENTRY, OP_DECORATE, OP_VARIABLE = 15, 71, 59
DEC_LOCATION, DEC_BUILTIN = 30, 11
SC_INPUT, SC_OUTPUT = 1, 3


def words_of(b):
    if len(b) % 4 or struct.unpack_from('<I', b, 0)[0] != 0x07230203:
        raise ValueError('not a little-endian SPIR-V module')
    return list(struct.unpack('<%dI' % (len(b) // 4), b))


def normalise(data, stage):
    w = words_of(data)
    cls = SC_OUTPUT if stage == 'vertex' else SC_INPUT
    var_cls, builtin, loc_at = {}, set(), {}
    i = 5
    while i < len(w):
        n, op = w[i] >> 16, w[i] & 0xffff
        if n == 0:
            raise ValueError('zero-length instruction')
        if op == OP_VARIABLE:
            var_cls[w[i + 2]] = w[i + 3]
        elif op == OP_DECORATE:
            if w[i + 2] == DEC_BUILTIN:
                builtin.add(w[i + 1])
            elif w[i + 2] == DEC_LOCATION:
                loc_at[w[i + 1]] = i + 3
        i += n
    ids = sorted((w[p], v) for v, p in loc_at.items() if var_cls.get(v) == cls and v not in builtin)
    mapping = {}
    for rank, (old, v) in enumerate(ids):
        w[loc_at[v]] = rank
        mapping[old] = rank
    return struct.pack('<%dI' % len(w), *w), mapping


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('spv_in')
    ap.add_argument('spv_out')
    ap.add_argument('--stage', choices=['vertex', 'fragment'], required=True)
    a = ap.parse_args(argv)
    out, m = normalise(open(a.spv_in, 'rb').read(), a.stage)
    open(a.spv_out, 'wb').write(out)
    print('%s: %s varying locations renumbered %s' % (a.spv_out, a.stage, m or '(none)'))
    return 0


if __name__ == '__main__':
    sys.exit(main())
