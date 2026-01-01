# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""GG6S (GG6SPEC 4.1 / 8): AGX3C_STAGE_VS_CS fetch of every vertex format of enum agx3c_vfmt, vertex buffer slots with instance step rates, and the VS stream-output stores (static count:
lists, strips decomposed in D3D11 order, the draw's SO byte offset = append / SetTargets offset, the primitive limit = the overflow rule).  Each kernel runs on the host interpreter; the
reference is the D3D11 conversion of the format (the rules the normal VS fetch's captured unpack forms implement).  Needs AGX3CC and glslangValidator; SKIPs without them."""
import math
import os
import random
import shutil
import struct
import subprocess
import tempfile

import pytest

from tools.agx3c.interp import ktab, runner, textasm

AGX3CC = os.environ.get('AGX3CC', './scratch/agx-gg6s-build/native/agx3cc')
GLSLANG = shutil.which('glslangValidator')
HERE = os.path.dirname(os.path.abspath(__file__))
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not GLSLANG, reason='agx3cc or glslangValidator not available')
GG = hex(0xd3d | 0x10000000)
P_WORDS, SO_PPI, SO_NPRIM, SO_OFF0 = 7, 7, 8, 9


def _f(x):
    return struct.unpack('<I', struct.pack('<f', x))[0]


def _uf(u):
    return struct.unpack('<f', struct.pack('<I', u & 0xffffffff))[0]


def compile_vscs(src, args):
    d = tempfile.mkdtemp()
    spv = os.path.join(d, 'k.spv')
    subprocess.run([GLSLANG, '-V', os.path.join(HERE, 'gg6s', src), '-o', spv], check=True, capture_output=True)
    r = subprocess.run([AGX3CC, '--spirv', '--stage', 'vscs', '--gg', GG, '--listing', '--name', 'k', '-o', d] + args + [spv], capture_output=True, text=True)
    lst = os.path.join(d, 'k.s')
    return r, ([l for l in open(lst).read().splitlines() if l.startswith('op')] if os.path.exists(lst) else None)


