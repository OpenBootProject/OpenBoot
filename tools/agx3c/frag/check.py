# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Host check of a compiled fragment program: the interpreter (interp/frag.py) against the plain-Python GLSL evaluator (glsl_eval.py) on a grid of varying values.

For every sample pixel: the varying `col` (location 0) takes a value of the grid, the pixel position and the interpolated 1/w are chosen (1/w = 1, 0.5, 0.25, 2: powers of two, so the
perspective round trip (v / w) * w is exact), the interpreter runs the final listing, the evaluator runs the GLSL source. Compared: the colour BEFORE the pack (the four floats the packs
received; tolerance `ulps` ulp: the compiler may fuse a multiply-add that the source evaluates in two roundings) and the packed rgba8 word (after the pack: each channel within `tol` of the
evaluator's unorm8; 0 for programs without arithmetic).
"""
import json
import random
from typing import List

from tools.agx3c.frag import glsl_eval as G
from tools.agx3c.interp import frag as FR
from tools.agx3c.interp import fp

GRID = [0.0, 0.1, 0.25, 0.3, 0.5, 0.6, 0.75, 0.9, 1.0]
IW = [1.0, 0.5, 0.25, 2.0]


def samples(n=96, seed=7, lo=0.0, hi=1.0, vec=4):
    """a corner / grid / random mix of vec4 values"""
    rnd = random.Random(seed)
    out = [[g] * vec for g in GRID]
    out += [[GRID[(i * 3 + j) % len(GRID)] for j in range(vec)] for i in range(len(GRID))]
    while len(out) < n:
        out.append([round(rnd.uniform(lo, hi), 3) for _ in range(vec)])
    return out[:n]


def ulp_close(a, b, ulps):
    if a == b or (a != a and b != b):
        return True
    ba, bb = fp.f2b(a), fp.f2b(b)
    if (ba ^ bb) >> 31 and abs(a) > 1e-30 and abs(b) > 1e-30:
        return False
    return abs((ba & 0x7fffffff) - (bb & 0x7fffffff)) <= ulps


def check(src_text: str, listing_lines: List[str], info: dict, nsamples=96, tol=1, ulps=8, lo=0.0, hi=1.0, uniforms=None, texfn=None):
    """-> dict(pixels, worst_float_ulps, worst_byte_diff, mismatches=[...]); an empty mismatches list = pass"""
    gl = G.Interp(src_text)
    slots = {v['slot']: (v['location'], v['component']) for v in info['varyings']}
    uses_front = 'gl_FrontFacing' in src_text
    uniforms = uniforms if uniforms is not None else {u['u']: int(u['bits'], 16) for u in info.get('uniforms', [])}
    vals = samples(nsamples, lo=lo, hi=hi) if slots else [[0.0] * 4 for _ in range(16)]
    mism, worst_u, worst_b, n = [], 0, 0, 0
    for s in range(0, len(vals), 32):
        chunk = vals[s:s + 32]
        px = [(7 * (s + i) + 3) % 200 for i in range(len(chunk))]
        py = [(11 * (s + i) + 5) % 120 for i in range(len(chunk))]
        iw = [IW[(s + i) % len(IW)] for i in range(len(chunk))]
        back = [((s + i) // 3) & 1 for i in range(len(chunk))]
        coef = {sl: [fp.f2b(G.f32(chunk[i][comp] * iw[i])) for i in range(len(chunk))] for sl, (loc, comp) in slots.items()}
        m = FR.run(listing_lines, px, py, [fp.f2b(w) for w in iw], coef, back if uses_front else None, uniforms, texfn=texfn)
        for i, v in enumerate(chunk):
            ins = {}
            for name, (ty, loc) in gl.ins.items():
                ins[name] = v[:G.TYPES[ty]]
            ins['gl_FragCoord'] = [px[i] + 0.5, py[i] + 0.5, 0.0, 1.0]
            ins['gl_FrontFacing'] = not back[i]
            ins['__texfn'] = texfn
            ref = gl.run(ins)
            outs = sorted(gl.outs.items(), key=lambda kv: kv[1][1])          # (name, (type, location)): target t = location t
            n += 1
            if m.stores[i] != len(outs) or any(t not in m.words[i] for t in range(len(outs))):
                mism.append((i + s, v, 'lstcol executed %d times for %d targets' % (m.stores[i], len(outs))))
                continue
            for t, (oname, _ol) in enumerate(outs):
                r = (list(ref[oname]) + [0.0, 0.0, 0.0, 1.0])[:4]
                got = m.tprepack[i].get(t)
                if got is None:
                    pp = m.prepack[i]
                    got = list(pp.get('lo', (0, 0))) + list(pp.get('hi', (0, 0)))
                rb = FR.unpack_rgba8(m.words[i][t])
                for k in range(4):
                    if not ulp_close(got[k], r[k], ulps) and abs(got[k] - r[k]) > 1e-6:
                        mism.append((i + s, v, 'target %d component %d before pack: %r, source says %r' % (t, k, got[k], r[k])))
                    d = abs(rb[k] - G.unorm8(r[k]))
                    worst_b = max(worst_b, d)
                    if d > tol:
                        mism.append((i + s, v, 'target %d component %d packed %d, source says %d' % (t, k, rb[k], G.unorm8(r[k]))))
            if m.violations:
                mism.append((i + s, v, 'strict-mode violation %r' % m.violations[0]))
    return {'pixels': n, 'worst_byte_diff': worst_b, 'mismatches': mism[:8], 'count': len(mism)}
