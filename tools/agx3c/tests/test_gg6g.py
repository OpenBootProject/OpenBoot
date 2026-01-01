# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""GG6G (GG6SPEC 3.2 / 7.2 / 8): geometry shaders as compute (AGX3C_STAGE_GS_CS main + count kernels, prefix_sum, pre_gs) on the host interpreter against a CPU reference GS.

The reference (`model`) is written from the D3D11 rules, not from the lowering: software input assembly of every GS input topology (lists, strips, adjacency, provoking vertex first),
strips ended by CutStream / the end of an instance / the end of the shader, maxvertexcount per stream, [instance(n)], 4 streams, the record / index-buffer layout of GG6SPEC 3.2 (Mesa's
DYNAMIC_INDEXED window: strip indices, a restart, the rest of the window restart), SO of every stream decomposed into lists (odd triangles of a strip as (p, p + 2, p + 1)), the D3D11
overflow rule (a primitive that does not fit in every buffer of its stream is written to none).  The GS bodies are Python twins of the HLSL (tests/gg6g/*.hlsl, compiled with dxc) and of
the Wine 11.0 GS corpus (dlls/d3d11/tests/d3d11.c).  Needs AGX3CC; the dxc / Wine parts skip without them."""
import os
import random
import re
import struct
import subprocess
import tempfile

import pytest

from tools.agx3c.interp import ktab, runner, textasm

AGX3CC = os.environ.get('AGX3CC', './scratch/agx-gg6g-build/native/agx3cc')
DXC = os.environ.get('AGXORACLE_DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
WINE = os.environ.get('WINE_D3D11_TESTS', './scratch/winetests/src/wine-11.0/dlls/d3d11/tests/d3d11.c')
HERE = os.path.dirname(os.path.abspath(__file__))
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK), reason='agx3cc not available')
GG = hex(0xd3d | 0x10000000 | 0x20000000)
P_SO_LIM0 = 12                      # AGX3C_GSCS_P_SO_LIM0
RESTART = 0xffffffff


def f2u(x):
    return struct.unpack('<I', struct.pack('<f', x))[0]


def u2f(u):
    return struct.unpack('<f', struct.pack('<I', u & 0xffffffff))[0]


# ---------------------------------------------------------------- compile / run
def compile_gs(path, args, count=False):
    d = tempfile.mkdtemp()
    r = subprocess.run([AGX3CC, '--stage', 'gscs', '--gg', GG, '--listing', '--name', 'k', '-o', d] + args + [path], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    props = {}
    for l in r.stdout.splitlines():
        if l.startswith('gs '):
            w = l.split()
            k = w.index('static')
            props = {w[i]: int(w[i + 1], 0) for i in range(1, k, 2)}
            props['static'] = [int(x) for x in w[k + 1:]]
    return props, [l for l in open(os.path.join(d, 'k.s')).read().splitlines() if l.startswith('op') or l.rstrip().endswith(':')]


def compile_internal(kind):
    d = tempfile.mkdtemp()
    r = subprocess.run([AGX3CC, '--gsk', kind, '--gg', GG, '--listing', '--name', 'k', '-o', d, '/dev/null'], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    return [l for l in open(os.path.join(d, 'k.s')).read().splitlines() if l.startswith('op') or l.rstrip().endswith(':')]


HEAP_VA = 0x30000000000
SLOT_VA = 0x31000000000


class Mem(object):
    """the heap + SO / constant buffers, shared by the kernels of one chain"""
    def __init__(self, heap_bytes, bufs):
        self.heap = bytearray(heap_bytes)
        self.bufs = {s: bytearray(n) for s, n in bufs.items()}

    def put(self, ba, off, words):
        for i, w in enumerate(words):
            ba[off + 4 * i:off + 4 * i + 4] = (w & 0xffffffff).to_bytes(4, 'little')

    def get(self, ba, off, n):
        return [int.from_bytes(ba[off + 4 * i:off + 4 * i + 4], 'little') for i in range(n)]


def run(prog, mem, poff, threads, local=64, tgmem=0, slots=()):
    """one launch: slot 0 = heap + poff (the parameter block at 0), slot k = mem.bufs[k] for k in slots"""
    groups = (threads + local - 1) // local
    cfg = ktab.Cfg(grid=(local * groups, 1, 1), local=(local, 1, 1), tgmem=tgmem, nin=64, nout=64, nbuf=2)
    k = ktab.Kernel(0, 'gs', 0, 0, b'', [0] * 64, [0] * 64, cfg)
    m = runner.setup(k, prog=textasm.load(prog))
    m.mem.regions.append((HEAP_VA, mem.heap))
    m.U[0], m.U[1] = (HEAP_VA + poff) & 0xffffffff, (HEAP_VA + poff) >> 32
    for s in slots:
        va = SLOT_VA + 0x1000000 * s
        m.mem.regions.append((va, mem.bufs[s]))
        m.U[2 * s], m.U[2 * s + 1] = va & 0xffffffff, va >> 32
    m.run()


# ---------------------------------------------------------------- the D3D11 reference
def nprims(topo, n):
    return {1: n, 2: n // 2, 3: max(n - 1, 0), 4: n // 3, 5: max(n - 2, 0), 10: n // 4, 11: max(n - 3, 0), 12: n // 6, 13: max((n - 4) // 2, 0) if n >= 6 else 0}[topo]


def in_verts(topo):
    return {1: 1, 2: 2, 3: 2, 4: 3, 5: 3, 10: 4, 11: 4, 12: 6, 13: 6}[topo]


def vertex_id(topo, p, v, np_):
    """D3D11 input assembly with the first vertex provoking (= the Vulkan tables)"""
    if topo == 1:
        return p
    if topo in (2, 4, 10, 12):
        return in_verts(topo) * p + v
    if topo in (3, 11):
        return p + v
    if topo == 5:
        return p + ((3 - v) if (p & 1 and v) else v)
    # triangle strip with adjacency (Vulkan 20.1.11, provoking first): only / first / middle / last, even / odd
    first, last, even = p == 0, p == np_ - 1, p % 2 == 0
    if first and last:
        tab = [0, 1, 2, 5, 4, 3]
    elif first:
        tab = [0, 1, 2, 6, 4, 3]
    elif even:
        tab = [0, -2, 2, 5 if last else 6, 4, 3]
    else:
        tab = [0, 3, 4, 5 if last else 6, 2, -2]
    return 2 * p + tab[v]


class GSDesc(object):
    def __init__(self, fn, topo, nout, maxvert, inv, npv, rast=0, so=(), bufstream=(0, 0, 0, 0), strides=(0, 0, 0, 0)):
        self.fn, self.topo, self.nout, self.maxvert, self.inv, self.npv, self.rast = fn, topo, nout, maxvert, inv, npv, rast
        self.so, self.bufstream, self.strides = list(so), list(bufstream), list(strides)


def model(g, nvert, ninst, vsrec, cb, so_off, so_room):
    """-> dict: records {slot: cells}, ib words, counts (inclusive sums), so {buf: {byte: word}}, generated / written per stream"""
    np_ = nprims(g.topo, nvert)
    T = np_ * ninst
    maxv = g.maxvert * g.inv
    win = maxv if g.npv == 1 else maxv + maxv // g.npv
    rs_of = {}
    if g.rast < 4:
        rs_of[g.rast] = 0
    for (b, cell, c0, nc, off) in g.so:
        rs_of.setdefault(g.bufstream[b], len(rs_of))
    nrs = max(len(rs_of), 1)
    threads = []
    for t in range(T):
        p, inst = t % np_, t // np_
        vin = [vsrec[inst * nvert + vertex_id(g.topo, p, v, np_)] for v in range(in_verts(g.topo))]
        strips = {s: [] for s in range(4)}      # closed strips (lists of vertex numbers in the stream)
        cur = {s: [] for s in range(4)}
        verts = {s: [] for s in range(4)}
        val = [[0, 0, 0, 0] for _ in range(g.nout)]   # the current output values: a cell the Emit does not name (None) keeps its last value (D3D11: undefined)
        for gi in range(g.inv):
            for ev in g.fn(vin, p, gi, cb):
                if ev[0] == 'emit':
                    s = ev[1]
                    val = [list(c) if c is not None else val[k] for k, c in enumerate(ev[2])]
                    if len(verts[s]) < maxv:
                        cur[s].append(len(verts[s]))
                        verts[s].append(val)
                elif ev[0] == 'cut':
                    if g.npv > 1:
                        strips[ev[1]].append(cur[ev[1]])
                        cur[ev[1]] = []
            for s in range(4):                  # the strip ends between instances
                if g.npv > 1 and cur[s]:
                    strips[s].append(cur[s])
                    cur[s] = []
        for s in range(4):
            if cur[s]:
                strips[s].append(cur[s])
        prims = {s: [] for s in range(4)}
        for s in range(4):
            for st in strips[s]:
                for q in range(len(st) - g.npv + 1):
                    if g.npv == 3:
                        prims[s].append([st[q], st[q + 2], st[q + 1]] if q & 1 else [st[q], st[q + 1], st[q + 2]])
                    else:
                        prims[s].append(st[q:q + g.npv])
        threads.append((strips, verts, prims))
    res = {'rec': {}, 'ib': [], 'counts': [], 'so': {b: {} for b in range(4)}}
    gen = [sum(len(th[2][s]) for th in threads) for s in range(4)]
    fit = [None] * 4
    for b in range(4):
        s = g.bufstream[b]
        if any(e[0] == b for e in g.so) and so_room[b] is not None:
            f = so_room[b] // (g.npv * g.strides[b])
            fit[s] = f if fit[s] is None else min(fit[s], f)
    written = [gen[s] if fit[s] is None else min(gen[s], fit[s]) for s in range(4)]
    res['generated'], res['written'] = gen, written
    acc = [0] * 4
    for t, (strips, verts, prims) in enumerate(threads):
        for s, a in rs_of.items():
            for v, cells in enumerate(verts[s]):
                res['rec'][(t * nrs + a) * maxv + v] = cells
        ib = []
        if g.rast < 4:
            base = t * nrs * maxv
            for st in strips[g.rast]:
                if len(st) >= g.npv:
                    ib += [base + v for v in st] + ([RESTART] if g.npv > 1 else [])
        res['ib'] += ib + [RESTART] * (win - len(ib))
        for s in range(4):
            for k, pr in enumerate(prims[s]):
                gp = acc[s] + k
                if gp >= written[s]:
                    continue
                for q, v in enumerate(pr):
                    cells = verts[s][v]
                    for (b, cell, c0, nc, off) in g.so:
                        if g.bufstream[b] != s:
                            continue
                        at = so_off[b] + (gp * g.npv + q) * g.strides[b] + off
                        for c in range(nc):
                            res['so'][b][at + 4 * c] = cells[cell][c0 + c]
            acc[s] += len(prims[s])
        res['counts'].append(list(acc))
    res['win'], res['maxv'], res['nrs'], res['T'] = win, maxv, nrs, T
    res['strips'] = [th[0][g.rast] if g.rast < 4 else [] for th in threads]     # GG6G2: the rasterised stream's strips per thread (the final draw's view)
    return res


# ---------------------------------------------------------------- the chain on the interpreter
def run_chain(path, g, nvert, ninst, cb=(0, 0, 0, 0), so_size=(0, 0, 0, 0), so_off=(0, 0, 0, 0), vs_nout=3, force_dynamic=False, seed=1):
    rnd = random.Random(seed)
    nso_buf = 1 + max([e[0] for e in g.so]) if g.so else 0
    args = ['--gscs', '0,%d,%d,%d,%d' % (g.topo, vs_nout, g.nout, g.rast)]
    if g.so:
        args += ['--gscs-bs', ','.join(str(x) for x in g.bufstream), '--vscs-so', '0,0,%d,%s' % (nso_buf, ','.join(str(x) for x in g.strides))]
        args += sum([['--vscs-soent', '%d,%d,%d,%d,%d' % e] for e in g.so], [])
    props, prog = compile_gs(path, args)
    assert props['maxvert'] == g.maxvert and props['invocations'] == g.inv and props['out_prim'] == g.npv
    dynamic = force_dynamic or any(x < 0 for x in props['static'])
    vsrec = [[[rnd.getrandbits(32) & 0x3fffffff | 0x3c000000 for _ in range(4)] for _ in range(vs_nout)] for _ in range(nvert * ninst)]
    room = [so_size[b] - so_off[b] if so_size[b] else None for b in range(4)]
    ref = model(g, nvert, ninst, vsrec, cb, so_off, room)
    T, win, maxv, nrs = ref['T'], ref['win'], ref['maxv'], ref['nrs']
    assert props['win'] == win and props['maxv'] == maxv and props['nrs'] == nrs
    PG, GS = 128, 256                              # parameter blocks: prefix_sum at 0, pre_gs at 128, gs_cs (and the count kernel) at 256
    VS = 1024
    Tp = (T + 63) // 64 * 64                       # threads past the count write the spare areas of the last group (the planner sizes them the same way)
    GSO = VS + 16 * vs_nout * len(vsrec)
    IB = GSO + 16 * g.nout * nrs * maxv * Tp
    CNT = IB + 4 * win * Tp
    RES = CNT + 16 * Tp + 64
    mem = Mem(RES + 256, {1 + b: max(so_size[b], 16) for b in range(4)})
    for i, r in enumerate(vsrec):
        mem.put(mem.heap, VS + 16 * vs_nout * i, sum(r, []))
    cbs = 1 + nso_buf
    mem.bufs[cbs] = bytearray(256)
    mem.put(mem.bufs[cbs], 0, list(cb))
    gsp = [T, 0, nprims(g.topo, nvert), nvert, VS - GS, GSO - GS, IB - GS, CNT - GS] + list(so_off) + [0] * 4
    for s in range(4):                             # static: the CPU's limit; dynamic: pre_gs writes it
        gsp[P_SO_LIM0 + s] = ref['written'][s] if not dynamic else 0xdeadbeef
    mem.put(mem.heap, GS, gsp)
    slots = [1 + b for b in range(nso_buf)] + [cbs]
    if dynamic:
        cprog = compile_gs(path, ['--gscs', '1' + args[1][1:]] + args[2:])[1]
        run(cprog, mem, GS, T, slots=slots)
        assert [mem.get(mem.heap, CNT + 16 * t, 4) for t in range(T)] == [[ref['counts'][t][s] - (ref['counts'][t - 1][s] if t else 0) for s in range(4)] for t in range(T)]
        mem.put(mem.heap, 0, [T, CNT])
        run(compile_internal('prefix'), mem, 0, 64, tgmem=256)
        assert [mem.get(mem.heap, CNT + 16 * t, 4) for t in range(T)] == ref['counts']
        stat = [props['static'][s] & 0xffffffff if props['static'][s] >= 0 and not force_dynamic else 0xffffffff for s in range(4)]
        bs = [g.bufstream[b] if any(e[0] == b for e in g.so) and so_size[b] else 0xffffffff for b in range(4)]
        mem.put(mem.heap, PG, [T, CNT - PG, GS - PG, RES - PG, g.npv] + stat + bs + list(g.strides) + [room[b] or 0 for b in range(4)])
        run(compile_internal('pregs'), mem, PG, 1, local=1)
        r = mem.get(mem.heap, RES, 16)
        assert r[0:4] == ref['generated'] and r[4:8] == ref['written']
        assert r[8:12] == [int(ref['written'][s] < ref['generated'][s]) for s in range(4)]
        assert mem.get(mem.heap, GS + 4 * P_SO_LIM0, 4) == ref['written']
    run(prog, mem, GS, T, slots=slots)
    for slot, cells in ref['rec'].items():
        assert mem.get(mem.heap, GSO + 16 * g.nout * slot, 4 * g.nout) == sum(cells, []), 'record %d' % slot
    if g.rast < 4:
        assert mem.get(mem.heap, IB, win * T) == ref['ib']
    for b in range(nso_buf):
        got = mem.get(mem.bufs[1 + b], 0, so_size[b] // 4)
        exp = [ref['so'][b].get(4 * i, 0) for i in range(so_size[b] // 4)]
        assert got == exp, 'SO buffer %d' % b
    return ref


def cellf(*xs):
    return [f2u(x) for x in xs]


def pad(cells, n):
    return [list(c) for c in cells] + [[0, 0, 0, 0]] * (n - len(cells))


# ---------------------------------------------------------------- the 6 synthetic shaders (tests/gg6g/*.hlsl)
def dxil(name):
    if not os.access(DXC, os.X_OK):
        pytest.skip('no dxc')
    out = os.path.join(tempfile.mkdtemp(), name + '.dxil')
    subprocess.run([DXC, '-T', 'gs_6_0', '-E', 'main', '-Fo', out, os.path.join(HERE, 'gg6g', name + '.hlsl')], check=True, capture_output=True)
    return out


def fadd(u, x):
    return f2u(u2f(u) + x)


Z = [0, 0, 0, 0]                   # cell 1 = register 0 (SV_Position's register: the position itself is cell 0)


def gs_s1(vin, p, gi, cb):          # s1_strip: pos + (i & 1, i >> 1), c.w = i
    ev = []
    for i in range(4):
        pos = [fadd(vin[0][0][0], i & 1), fadd(vin[0][0][1], i >> 1), fadd(vin[0][0][2], 0), fadd(vin[0][0][3], 0)]
        c = list(vin[0][2][:3]) + [f2u(float(i))]
        ev.append(('emit', 0, [pos, Z, c]))
    return ev


def gs_s2(vin, p, gi, cb):          # s2_dyn: n = asuint(c.x) % 6 vertices of a line strip (maxvertexcount 5: the 6th is dropped)
    n = vin[0][2][0] % 6
    return [('emit', 0, [vin[i % 3][0], Z, [vin[1][2][0], vin[1][2][1], f2u(float(p)), f2u(float(i))]]) for i in range(n)]


def gs_s3(vin, p, gi, cb):          # s3_cut: two 3-vertex strips
    ev = []
    for s in range(2):
        for i in range(3):
            pos = [fadd(vin[s][0][0], i), fadd(vin[s][0][1], s), fadd(vin[s][0][2], 0), fadd(vin[s][0][3], 0)]
            c = [fadd(vin[1 - s][2][0], 0), fadd(vin[1 - s][2][1], 0), fadd(vin[1 - s][2][2], 0), fadd(vin[1 - s][2][3], i)]
            ev.append(('emit', 0, [pos, Z, c]))
        ev.append(('cut', 0))
    return ev


def gs_s4(vin, p, gi, cb):          # s4_adj: vertices 0 / 2 / 4, the adjacent ones in TEXCOORD0
    return [('emit', 0, [vin[2 * i][0], Z, vin[2 * i][2], [vin[2 * i + 1][0][0], vin[2 * i + 1][0][1], vin[2 * i + 1][2][0], f2u(float(p))]]) for i in range(3)]


def gs_s5(vin, p, gi, cb):          # s5_inst: [instance(2)], 2 points each
    return [('emit', 0, [[fadd(vin[0][0][0], gi), fadd(vin[0][0][1], i), fadd(vin[0][0][2], 0), fadd(vin[0][0][3], 0)], Z,
                             [vin[0][2][0], f2u(float(gi)), f2u(float(p)), f2u(float(i))]]) for i in range(2)]


def gs_s6(vin, p, gi, cb):          # s6_streams: stream s writes COLOR at register 1 + 2s (cell 2 + 2s), position cell 0
    ev = []
    for s, n in enumerate((1, 2, 1, 1)):
        c = list(vin[0][2])
        if s:
            c[1] = f2u(float(s))
        cells = [None] * 9
        cells[0] = list(vin[0][0])
        cells[2 + 2 * s] = c
        if p < cb[s]:
            ev += [('emit', s, cells)] * n
    return ev


def test_s1_static_strip():
    g = GSDesc(gs_s1, 1, 3, 4, 1, 3)
    run_chain(dxil('s1_strip'), g, 5, 2)


def test_s1_static_strip_so():
    """SO of a strip: 2 triangles per point, stride 32 (pos.xy + c), overflow at 7 of 10 primitives, offset 64"""
    g = GSDesc(gs_s1, 1, 3, 4, 1, 3, so=[(0, 0, 0, 2, 0), (0, 2, 0, 4, 8)], strides=(24, 0, 0, 0))
    ref = run_chain(dxil('s1_strip'), g, 5, 1, so_size=(64 + 7 * 3 * 24 + 8, 0, 0, 0), so_off=(64, 0, 0, 0))
    assert ref['generated'][0] == 10 and ref['written'][0] == 7


def test_s1_strip_chain_forced_dynamic():
    """the count / prefix / pre_gs chain gives the same as the static path"""
    g = GSDesc(gs_s1, 1, 3, 4, 1, 3, so=[(0, 2, 0, 4, 0)], strides=(16, 0, 0, 0))
    run_chain(dxil('s1_strip'), g, 70, 2, so_size=(16 * 3 * 300, 0, 0, 0), force_dynamic=True)


@pytest.mark.parametrize('nvert,ninst', [(9, 1), (6, 3), (198, 1)])
def test_s2_dynamic_count(nvert, ninst):
    """data-dependent Emit (0..5, the 6th over maxvertexcount dropped): count + prefix (> 64 threads: carries) + pre_gs, SO with overflow"""
    g = GSDesc(gs_s2, 4, 3, 5, 1, 2, so=[(0, 0, 0, 4, 0), (0, 2, 0, 4, 16)], strides=(32, 0, 0, 0))
    run_chain(dxil('s2_dyn'), g, nvert, ninst, so_size=(32 * 2 * 40, 0, 0, 0), so_off=(32, 0, 0, 0), seed=nvert)


def test_s3_cut_in_the_middle():
    g = GSDesc(gs_s3, 2, 3, 6, 1, 3, so=[(0, 0, 0, 4, 0)], strides=(16, 0, 0, 0))
    run_chain(dxil('s3_cut'), g, 8, 2, so_size=(16 * 3 * 16, 0, 0, 0))


@pytest.mark.parametrize('topo,nvert', [(12, 18), (13, 6), (13, 8), (13, 12), (13, 13)])
def test_s4_adjacency(topo, nvert):
    """triangle list with adjacency and triangle strip with adjacency (only / first / middle / last, even / odd primitives)"""
    g = GSDesc(gs_s4, topo, 4, 3, 1, 3)
    run_chain(dxil('s4_adj'), g, nvert, 2)


def test_s5_two_instances():
    g = GSDesc(gs_s5, 1, 3, 2, 2, 1, so=[(0, 1, 0, 4, 0)], strides=(16, 0, 0, 0))
    run_chain(dxil('s5_inst'), g, 7, 2, so_size=(16 * 64, 0, 0, 0))


def test_s6_four_streams_so():
    """4 streams, stream 0 rasterised, every stream SO into its own buffer, data-dependent counts, buffer 1 overflows"""
    g = GSDesc(gs_s6, 1, 9, 8, 1, 1, so=[(0, 2, 0, 4, 0), (1, 4, 0, 4, 0), (2, 6, 0, 4, 0), (3, 8, 0, 4, 0)], bufstream=(0, 1, 2, 3), strides=(16, 16, 16, 16))
    ref = run_chain(dxil('s6_streams'), g, 20, 1, cb=(5, 12, 0, 20), so_size=(16 * 8, 16 * 20, 16, 16 * 30))
    assert ref['generated'] == [5, 24, 0, 20] and ref['written'] == [5, 20, 0, 20]


def test_refusals():
    p = dxil('s1_strip')
    r = subprocess.run([AGX3CC, '--stage', 'gscs', '--gg', GG, '--gscs', '0,4,3,3,0', '--name', 'k', '-o', tempfile.mkdtemp(), p], capture_output=True, text=True)
    assert r.returncode != 0 and 'vertices per primitive' in r.stderr


# ---------------------------------------------------------------- the Wine GS corpus (DXBC through dxilconv)
def wine_dxbc(func, arr='gs_code'):
    if not os.path.exists(WINE):
        pytest.skip('no Wine source')
    src = open(WINE).read()
    body = re.sub(r'#if 0.*?#endif', '', src[src.index('static void %s(void)' % func):], flags=re.S)
    body = body[:body.index('\n}\n')]
    txt = re.search(r'static const DWORD %s\[\] =\s*\{(.*?)\};' % arr, body, re.S).group(1)
    words = [int(x, 16) for x in re.findall(r'0x[0-9a-fA-F]+', txt)]
    p = os.path.join(tempfile.mkdtemp(), func + '.dxbc')
    open(p, 'wb').write(struct.pack('<%dI' % len(words), *words))
    return p


def fmul(a, b):
    return f2u(u2f(a) * u2f(b))


def gs_wine_geometry_shader(vin, p, gi, cb):
    """test_geometry_shader: a quad (triangle strip of 4) of half size 0.2 * w around each point, COLOR passed"""
    pos = [u2f(x) for x in vin[0][0]]
    from fractions import Fraction
    f32 = lambda x: struct.unpack('<f', struct.pack('<f', x))[0]
    k = Fraction(f32(0.2)) * Fraction(pos[3])     # fxc's mad (x -/+ 0.2 * w), fused by our compiler: one rounding
    sub = lambda a, _: f2u(f32(float(Fraction(a) - k)))
    add = lambda a, _: f2u(f32(float(Fraction(a) + k)))
    off = 0
    out = []
    for sx, sy in ((-1, -1), (-1, 1), (1, -1), (1, 1)):
        px = sub(pos[0], off) if sx < 0 else add(pos[0], off)
        py = sub(pos[1], off) if sy < 0 else add(pos[1], off)
        out.append(('emit', 0, [[px, py, vin[0][0][2], f2u(1.0)], [0, 0, 0, 0], list(vin[0][2])]))
    return out


def test_wine_geometry_shader():
    """VS SV_POSITION (cell 0) + COLOR (register 1 -> cell 2); the GS reads them and emits 4 vertices; record cells: position, (register 0 = SV_Position, unused), COLOR"""
    g = GSDesc(gs_wine_geometry_shader, 1, 3, 4, 1, 3)
    run_chain(wine_dxbc('test_geometry_shader'), g, 3, 1)


def gs_wine_so_statistics(vin, p, gi, cb):
    """test_so_statistics_query: stream s re-emits the input (custom, register 0 -> its own register s) while SV_PrimitiveID < vertex_count[s]"""
    ev = []
    for s in range(4):
        if p < cb[s]:
            cells = [None] * 5
            cells[1 + s] = list(vin[0][1])
            ev.append(('emit', s, cells))
    return ev


@pytest.mark.parametrize('counts', [(5, 0, 0, 0), (2, 8, 3, 7), (7, 7, 7, 7)])
def test_wine_so_statistics_query(counts):
    """4 point streams, data-dependent; SO into 4 buffers of 16-byte vertices (no rasterised stream); buffer 3 holds 4 primitives"""
    g = GSDesc(gs_wine_so_statistics, 1, 5, 32, 1, 1, rast=4, so=[(b, 1 + b, 0, 4, 0) for b in range(4)], bufstream=(0, 1, 2, 3), strides=(16, 16, 16, 16))
    ref = run_chain(wine_dxbc('test_so_statistics_query'), g, 7, 1, cb=counts, so_size=(256, 256, 256, 64), vs_nout=2)
    gen = [min(c, 7) for c in counts]               # 7 input points
    assert ref['generated'] == gen and ref['written'] == gen[:3] + [min(gen[3], 4)]


def gs_wine_stream_output_resume(vin, p, gi, cb):
    """test_stream_output_resume: the 3 vertices of a triangle as points, so_output = constant (b0)"""
    return [('emit', 0, [list(vin[i][0]), [0, 0, 0, 0], list(cb)]) for i in range(3)]


def test_wine_stream_output_resume():
    g = GSDesc(gs_wine_stream_output_resume, 4, 3, 3, 1, 1, so=[(0, 2, 0, 4, 0)], strides=(16, 0, 0, 0))
    run_chain(wine_dxbc('test_stream_output_resume'), g, 6, 1, cb=(f2u(1.0), f2u(2.0), f2u(3.0), f2u(4.0)), so_size=(16 * 6 + 16, 0, 0, 0), so_off=(16, 0, 0, 0), vs_nout=1)


def gs_wine_stream_output_components(vin, p, gi, cb):
    """test_stream_output_components: point passthrough of POSITION / COLOR / COLOR2 (registers 0..2 -> cells 1..3)"""
    return [('emit', 0, [[0, 0, 0, 0]] + [list(vin[0][1 + r]) for r in range(3)])]


def test_wine_stream_output_components():
    g = GSDesc(gs_wine_stream_output_components, 1, 4, 1, 1, 1, rast=4, so=[(0, 1, 0, 4, 0), (0, 2, 1, 3, 16), (0, 3, 2, 1, 28)], strides=(32, 0, 0, 0))
    run_chain(wine_dxbc('test_stream_output_components'), g, 4, 1, so_size=(32 * 4, 0, 0, 0), vs_nout=4)


# ---------------------------------------------------------------- GG6G2: the GS state in locals (Emit in nested ifs with else arms and merges)
def gs_s7(vin, p, gi, cb):          # s7_nested
    ev, c = [], list(vin[0][2])
    if p < cb[0]:
        ev.append(('emit', 0, [list(vin[0][0]), Z, list(c)]))
        if p < cb[1]:
            c[1] = f2u(1.0)
            ev.append(('emit', 0, [list(vin[0][0]), Z, list(c)]))
        else:
            c[1] = f2u(4.0)
        ev.append(('emit', 0, [list(vin[0][0]), Z, list(c)]))
    c[2] = f2u(2.0)
    if p < cb[2]:
        ev.append(('emit', 0, [list(vin[0][0]), Z, list(c)]))
    return ev


@pytest.mark.parametrize('lim', [(5, 3, 6, 0), (8, 0, 2, 0), (0, 8, 8, 0)])
def test_s7_nested_ifs_state_in_locals(lim):
    """GG6G2 open item 4: the counters and output values are SSA locals again; Emit in an if inside an if with an else arm, then an if after the merge (data-dependent: the count chain
    runs).  Failed on the interpreter's old stack model (AGX3_INTERP_CF=stack), which reads the else (op595) of the hardware-proven nest amounts as a lane discard"""
    g = GSDesc(gs_s7, 1, 3, 8, 1, 1, so=[(0, 2, 0, 4, 0)], strides=(16, 0, 0, 0))
    run_chain(dxil('s7_nested'), g, 8, 2, cb=lim, so_size=(16 * 64, 0, 0, 0))