def run_kernel(prog, params, bufs, nthreads, heap_words=4096):
    """bufs: kernel slot -> list of 32-bit words (slot 0 = the heap: params at 0); returns the machine and a reader of slot memory"""
    cfg = ktab.Cfg(grid=(64 * ((nthreads + 63) // 64), 1, 1), local=(64, 1, 1), tgmem=0, nin=64, nout=64, nbuf=2)
    k = ktab.Kernel(0, 'vscs', 0, 0, b'', [0] * 64, [0] * 64, cfg)
    m = runner.setup(k, prog=textasm.load(prog))
    base = {s: 0x8000 + 0x4000 * s for s in range(8)}
    put = lambda off, ws: [m.area.__setitem__(slice(off + 4 * i, off + 4 * i + 4), (w & 0xffffffff).to_bytes(4, 'little')) for i, w in enumerate(ws)]
    put(base[0], [0] * heap_words)
    put(base[0], params)
    for s, ws in bufs.items():
        put(base[s], ws)
    for s in range(8):
        a = runner.BASE + base[s]
        m.U[2 * s], m.U[2 * s + 1] = a & 0xffffffff, a >> 32
    m.run()
    rd = lambda s, off, n: [int.from_bytes(m.area[base[s] + off + 4 * i:base[s] + off + 4 * i + 4], 'little') for i in range(n)]
    return m, rd


# ---- formats: (enum, ncomp, bytes, kind) kind: f32 / unorm / snorm / uint / sint / half / u1010102 / ui1010102 / r11g11b10 / bgra ----
FMTS = {
    0: (4, 16, 'f32'), 1: (4, 4, 'unorm8'), 2: (4, 4, 'bgra'), 3: (2, 2, 'unorm8'), 4: (2, 4, 'unorm16'), 5: (2, 4, 'snorm16'), 6: (4, 8, 'unorm16'), 7: (4, 8, 'snorm16'),
    8: (1, 2, 'half'), 9: (2, 4, 'half'), 10: (4, 8, 'half'), 11: (4, 4, 'unorm1010102'), 12: (2, 4, 'sint16'), 13: (2, 4, 'uint16'), 14: (4, 8, 'sint16'), 15: (4, 8, 'uint16'),
    16: (4, 4, 'sint8'), 17: (4, 4, 'uint8'), 18: (4, 4, 'snorm8'), 19: (1, 2, 'uint16'), 20: (1, 2, 'sint16'), 21: (2, 2, 'uint8'), 22: (1, 1, 'unorm8'), 23: (1, 1, 'snorm8'),
    24: (1, 1, 'uint8'), 25: (1, 1, 'sint8'), 26: (2, 2, 'snorm8'), 27: (2, 2, 'sint8'), 28: (1, 2, 'unorm16'), 29: (1, 2, 'snorm16'), 30: (3, 4, 'r11g11b10'), 31: (4, 4, 'uint1010102'),
}
INTEGER = ('uint8', 'sint8', 'uint16', 'sint16', 'uint1010102')


def small_float(x, mbits):
    e, mnt = (x >> mbits) & 0x1f, x & ((1 << mbits) - 1)
    if e == 31:
        return math.inf if mnt == 0 else math.nan
    return (mnt / (1 << mbits)) * 2.0 ** -14 if e == 0 else (1 + mnt / (1 << mbits)) * 2.0 ** (e - 15)


def reference(kind, nc, raw):
    """the 4 values the shader sees for element bytes `raw` (floats or ints), D3D defaults for missing components"""
    u = int.from_bytes(raw, 'little')
    if kind == 'f32':
        v = [struct.unpack('<I', raw[4 * i:4 * i + 4])[0] for i in range(nc)]
        return v + [0, 0, 0, _f(1.0)][nc:], 'bits'
    if kind in ('unorm8', 'snorm8', 'uint8', 'sint8', 'unorm16', 'snorm16', 'uint16', 'sint16', 'bgra'):
        bits = 16 if '16' in kind else 8
        f = [(u >> (bits * i)) & ((1 << bits) - 1) for i in range(nc)]
        if kind == 'bgra':
            f = [f[2], f[1], f[0], f[3]]
        if kind.startswith('s'):
            f = [x - (1 << bits) if x >> (bits - 1) else x for x in f]
        if kind in ('uint8', 'sint8', 'uint16', 'sint16'):
            return [x & 0xffffffff for x in f] + [0, 0, 0, 1][nc:], 'bits'
        mx = (1 << (bits - 1)) - 1 if kind.startswith('s') else (1 << bits) - 1
        return [max(x / mx, -1.0) for x in f] + [0.0, 0.0, 0.0, 1.0][nc:], 'float'
    if kind == 'half':
        return [struct.unpack('<e', raw[2 * i:2 * i + 2])[0] for i in range(nc)] + [0.0, 0.0, 0.0, 1.0][nc:], 'float'
    if kind in ('unorm1010102', 'uint1010102'):
        f = [(u >> 10 * i) & 0x3ff for i in range(3)] + [u >> 30]
        return (f, 'bits') if kind == 'uint1010102' else ([f[0] / 1023, f[1] / 1023, f[2] / 1023, f[3] / 3], 'float')
    if kind == 'r11g11b10':
        return [small_float(u & 0x7ff, 6), small_float((u >> 11) & 0x7ff, 6), small_float(u >> 22, 5), 1.0], 'float'
    raise AssertionError(kind)


def element_bytes(kind, nb, rnd):
    if kind == 'half':
        return b''.join(struct.pack('<e', rnd.choice([0.0, -0.5, 1.0, 2.5, -1024.0, 65504.0, 0.333, rnd.uniform(-8, 8)])) for _ in range(nb // 2))
    if kind == 'r11g11b10':
        e = lambda mb: (rnd.randrange(1, 31) << mb) | rnd.randrange(1 << mb)
        return (e(6) | e(6) << 11 | e(5) << 22).to_bytes(4, 'little')
    if kind == 'f32':
        return b''.join(struct.pack('<f', rnd.uniform(-100, 100)) for _ in range(nb // 4))
    return bytes(rnd.randrange(256) for _ in range(nb))


@pytest.mark.parametrize('fmt', sorted(FMTS))
def test_vs_cs_fetch_of_every_format(fmt):
    nc, nb, kind = FMTS[fmt]
    rnd = random.Random(fmt)
    for off in ([0, 2] if nb == 2 else [0, 1, 3] if nb == 1 else [0]):
        stride, nvert = 16, 6
        r, prog = compile_vscs('fetchu.vert' if kind in INTEGER else 'fetchf.vert', ['--vscs', '2', '--vgen', str(stride), '--vattr', '0,%d,%d,%d' % (off, nc, fmt)])
        assert r.returncode == 0, r.stderr
        vb = bytearray(stride * nvert)
        refs = []
        for v in range(nvert):
            raw = element_bytes(kind, nb, rnd)
            vb[v * stride + off:v * stride + off + nb] = raw
            refs.append(reference(kind, nc, raw))
        words = [int.from_bytes(vb[4 * i:4 * i + 4], 'little') for i in range(len(vb) // 4)]
        m, rd = run_kernel(prog, [nvert, 0, nvert, 0, 0, 0, 256], {1: words}, nvert)
        got = rd(0, 256, nvert * 8)
        for v, (ref, how) in enumerate(refs):
            cell = got[8 * v + 4:8 * v + 8]
            if how == 'bits':
                assert cell == ref, (fmt, off, v, cell, ref)
            else:
                for g, e in zip(cell, ref):
                    gv = _uf(g)
                    assert (math.isnan(gv) and math.isnan(e)) or gv == e or abs(gv - e) <= 2e-7 * max(1.0, abs(e)), (fmt, off, v, gv, e)


def test_vs_cs_refuses_an_unaligned_element():
    r, _ = compile_vscs('fetchf.vert', ['--vscs', '2', '--vgen', '16', '--vattr', '0,2,4,1'])
    assert r.returncode != 0 and 'word aligned' in r.stderr


def test_vs_cs_slots_and_instance_step_rate():
    # slot 0 per vertex (stride 16), slot 1 per instance with step rate 2 (stride 16): element first_instance + instance / 2; GLSL InstanceIndex includes the first instance
    r, prog = compile_vscs('step.vert', ['--vscs', '2', '--vslot', '0=16,0', '--vslot', '1=16,3', '--vattr', '0,0,4,0,0', '--vattr', '1,0,4,0,1'])
    assert r.returncode == 0, r.stderr
    nvert, ninst, first_inst = 3, 5, 1
    vb0 = sum(([_f(v), _f(v + 0.5), 0, _f(1)] for v in range(nvert)), [])
    vb1 = sum(([_f(10 * e), _f(1), _f(2), _f(0)] for e in range(8)), [])
    m, rd = run_kernel(prog, [nvert * ninst, 0, nvert, 0, 0, first_inst, 256], {1: vb0, 3: vb1}, nvert * ninst)
    got = rd(0, 256, nvert * ninst * 8)
    for t in range(nvert * ninst):
        i, j = t % nvert, t // nvert
        e = first_inst + j // 2
        assert got[8 * t:8 * t + 4] == [_f(i), _f(i + 0.5), 0, _f(1)]
        assert got[8 * t + 4:8 * t + 8] == [_f(10 * e), _f(1), _f(2), _f(0.0 + j + first_inst)], (t, [_uf(x) for x in got[8 * t + 4:8 * t + 8]])


# ---- stream output (GG6SPEC 4.1): the cells of so.vert: 0 = position, 2 = c ----
def so_model(nvert, ninst, prim, strip, nprim_max, entries, stride, off0, first):
    """D3D11 SO of a static-count draw: list of (byte offset, word) the kernel must write"""
    out = {}
    ppi = (nvert - prim + 1 if strip else nvert // prim) if nvert >= prim else 0
    for j in range(ninst):
        for k in range(ppi):
            p = j * ppi + k
            if p >= nprim_max:
                continue
            vs = [k + d for d in range(prim)] if strip else [k * prim + d for d in range(prim)]
            if strip and prim == 3 and k & 1:
                vs[0], vs[1] = vs[1], vs[0]
            for pos, i in enumerate(vs):
                vid = first + i
                cells = {0: [_f(vid), _f(1), _f(2), _f(1)], 2: [_f(vid), _f(vid + 100.0), _f(7), _f(j)]}
                for (cell, c0, nc, eoff) in entries:
                    for c in range(nc):
                        out[off0 + (p * prim + pos) * stride + eoff + 4 * c] = cells[cell][c0 + c]
    return out, ppi


@pytest.mark.parametrize('prim,strip,nvert,ninst,nprim_max,off0', [
    (1, 0, 5, 2, 99, 0),           # point list, 2 instances
    (3, 0, 7, 1, 99, 64),          # triangle list (a trailing incomplete triangle is dropped), SetTargets offset 64
    (3, 1, 6, 2, 99, 0),           # triangle strip: 4 triangles per instance, odd ones swapped
    (2, 1, 5, 1, 99, 0),           # line strip
    (2, 0, 6, 2, 4, 8),            # line list, overflow: only 4 of 6 primitives fit
    (3, 1, 6, 1, 2, 36),           # strip + overflow + an append offset
])
def test_vs_so_static_count_on_the_interpreter(prim, strip, nvert, ninst, nprim_max, off0):
    entries = [(0, 0, 4, 0), (2, 1, 2, 20)]           # position xyzw at 0, c.yz at 20 (a 4-byte gap at 16)
    stride, first = 28, 2
    args = ['--vscs', '3', '--vgen', '16', '--vattr', '0,0,4', '--vscs-so', '%d,%d,1,%d' % (prim, strip, stride)]
    for (cell, c0, nc, eoff) in entries:
        args += ['--vscs-soent', '0,%d,%d,%d,%d' % (cell, c0, nc, eoff)]
    r, prog = compile_vscs('so.vert', args)
    assert r.returncode == 0, r.stderr
    exp, ppi = so_model(nvert, ninst, prim, strip, nprim_max, entries, stride, off0, first)
    vb = sum(([_f(v), _f(1), _f(2), _f(1)] for v in range(16)), [])
    sentinel = 0xdeadbeef
    params = [nvert * ninst, 0, nvert, first, first, 0, 256, ppi, nprim_max, off0, 0, 0, 0]
    m, rd = run_kernel(prog, params, {1: vb, 3: [sentinel] * 512}, nvert * ninst)
    got = rd(3, 0, 512)
    for w in range(512):
        assert got[w] == exp.get(4 * w, sentinel), (w, hex(got[w]), hex(exp.get(4 * w, sentinel)))
    assert any(v != sentinel for v in got)


def test_vs_so_needs_a_primitive_size():
    r, _ = compile_vscs('so.vert', ['--vscs', '3', '--vgen', '16', '--vattr', '0,0,4', '--vscs-soent', '0,0,0,4,0'])
    assert r.returncode != 0 and 'stream output' in r.stderr


# ---- Wine's VS-only stream-output shaders (DXBC from the Wine 11.0 source, dlls/d3d11/tests/d3d11.c) through the DXIL front end, run as VS_CS + SO ----
WINE = os.environ.get('WINE_D3D11_TESTS', './scratch/winetests/src/wine-11.0/dlls/d3d11/tests/d3d11.c')


def wine_dxbc(func, arr='vs_code'):
    import re
    if not os.path.exists(WINE):
        pytest.skip('no Wine source')
    src = open(WINE).read()
    body = src[src.index('static void %s(void)' % func):]
    body = re.sub(r'#if 0.*?#endif', '', body[:body.index('\n}\n')], flags=re.S)
    txt = re.search(r'static const DWORD %s\[\] =\s*\{(.*?)\};' % arr, body, re.S).group(1)
    words = [int(x, 16) for x in re.findall(r'0x[0-9a-fA-F]+', txt)]
    d = tempfile.mkdtemp()
    p = os.path.join(d, func + '.dxbc')
    open(p, 'wb').write(struct.pack('<%dI' % len(words), *words))
    return p


def compile_dxbc(path, args):
    d = tempfile.mkdtemp()
    r = subprocess.run([AGX3CC, '--stage', 'vscs', '--gg', GG, '--listing', '--name', 'k', '-o', d] + args + [path], capture_output=True, text=True)
    lst = os.path.join(d, 'k.s')
    return r, ([l for l in open(lst).read().splitlines() if l.startswith('op')] if os.path.exists(lst) else None)


def test_wine_vertex_id_shader_so():
    """test_vertex_id: OUTPUT = (ID, SV_InstanceID, SV_VertexID, 0) of every point, SO stride 16.  SV_VertexID excludes the first vertex (non-indexed: P_BASEVTX = first vertex) and is the raw
    index of an indexed draw (P_BASEVTX = base vertex); SV_InstanceID excludes the first instance"""
    p = wine_dxbc('test_vertex_id')
    vb = [0, 1, 2, 3, 4, 5, 6, 7, 8, 5, 6, 7]
    ib = [6, 7, 8, 0, 1, 2]
    got_all = []
    for indexed, count, ninst, first, base, finst in ((0, 3, 2, 0, 0, 0), (0, 3, 1, 3, 0, 16), (1, 3, 2, 0, 0, 0), (1, 3, 1, 3, 9, 7)):
        r, prog = compile_dxbc(p, ['--vscs', '2,%d' % indexed, '--vgen', '4', '--vattr', '0,0,1', '--vscs-so', '1,0,1,16', '--vscs-soent', '0,1,0,4,0'])
        assert r.returncode == 0, r.stderr
        params = [count * ninst, 0, count, first, base if indexed else first, finst, 256, count, count * ninst, 0, 0, 0, 0]
        m, rd = run_kernel(prog, params, {1: vb, 2: ib, 3: [0] * 64}, count * ninst)
        so = rd(3, 0, 4 * count * ninst)
        got_all += [tuple(so[4 * k:4 * k + 4]) for k in range(count * ninst)]
    expected = [(0, 0, 0), (1, 0, 1), (2, 0, 2), (0, 1, 0), (1, 1, 1), (2, 1, 2), (3, 0, 0), (4, 0, 1), (5, 0, 2), (6, 0, 6), (7, 0, 7), (8, 0, 8), (6, 1, 6), (7, 1, 7), (8, 1, 8),
                (5, 0, 0), (6, 0, 1), (7, 0, 2)]
    assert sorted(g[:3] for g in got_all) == sorted(expected) and all(g[3] == 0 for g in got_all)


@pytest.mark.parametrize('decl,expect', [
    ([(1, 0, 4, 0), (2, 0, 3, 16), (3, 0, 2, 28)], 'all'),     # all_so_decl: POSITION.xyzw, COLOR0.xyz, COLOR1.xy (stride 36)
    ([(1, 0, 4, 0)], 'pos'),
    ([(1, 0, 2, 0)], 'pos2'),
])
def test_wine_stream_output_vs_shader(decl, expect):
    """test_stream_output_vs: a VS that passes POSITION / COLOR0 / COLOR1 (registers 0..2 -> cells 1..3), 4 points, no rasterised stream"""
    p = wine_dxbc('test_stream_output_vs')
    stride = sum(4 * nc for (_, _, nc, _) in decl)
    args = ['--vscs', '4', '--vgen', '48', '--vattr', '0,0,4', '--vattr', '1,16,4', '--vattr', '2,32,4', '--vscs-so', '1,0,1,%d' % stride]
    for (cell, c0, nc, off) in decl:
        args += ['--vscs-soent', '0,%d,%d,%d,%d' % (cell, c0, nc, off)]
    r, prog = compile_dxbc(p, args)
    assert r.returncode == 0, r.stderr
    vbf = [-1, -1, 0, 1, 1, 2, 3, 4, 5, 6, 7, 8, -1, 1, 0, 1, 9, 1.1, 1.2, 1.3, 1.4, 1.5, 1.6, 1.7, 1, -1, 0, 1, 1.8, 1.9, 2, 2.1, 2.2, 2.3, 2.4, 2.5, 1, 1, 0, 1, 2.5, 2.6, 2.7, 2.8, 2.9, 3, 3.1, 3.2]
    m, rd = run_kernel(prog, [4, 0, 4, 0, 0, 0, 256, 4, 4, 0, 0, 0, 0], {1: [_f(x) for x in vbf], 3: [0] * 64}, 4)
    got = [_uf(x) for x in rd(3, 0, 4 * 4 * len(decl) * 4)][:stride * 4 // 4]
    exp = []
    for v in range(4):
        e = vbf[12 * v:12 * v + 12]
        for (cell, c0, nc, off) in decl:
            exp += e[4 * (cell - 1) + c0:4 * (cell - 1) + c0 + nc]
    assert [round(x, 5) for x in got] == [round(x, 5) for x in exp]
