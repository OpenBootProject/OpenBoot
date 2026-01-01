# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""GG6T (GG6SPEC 3.2 / 7.4 / 8): the tessellator kernels (tools/agx3c/tess: Microsoft's D3D11 reference tessellator as adapted by Mesa and agx3c) on the host interpreter against the same source
compiled as C (tests/gg6t/tess_ref.c): COUNT -> prefix_sum (the GS chain's kernel) -> EMIT over the factor x partitioning x domain x winding grid of GG6SPEC 8; the count words (inclusive sums),
the points and the index buffer must be byte-identical.  Needs AGX3CC and a C compiler."""
import math
import os
import random
import re
import struct
import subprocess
import tempfile

import pytest

from tools.agx3c.interp import ktab, runner, textasm
from tools.agx3c.tests.test_gg6g import Mem, HEAP_VA

AGX3CC = os.environ.get('AGX3CC', './scratch/agx-gg6t-build/native/agx3cc')
HERE = os.path.dirname(os.path.abspath(__file__))
TESS = os.path.join(HERE, '..', 'tess')
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK), reason='agx3cc not available')
GG = hex(0xd3d | 0x10000000 | 0x20000000 | 0x40000000)
FACTORS = [0.0, 0.5, 1.0, 1.3, 2.0, 2.5, 7.9, 16.0, 63.5, 64.0, 65.0, float('nan')]
PARTS = {'fractional_odd': 0, 'fractional_even': 1, 'integer': 2, 'pow2': 2}   # D3D11 pow2 runs as integer (agx_tess_prelude.h)
DOMAINS = {'tri': 0, 'quad': 1, 'isoline': 2}
P_WORDS = 10                                # AGX3C_TS_P_WORDS
PS_OFF = 256                                # the prefix_sum parameter block


def f2u(x):
    return struct.unpack('<I', struct.pack('<f', x))[0]


_cache = {}


def listing(args):
    key = tuple(args)
    if key not in _cache:
        d = tempfile.mkdtemp()
        r = subprocess.run([AGX3CC] + args + ['--gg', GG, '--listing', '--name', 'k', '-o', d, '/dev/null'], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        frame = int([l for l in r.stdout.splitlines() if l.startswith('frame_words ')][0].split()[1])
        _cache[key] = ([l for l in open(os.path.join(d, 'k.s')).read().splitlines() if l.startswith('op') or l.rstrip().endswith(':')], frame)
    return _cache[key]


def compile_ts(stage, path, ts, extra=(), gg=GG):
    """-> ((listing, frame), properties of the `ts` line, tgmem bytes)"""
    d = tempfile.mkdtemp()
    r = subprocess.run([AGX3CC, '--stage', stage, '--gg', gg, '--ts', ','.join(map(str, ts)), *extra, '--listing', '--name', 'k', '-o', d, path], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    kv = dict(l.split(' ', 1) for l in r.stdout.splitlines() if ' ' in l)
    w = kv['ts'].split()
    props = {w[i]: int(w[i + 1]) for i in range(0, len(w), 2)}
    lines = [l for l in open(os.path.join(d, 'k.s')).read().splitlines() if l.startswith('op') or l.rstrip().endswith(':')]
    return (lines, int(kv['frame_words'])), props, int(kv['tgmem_bytes'])


SLOT_VA = 0x31000000000


def run(prog, mem, poff, threads, local=64, tgmem=0, slots=None):
    """one launch, slot 0 = heap + poff (the parameter block at 0), slot k = slots[k]; prog = (listing, frame words)"""
    lines, frame = prog
    groups = (threads + local - 1) // local
    cfg = ktab.Cfg(grid=(local * groups, 1, 1), local=(local, 1, 1), tgmem=tgmem, nin=64, nout=64, nbuf=2, frame=frame)
    k = ktab.Kernel(0, 'tess', 0, 0, b'', [0] * 64, [0] * 64, cfg)
    m = runner.setup(k, prog=textasm.load(lines))
    m.mem.regions.append((HEAP_VA, mem.heap))
    m.U[0], m.U[1] = (HEAP_VA + poff) & 0xffffffff, (HEAP_VA + poff) >> 32
    for sl, buf in (slots or {}).items():
        va = SLOT_VA + 0x1000000 * sl
        m.mem.regions.append((va, buf))
        m.U[2 * sl], m.U[2 * sl + 1] = va & 0xffffffff, va >> 32
    m.max_steps = 1 << 30
    m.run()


def ref_bin():
    if 'ref' not in _cache:
        out = os.path.join(tempfile.mkdtemp(), 'tess_ref')
        subprocess.run(['cc', '-O1', '-std=c11', '-I' + TESS, '-o', out, os.path.join(HERE, 'gg6t', 'tess_ref.c'), '-lm'], check=True)
        _cache['ref'] = out
    return _cache['ref']


def patches(domain, seed):
    """uniform patches (every factor = f) for each grid factor, then mixed ones (edges / inside drawn from the grid; NaN on an edge culls, NaN inside clamps)"""
    rnd = random.Random(seed)
    n = 2 if domain == 'isoline' else 6
    out = [[f] * n for f in FACTORS]
    for _ in range(20):
        out.append([rnd.choice(FACTORS[1:11]) for _ in range(n)])
    out.append([2.0, float('nan')] + [3.0] * (n - 2) if domain == 'isoline' else [2.0, 3.0, 4.0, 5.0, float('nan'), float('nan')])
    if domain != 'isoline':
        for p in out:               # tri: factors[3] / [5] unused
            p += [0.0] * (8 - len(p))
    return [p + [0.0] * (8 - len(p)) for p in out]


def chain(domain, part, ccw, points_mode, pts):
    """-> (interpreter heap, reference heap, (indices, points) totals)"""
    npatch = len(pts)
    fac = 512
    cnt = fac + 32 * npatch
    cnt_end = cnt + 16 * npatch + 64
    # COUNT and the CPU-sized areas (the reference gives the totals the UMD reads after chain 1)
    hdr = [npatch, 0, fac, 32, cnt, 0, 0, part, points_mode, ccw]
    size0 = cnt_end + 64
    mem = Mem(size0, {})
    mem.put(mem.heap, 0, hdr)
    for i, p in enumerate(pts):
        mem.put(mem.heap, fac + 32 * i, [f2u(x) for x in p])
    k = DOMAINS[domain] * 2
    run(listing(['--tsk', str(k)]), mem, 0, npatch)
    mem.put(mem.heap, PS_OFF, [npatch, cnt - PS_OFF])
    run(listing(['--gsk', 'prefix']), mem, PS_OFF, 64, tgmem=256)
    tot = mem.get(mem.heap, cnt + 16 * (npatch - 1), 2)
    pts_off = (cnt_end + 255) // 256 * 256
    ib_off = pts_off + 16 * tot[1]
    size = ib_off + 4 * tot[0] + 64
    heap = bytearray(size)
    heap[:len(mem.heap)] = mem.heap
    mem.heap = heap
    mem.put(mem.heap, 0, [npatch, 0, fac, 32, cnt, pts_off, ib_off])
    run(listing(['--tsk', str(k + 1)]), mem, 0, npatch)
    if k + 1 == 3: run(listing(['--tsk', '6']), mem, 0, npatch)     # GEO2: the quad emit is two kernels (points, indices)
    # the reference: the same initial heap through the C build
    init = bytearray(size)
    m0 = Mem(size, {})
    m0.heap = init
    m0.put(init, 0, [npatch, 0, fac, 32, cnt, pts_off, ib_off, part, points_mode, ccw])
    for i, p in enumerate(pts):
        m0.put(init, fac + 32 * i, [f2u(x) for x in p])
    d = tempfile.mkdtemp()
    open(os.path.join(d, 'in'), 'wb').write(bytes(init))
    subprocess.run([ref_bin(), str(DOMAINS[domain]), os.path.join(d, 'in'), os.path.join(d, 'out')], check=True)
    ref = open(os.path.join(d, 'out'), 'rb').read()
    return mem.heap, ref, tot, (cnt, pts_off, ib_off, npatch)


def check(domain, part, ccw, points_mode=0, seed=1):
    pts = patches(domain, seed)
    got, ref, tot, (cnt, pts_off, ib_off, npatch) = chain(domain, PARTS[part], ccw, points_mode, pts)
    assert got[cnt:cnt + 16 * npatch] == ref[cnt:cnt + 16 * npatch], 'count words differ'
    assert got[pts_off:ib_off] == ref[pts_off:ib_off], 'points differ'
    assert got[ib_off:ib_off + 4 * tot[0]] == ref[ib_off:ib_off + 4 * tot[0]], 'indices differ'
    return tot


@pytest.mark.parametrize('ccw', [0, 1], ids=['cw', 'ccw'])
@pytest.mark.parametrize('part', list(PARTS))
@pytest.mark.parametrize('domain', list(DOMAINS))
def test_tessellator_grid(domain, part, ccw):
    tot = check(domain, part, ccw)
    assert tot[0] > 0 and tot[1] > 0


@pytest.mark.parametrize('domain', list(DOMAINS))
def test_tessellator_points(domain):
    check(domain, 'fractional_even', 0, points_mode=1)


def test_culled_and_minimum():
    """a factor <= 0 or NaN on an edge culls the patch (Wine quad_tessellation: "a patch is discarded"); all-1 factors give the minimum patch"""
    pts = [[1.0] * 6 + [0, 0], [0.0] + [1.0] * 5 + [0, 0], [float('nan')] + [1.0] * 5 + [0, 0], [2.0] * 4 + [1.0, 1.0, 0, 0]]
    got, ref, tot, (cnt, pts_off, ib_off, n) = chain('quad', 2, 0, 0, pts)
    c = [struct.unpack_from('<4I', got, cnt + 16 * i) for i in range(n)]
    assert [x[:2] for x in c] == [(6, 4), (6, 4), (6, 4), (6 + 24, 4 + 9)]   # inclusive sums: 6 / 4, +0, +0, then the 2x2 quad: 8 triangles, 9 points
    assert got[cnt:cnt + 16 * n] == ref[cnt:cnt + 16 * n] and got[pts_off:] == ref[pts_off:len(got)]


# ---------------------------------------------------------------- HS + DS end to end: Wine test_quad_tessellation (VS records -> hs_cs -> COUNT -> prefix_sum -> EMIT -> ds_cs)
WINE = os.environ.get('WINE_D3D11_TESTS', './scratch/winetests/src/wine-11.0/dlls/d3d11/tests/d3d11.c')


def wine_dxbc(arr):
    import re
    if not os.path.exists(WINE):
        pytest.skip('no Wine source')
    src = open(WINE).read()
    body = src[src.index('static void test_quad_tessellation(void)'):]
    body = body[:body.index('\n}\n')]
    txt = re.search(r'static const DWORD %s\[\] =\s*\{(.*?)\};' % arr, body, re.S).group(1)
    words = [int(x, 16) for x in re.findall(r'0x[0-9a-fA-F]+', txt)]
    p = os.path.join(tempfile.mkdtemp(), arr + '.dxbc')
    open(p, 'wb').write(struct.pack('<%dI' % len(words), *words))
    return p


def u2f(u):
    return struct.unpack('<f', struct.pack('<I', u & 0xffffffff))[0]


def tess_draw(hs_path, factors, cps):
    """a 4-control-point patch list drawn with one patch per instance (len(cps) / 4 instances); -> (triangles as position tuples, HS / DS properties)"""
    hs, hp, hs_tg = compile_ts('hscs', hs_path, (1, 4, 0, 0, 0, 0))
    ds, dp, _ = compile_ts('dscs', wine_dxbc('ds_quad_code'), (0, 0, hp['cp_nout'], hp['npc'], hp['ncp_out'], 1))
    npatch = len(cps) // 4
    VS, HSO = 1024, 2048
    stride = hp['stride']
    cnt = HSO + stride * npatch + 256
    pts_cap, ib_cap = 4096, 8192
    PTS = cnt + 16 * npatch + 64 + 256
    IB = PTS + 16 * pts_cap
    DSO = IB + 4 * ib_cap
    mem = Mem(DSO + 16 * pts_cap + 1024, {})
    for i, c in enumerate(cps):
        mem.put(mem.heap, VS + 16 * i, [f2u(x) for x in c])
    cb = bytearray(64)
    mem.put(cb, 0, [f2u(x) for x in factors])
    mem.put(mem.heap, 0, [npatch, 0, 1, 4, VS, HSO])                                 # AGX3C_HS_P_*
    run(hs, mem, 0, npatch * hp['ncp_out'], local=hp['ncp_out'], tgmem=hs_tg, slots={1: cb})
    T = 128
    mem.put(mem.heap, T, [npatch, 0, HSO - T, stride, cnt - T, PTS - T, IB - T, hp['part'], hp['points'], hp['ccw']])
    run(listing(['--tsk', str(2 * hp['domain'])]), mem, T, npatch)
    mem.put(mem.heap, PS_OFF, [npatch, cnt - PS_OFF])
    run(listing(['--gsk', 'prefix']), mem, PS_OFF, 64, tgmem=256)
    nidx, npts = mem.get(mem.heap, cnt + 16 * (npatch - 1), 2)
    assert npts <= pts_cap and nidx <= ib_cap
    run(listing(['--tsk', str(2 * hp['domain'] + 1)]), mem, T, npatch)
    if hp['domain'] == 1: run(listing(['--tsk', '6']), mem, T, npatch)     # GEO2
    D = 384
    mem.put(mem.heap, D, [npts, 0, PTS - D, HSO - D, DSO - D])                         # AGX3C_DS_P_*
    if npts:
        run(ds, mem, D, npts)
    ib = mem.get(mem.heap, IB, nidx)
    rec = lambda i: tuple(u2f(x) for x in mem.get(mem.heap, DSO + 16 * i, 4))
    return [tuple(rec(ib[3 * t + k]) for k in range(3)) for t in range(nidx // 3)], hp, dp


QUAD = [(-1.0, -1.0, 0.0, 1.0), (-1.0, 1.0, 0.0, 1.0), (1.0, -1.0, 0.0, 1.0), (1.0, 1.0, 0.0, 1.0)]   # the test context's quad as the 4 control points


def test_wine_quad_tessellation_ccw_cw():
    """factors 1: the two triangles Wine expects through SO (expected_quad_ccw / _cw)"""
    tri, hp, dp = tess_draw(wine_dxbc('hs_quad_ccw_code'), [1.0] * 6, QUAD)
    assert hp['domain'] == 1 and hp['part'] == 2 and hp['ccw'] == 1 and hp['ncp_out'] == 4
    assert tri == [((-1, -1, 0, 1), (1, -1, 0, 1), (-1, 1, 0, 1)), ((-1, 1, 0, 1), (1, -1, 0, 1), (1, 1, 0, 1))]
    tri, hp, _ = tess_draw(wine_dxbc('hs_quad_cw_code'), [1.0] * 6, QUAD)
    assert hp['ccw'] == 0
    assert tri == [((-1, -1, 0, 1), (-1, 1, 0, 1), (1, -1, 0, 1)), ((-1, 1, 0, 1), (1, 1, 0, 1), (1, -1, 0, 1))]


def test_wine_quad_tessellation_counts():
    """the SO_STATISTICS of Wine: edges 2 / inside 1 -> 8 triangles; edge 0 = 0 culls the patch; edge 0 = 5 -> 11; every DS position is the bilinear patch at its domain point"""
    hs = wine_dxbc('hs_quad_ccw_code')
    for f, n in (([2.0, 2.0, 2.0, 2.0, 1.0, 1.0], 8), ([0.0, 2.0, 2.0, 2.0, 1.0, 1.0], 0), ([5.0, 2.0, 2.0, 2.0, 1.0, 1.0], 11)):
        tri, _, _ = tess_draw(hs, f, QUAD)
        assert len(tri) == n, (f, len(tri))
        for t in tri:
            for p in t:
                assert -1.0 <= p[0] <= 1.0 and -1.0 <= p[1] <= 1.0 and p[2:] == (0.0, 1.0)


def test_hs_ds_two_instances():
    """2 draw instances = 2 patches: the second patch reads the second instance's control points (offset by 0.5 in z) and its points carry patch 1"""
    cps = QUAD + [(x, y, 0.5, w) for (x, y, z, w) in QUAD]
    tri, _, _ = tess_draw(wine_dxbc('hs_quad_ccw_code'), [1.0] * 6, cps)
    assert len(tri) == 4 and [t[0][2] for t in tri] == [0.0, 0.0, 0.5, 0.5]
    assert [p[:2] for t in tri[2:] for p in t] == [p[:2] for t in tri[:2] for p in t]



# ---------------------------------------------------------------- HSSPLIT: the hull shader as ncp_out control-point kernels + one patch-constant kernel (a 16-arm switch HS is over the 45056-byte compute limit as one kernel)
def hs_split_vs_single(hs_path, ncp_in, vs_nout, npatch, seed=7, gg=GG):
    """run the HS once as the single kernel and once as ncp_out + 1 launches (workgroup size 1, same parameter block): the HS output areas must be byte-identical; -> (area bytes, props, sizes)"""
    ts = (vs_nout, ncp_in, 0, 0, 0, 0)
    hs, hp, hs_tg = compile_ts('hscs', hs_path, ts, gg=gg)
    ncp = hp['ncp_out']
    split = [compile_ts('hscs', hs_path, ts, ['--ts-cp-sel', str(k + 1)], gg)[0] for k in range(ncp)] + [compile_ts('hscs', hs_path, ts, ['--ts-cp-sel', '0xffff'], gg)[0]]
    VS, HSO = 1024, 1024 + 16 * vs_nout * ncp_in * npatch + 256
    stride = hp['stride']
    rnd = random.Random(seed)
    cb = bytearray(65536)
    mem0 = Mem(HSO + stride * npatch + 1024, {})
    for i in range(npatch * ncp_in * vs_nout * 4):
        mem0.put(mem0.heap, VS + 4 * i, [f2u(rnd.uniform(-2.0, 2.0))])
    for i in range(0, 4096, 4):
        mem0.put(cb, i, [f2u(rnd.uniform(0.5, 4.0))])
    mem0.put(mem0.heap, 0, [npatch, 0, npatch, ncp_in * npatch, VS, HSO])      # AGX3C_HS_P_*: count, base, patches per instance, vertices, VS records, HS output
    a, b = Mem(len(mem0.heap), {}), Mem(len(mem0.heap), {})
    a.heap[:] = mem0.heap
    b.heap[:] = mem0.heap
    run(hs, a, 0, npatch * ncp, local=ncp, tgmem=hs_tg, slots={n: bytearray(cb) for n in range(1, 8)})
    sizes = []
    for prog in split:
        run(prog, b, 0, npatch, local=1, slots={n: bytearray(cb) for n in range(1, 8)})
        sizes.append(len(prog[0]))
    assert any(a.heap[HSO:HSO + stride * npatch]), 'the single kernel wrote nothing'
    return a.heap[HSO:HSO + stride * npatch], b.heap[HSO:HSO + stride * npatch], hp, sizes


def test_hs_split_equals_single_wine_quad():
    """the Wine quad HS (4 control points, tess factors from a constant buffer): 4 control-point kernels + the patch-constant kernel write the same patch area as the one kernel"""
    a, b, hp, sizes = hs_split_vs_single(wine_dxbc('hs_quad_ccw_code'), 4, 1, 3)
    assert hp['ncp_out'] == 4 and len(sizes) == 5
    assert a == b


def test_hs_split_equals_single_subd11():
    """the SDK's SubD11 hull shader (SubDToBezierHS, a 16-way switch on SV_OutputControlPointID over a 32-point InputPatch, dxilconv DXIL captured from directxtk sdk_subd11 on the M5: data/hs_subd11.drv.bin): as one kernel
    it is 63-69 KB (the driver refuses a compute kernel over 45056 bytes), as 16 control-point kernels + the patch-constant kernel every one is small, and the patch areas are byte-identical to the single kernel's"""
    a, b, hp, sizes = hs_split_vs_single(os.path.join(HERE, 'data', 'hs_subd11.drv.bin'), 32, 9, 2, gg='0x40800000')   # TSLOOP only (the mask the capture was analysed with)
    assert hp['ncp_out'] == 16 and len(sizes) == 17
    assert a == b
    path = os.path.join(HERE, 'data', 'hs_subd11.drv.bin')
    def code_size(*extra):
        r = subprocess.run([AGX3CC, '--stage', 'hscs', '--gg', '0x40800000', '--ts', '9,32,0,0,16,0', *extra, '--name', 'k', '-o', tempfile.mkdtemp(), path], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        return int([l for l in r.stdout.splitlines() if l.startswith('code_size ')][0].split()[1])
    assert code_size() > 45056                                                  # the cause: the single kernel is over the compute limit
    assert max(code_size('--ts-cp-sel', str(k + 1)) for k in range(16)) < 8192 and code_size('--ts-cp-sel', '0xffff') < 45056


def test_ds_subd11_texture_sampler_tstex():
    """TSTEX (subd11ds): the SDK's SubD11 domain shader (1 Texture2D + 1 sampler + 1 CBV, data/ds_subd11.drv.bin) is refused with the compute binding contract text when the key has no compact slots (the old
    behaviour, bit clear), and compiles with compact_slots == 2 (--compact-slots-tex): the texture / sampler take descriptor set 1 / 2 slot 0 (binding class 3 / 5), the CBV keeps binding = register
    (class 2 reg 0 -> slot 1 + the two descriptor pairs), the buffers are not renumbered"""
    path = os.path.join(HERE, 'data', 'ds_subd11.drv.bin')
    base = [AGX3CC, '--stage', 'dscs', '--gg', '0x40800000', '--ts', '33,32,2,24,16,6', '--name', 'k', '-o']
    r = subprocess.run(base + [tempfile.mkdtemp(), path], capture_output=True, text=True)
    assert r.returncode != 0 and 'compact_slots' in (r.stdout + r.stderr)
    r = subprocess.run(base + [tempfile.mkdtemp(), '--compact-slots-tex', path], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    b = [tuple(int(x) for x in l.split()[2::2]) for l in r.stdout.splitlines() if l.startswith('binding cls ')]   # (cls, space, reg, slot)
    assert (3, 0, 0, 0) in b and (5, 0, 0, 0) in b
    assert [x for x in b if x[0] == 2 and x[2] == 0] and len([x for x in b if x[0] in (3, 4, 5)]) == 2
    assert next(x for x in b if x[0] == 2 and x[2] == 0)[3] == 3      # slot 1 + 2 descriptor pairs
    assert max(x[3] for x in b if x[0] == 2) <= 7                       # only the used CBV slots are listed: the 8 kernel slots also hold the descriptor pairs


def test_vs_cs_cbuffer_index_through_movs_cbidx():
    """CBIDX (subd11): the SDK's SubD11 vertex shader (data/vs_subd11_cbidx.drv.bin) reaches the vs_cs pass with the cbuffer handle as mov(vec2(1, 0).x): refused as 'indirect constant buffer index' with the
    bit clear (the old behaviour), compiles with the bit (the index resolves to the constant); a stream-output kernel must be a real kernel (code_size > 0)"""
    src = open(os.path.join(os.path.dirname(HERE), 'native', 'agx3c.h')).read()
    bit = int(re.search(r'#define AGX3C_GG_CBIDX\s+\(1ull << (\d+)\)', src).group(1))
    path = os.path.join(HERE, 'data', 'vs_subd11_cbidx.drv.bin')
    base = [AGX3CC, '--stage', 'vscs', '--vscs', '12', '--name', 'k', '-o']
    r = subprocess.run(base + [tempfile.mkdtemp(), path], capture_output=True, text=True)
    assert r.returncode != 0 and 'indirect constant buffer index' in (r.stdout + r.stderr)
    r = subprocess.run(base + [tempfile.mkdtemp(), '--gg', hex(1 << bit), path], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    assert int(re.search(r'code_size (\d+)', r.stdout).group(1)) > 0
