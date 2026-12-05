# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""GG6T2: a domain shader feeding a geometry shader with stream output (Wine test_quad_tessellation) end to end on the interpreter, at the UMD planner's offsets
(tests/agxumd_host/tools/prerast_plan with nidx / npts = agx_prerast_tess_chain2) and with the parameter words agx_d11_prerast_draw writes:
chain 1 vs records -> hs_cs -> tess_count -> prefix_sum, the CPU read of the totals, chain 2 tess_emit -> ds_cs (one thread per tessellator index, AGX3C_DS_P_IB)
-> gs_cs (the DS records as a triangle list, SO of SV_Position into buffer 0), then the final draw's inputs (the GS strips through its R32 index buffer).
Needs AGX3CC and the prerast_plan tool; SKIPs without them or without the Wine source."""
import os
import subprocess
import tempfile

import pytest

from tools.agx3c.tests import test_gg6t as T
from tools.agx3c.tests import test_gg6g as G

AGX3CC = T.AGX3CC
PLAN = os.environ.get('AGX_PRERAST_PLAN', '')
ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..')
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK), reason='agx3cc not available')
QUAD = T.QUAD
CCW = [((-1, -1, 0, 1), (1, -1, 0, 1), (-1, 1, 0, 1)), ((-1, 1, 0, 1), (1, -1, 0, 1), (1, 1, 0, 1))]     # Wine expected_quad_ccw
CW = [((-1, -1, 0, 1), (-1, 1, 0, 1), (1, -1, 0, 1)), ((-1, 1, 0, 1), (1, 1, 0, 1), (1, -1, 0, 1))]      # Wine expected_quad_cw


def plan_tool():
    """AGX_PRERAST_PLAN, else the tool built once from this tree's planner"""
    if PLAN:
        return PLAN
    if 'plan' not in T._cache:
        out = os.path.join(tempfile.mkdtemp(), 'prerast_plan')
        r = subprocess.run(['cc', '-std=gnu11', '-O1', '-I' + os.path.join(ROOT, 'win', 'gpu', 'agxumd'), '-o', out, os.path.join(ROOT, 'tests', 'agxumd_host', 'tools', 'prerast_plan.c'),
                            os.path.join(ROOT, 'win', 'gpu', 'agxumd', 'agxumd_prerast.c')], capture_output=True, text=True)
        if r.returncode:
            pytest.skip('prerast_plan does not build: ' + r.stderr[-200:])
        T._cache['plan'] = out
    return T._cache['plan']


def plan(**kw):
    r = subprocess.run([plan_tool()] + ['%s=%d' % kv for kv in kw.items()], capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr
    p = {'launch': []}
    for l in r.stdout.splitlines():
        w = l.split()
        if w[0] == 'launch':
            p['launch'].append((w[1], int(w[2]), int(w[3]), int(w[4]), int(w[5])))
        else:
            p[w[0]] = int(w[1])
    return p


def compile_ds(hp, ds_ib):
    d = tempfile.mkdtemp()
    args = [AGX3CC, '--stage', 'dscs', '--gg', T.GG, '--ts', '0,0,%d,%d,%d,2' % (hp['cp_nout'], hp['npc'], hp['ncp_out'])] + (['--ts-ds-ib'] if ds_ib else [])
    r = subprocess.run(args + ['--listing', '--name', 'k', '-o', d, T.wine_dxbc('ds_quad_code')], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    kv = dict(l.split(' ', 1) for l in r.stdout.splitlines() if ' ' in l)
    return [l for l in open(os.path.join(d, 'k.s')).read().splitlines() if l.startswith('op') or l.rstrip().endswith(':')], int(kv['frame_words'])


def quad_draw(hs_arr, factors, cps, so_room=1024):
    """agx_d11_prerast_draw of Wine quad_tessellation's draw (4-control-point patch list, len(cps) / 4 instances, the GS + SO bound): -> (SO triangles, final-draw triangles, totals, so words)"""
    hs, hp, hs_tg = T.compile_ts('hscs', T.wine_dxbc(hs_arr), (2, 4, 0, 0, 0, 0))
    ds = compile_ds(hp, True)
    gsp = G.wine_dxbc('test_quad_tessellation')
    props, gs = G.compile_gs(gsp, ['--gscs', '0,4,2,2,0', '--gscs-bs', '0,0,0,0', '--vscs-so', '0,0,1,16,0,0,0', '--vscs-soent', '0,0,0,4,0'])
    assert props['static'][0] == 1 and props['maxvert'] == 3 and props['out_prim'] == 3
    npatch = len(cps) // 4
    kw = dict(shape=4, topology=36, count=len(cps), instances=1, vs_nout=2, ds_nout=2, hs_ncp_out=hp['ncp_out'], hs_stride=hp['stride'], ts_domain=hp['domain'],
              ts_points=hp['points'], gs_nout=2, gs_maxvert=3, gs_out_topo=3, gs_nrs=1, so=1)
    p1 = plan(**kw)
    names = [l[0] for l in p1['launch']]
    assert names == ['vs_cs', 'hs_cs', 'tess_count', 'prefix_sum', 'tess_emit', 'tess_emit2', 'ds_cs', 'gs_cs']
    L = {n: l for n, l in zip(names, p1['launch'])}
    area = p1['bytes']
    mem = G.Mem(area + (1 << 20), {1: so_room, 2: 256, 9: 64})      # GS slots: u1 = SO buffer 0, then b0; the HS's b0 = the factors
    for i, c in enumerate(cps):                                  # what vs_cs writes: cell 0 = SV_Position, cell 1 = register 0 (the HS input)
        mem.put(mem.heap, p1['vsout_off'] + 32 * i, [T.f2u(x) for x in c] * 2)
    mem.put(mem.bufs[9], 0, [T.f2u(x) for x in factors])
    # chain 1 (every block of the chain first, as d11state)
    po = L['hs_cs'][4]
    mem.put(mem.heap, po, [npatch, 0, npatch, len(cps), p1['vsout_off'] - po, p1['gsout_off'] - po])
    tc = L['tess_count'][4]
    tsblk = lambda po_, a2: [npatch, 0, p1['gsout_off'] - po_, hp['stride'], p1['counts_off'] - po_, (a2 - po_) & 0xffffffff, 0, hp['part'], hp['points'], hp['ccw']]
    mem.put(mem.heap, tc, tsblk(tc, -area))
    ps = L['prefix_sum'][4]
    mem.put(mem.heap, ps, [npatch, p1['counts_off'] - ps])
    T.run(hs, mem, po, npatch * hp['ncp_out'], local=hp['ncp_out'], tgmem=hs_tg, slots={1: mem.bufs[9]})
    T.run(T.listing(['--tsk', str(2 * hp['domain'])]), mem, tc, npatch)
    T.run(T.listing(['--gsk', 'prefix']), mem, ps, 64, tgmem=256)
    nidx, npts = mem.get(mem.heap, p1['counts_off'] + 16 * (npatch - 1), 2)
    if not nidx or not npts:
        return [], [], (nidx, npts), []
    p = plan(nidx=nidx, npts=npts, **kw)
    a2 = area                                                    # agx_prerast_heap_take after the draw's area (256-aligned)
    pts, ib, dso = a2 + p['ts2_pts_off'], a2 + p['ts2_ib_off'], a2 + p['ts2_ds_off']
    gcnt, gout, gib = a2 + p['ts2_gscnt_off'], a2 + p['ts2_gsout_off'], a2 + p['ts2_gsib_off']
    thr = p['gs_threads']
    assert thr == nidx // 3 and p['final_count'] == thr * p['gs_win']
    written = min(thr, so_room // 48)                            # the static SO limit (agx_prerast_gs_so_static)
    te, dc, gc = L['tess_emit'][4], L['ds_cs'][4], L['gs_cs'][4]
    blk = tsblk(te, pts)
    blk[6] = ib - te
    mem.put(mem.heap, te, blk)
    te2 = L['tess_emit2'][4]                                     # GEO2: the quad emit kernel is two launches (points, indices)
    blk2 = tsblk(te2, pts)
    blk2[6] = ib - te2
    mem.put(mem.heap, te2, blk2)
    mem.put(mem.heap, dc, [nidx, 0, pts - dc, p1['gsout_off'] - dc, dso - dc, ib - dc])          # AGX3C_DS_P_* + P_IB
    mem.put(mem.heap, gc, [thr, 0, nidx // 3, nidx, dso - gc, gout - gc, gib - gc, gcnt - gc, 0, 0, 0, 0, written, 0, 0, 0])
    T.run(T.listing(['--tsk', str(2 * hp['domain'] + 1)]), mem, te, npatch)
    T.run(T.listing(['--tsk', '6']), mem, te2, npatch)
    T.run(ds, mem, dc, nidx)
    G.run(gs, mem, gc, thr, slots=[1, 2])
    rec = lambda off, i, n: tuple(G.u2f(x) for x in mem.get(mem.heap, off + 32 * i, 4))
    so_words = mem.get(mem.bufs[1], 0, so_room // 4)
    sov = [tuple(G.u2f(x) for x in so_words[4 * v:4 * v + 4]) for v in range(3 * written)]
    so_tri = [tuple(sov[3 * t:3 * t + 3]) for t in range(written)]
    # the final draw: R32 strips with restart over the GS records (stride 32)
    idx = mem.get(mem.heap, gib, p['final_count'])
    strips, cur = [], []
    for i in idx + [G.RESTART]:
        if i == G.RESTART:
            if len(cur) >= 3:
                strips.append(tuple(cur))
            cur = []
        else:
            cur.append(rec(gout, i, 2))
    # the de-indexed DS records equal the per-point DS at the tessellator's indices
    tib = mem.get(mem.heap, ib, nidx)
    return so_tri, strips, (nidx, npts), (tib, [rec(dso, i, 2) for i in range(nidx)])


def test_wine_quad_tessellation_ds_gs_so_ccw_cw():
    """factors 1: the SO buffer holds Wine's expected_quad_ccw / _cw triangles (the GS appends its 3 inputs), the final draw sees the same two triangles as 2 strips"""
    so, strips, tot, _ = quad_draw('hs_quad_ccw_code', [1.0] * 6, QUAD)
    assert tot == (6, 4)
    assert so == CCW and strips == CCW
    so, strips, _, _ = quad_draw('hs_quad_cw_code', [1.0] * 6, QUAD)
    assert so == CW and strips == CW


def test_wine_quad_tessellation_ds_gs_so_counts_and_culling():
    """the SO statistics Wine checks: edges 2 / inside 1 -> 8 triangles; edge 0 = 0 culls the patch (no chain 2); edge 0 = 5 -> 11; the SO buffer full at 4 triangles = the D3D11 overflow rule"""
    for f, n in (([2.0, 2.0, 2.0, 2.0, 1.0, 1.0], 8), ([0.0, 2.0, 2.0, 2.0, 1.0, 1.0], 0), ([5.0, 2.0, 2.0, 2.0, 1.0, 1.0], 11)):
        so, strips, tot, _ = quad_draw('hs_quad_ccw_code', f, QUAD)
        assert len(so) == n and len(strips) == n and tot[0] == 3 * n, (f, len(so))
        assert so == strips
        for t in so:
            for v in t:
                assert -1.0 <= v[0] <= 1.0 and -1.0 <= v[1] <= 1.0 and v[2:] == (0.0, 1.0)
    so, strips, _, _ = quad_draw('hs_quad_ccw_code', [2.0, 2.0, 2.0, 2.0, 1.0, 1.0], QUAD, so_room=4 * 48 + 16)
    assert len(so) == 4 and len(strips) == 8 and so == strips[:4]


def test_ds_before_a_gs_is_the_per_point_ds_at_the_indices():
    """ds_cs with AGX3C_DS_P_IB (one thread per index) writes record i = the per-point DS (GG6T's kernel) of point ib[i]; two instances = two patches"""
    cps = QUAD + [(x, y, 0.5, w) for (x, y, z, w) in QUAD]
    f = [3.0, 2.0, 4.0, 2.0, 2.0, 3.0]
    so, strips, (nidx, npts), (tib, drec) = quad_draw('hs_quad_ccw_code', f, cps, so_room=48 * 64)
    tri, _, _ = T.tess_draw(T.wine_dxbc('hs_quad_ccw_code'), f, [c for c in cps])
    assert len(tri) == nidx // 3 and [tuple(drec[3 * t + k] for k in range(3)) for t in range(nidx // 3)] == tri
    assert so == tri and strips == tri
    assert [t[0][2] for t in so] == [0.0] * (len(so) // 2) + [0.5] * (len(so) // 2)


def test_ds_index_mode_default_ds_unchanged():
    """--ts-ds-ib only changes the DS kernel it is given to: the per-point DS listing is the one GG6T built (no P_IB load)"""
    hs, hp, _ = T.compile_ts('hscs', T.wine_dxbc('hs_quad_ccw_code'), (2, 4, 0, 0, 0, 0))
    a, b = compile_ds(hp, False), compile_ds(hp, True)
    assert a != b and len(b[0]) > len(a[0])
