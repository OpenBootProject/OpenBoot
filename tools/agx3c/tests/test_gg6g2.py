# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""GG6G2: geometry shaders in a real process.  (1) the passthrough vertex program of the final draw exports the pixel program's interpolation slots (key vs_vary), a slot with no GS
output cell reads 0; (2) a GS draw end to end on the interpreter through the UMD planner's layout (tests/agxumd_host/tools/prerast_plan: the launches, parameter blocks and heap
offsets agx_d11_prerast_draw writes) and the final draw's inputs (the passthrough's vertex buffer = the GS records, the GS index buffer, the output topology).
Needs AGX3CC (and glslangValidator / dxc for the twins); SKIPs without them."""
import os
import shutil
import subprocess
import tempfile

import pytest

AGX3CC = os.environ.get('AGX3CC', './scratch/agx-gg6g2-build/native/agx3cc')
GLSLANG = shutil.which('glslangValidator')
HERE = os.path.dirname(os.path.abspath(__file__))
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK), reason='agx3cc not available')
GG = 0xd3d | 0x10000000 | 0x20000000


def _cc(args, src='/dev/null', stage=None):
    d = tempfile.mkdtemp()
    cmd = [AGX3CC] + args + ['--name', 'k', '-o', d]
    if stage:
        spv = os.path.join(d, 'k.spv')
        subprocess.run([GLSLANG, '-V', '-S', 'vert', src, '-o', spv], check=True, capture_output=True)
        cmd += ['--spirv', '--stage', stage, spv]
    else:
        cmd += [src]
    r = subprocess.run(cmd, capture_output=True, text=True)
    return r, (lambda n: open(os.path.join(d, 'k.' + n), 'rb').read())


@pytest.mark.skipif(not GLSLANG, reason='no glslangValidator')
def test_passthrough_exports_the_pixel_slots_and_zero_for_a_missing_cell():
    vary = sum((['--vvary', v] for v in ('1.0', '1.1', '2.2')), [])
    r, rd = _cc(['--passthrough', '3', '--gg', hex(GG)] + vary)
    assert r.returncode == 0, r.stderr
    r2, rd2 = _cc(['--gg', hex(GG), '--vgen', '48', '--vattr', '0,0,4', '--vattr', '1,16,4', '--vattr', '2,32,4'] + vary, os.path.join(HERE, 'gg6g2', 'pt3z.vert'), 'vs')
    assert r2.returncode == 0, r2.stderr
    assert rd('code.bin') == rd2('code.bin') and rd('rec.bin') == rd2('rec.bin')


def test_ptvs0_exact_exports_and_clip_cells():
    """GEO3 (PTVS0): --ptvs-exact exports exactly the pixel slots (none for a pixel program with no varying: 120 code bytes against 200 for the every-cell form);
    with the last cells of the record as clip / cull components a clip slot (location 20) reads its cell, a cull slot reads the (c < 0) indicator; default build unchanged"""
    r0, rd0 = _cc(['--passthrough', '2', '--gg', hex(GG)])
    r1, rd1 = _cc(['--passthrough', '2', '--ptvs-exact', '--gg', hex(GG)])
    assert r0.returncode == 0 and r1.returncode == 0, r0.stderr + r1.stderr
    assert len(rd0('code.bin')) > len(rd1('code.bin'))
    rc, rdc = _cc(['--passthrough', '3', '--ptvs-exact', '--vclip', '1,0,20,22', '--vvary', '20.0', '--gg', hex(GG)])
    ru, rdu = _cc(['--passthrough', '3', '--ptvs-exact', '--vclip', '0,1,20,22', '--vvary', '22.0', '--gg', hex(GG)])
    rn, rdn = _cc(['--passthrough', '3', '--ptvs-exact', '--vclip', '1,0,20,22', '--gg', hex(GG)])
    assert rc.returncode == 0 and ru.returncode == 0 and rn.returncode == 0, rc.stderr + ru.stderr + rn.stderr
    assert rdc('code.bin') != rdn('code.bin') and rdu('code.bin') != rdc('code.bin')
    assert len(rdc('code.bin')) > len(rdn('code.bin'))        # the clip export adds the load + export of the cell


# ---------------------------------------------------------------- a GS draw end to end at the UMD planner's offsets
import random                                      # noqa: E402

import test_gg6g as G                              # noqa: E402

PLAN = os.environ.get('AGX_PRERAST_PLAN', './scratch/agx-gg6g2-build/tools/prerast_plan')


def plan(**kw):
    if not os.access(PLAN, os.X_OK):
        pytest.skip('no prerast_plan (cc -Iwin/gpu/agxumd tests/agxumd_host/tools/prerast_plan.c win/gpu/agxumd/agxumd_prerast.c)')
    r = subprocess.run([PLAN] + ['%s=%d' % kv for kv in kw.items()], capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr
    p = {'launch': []}
    for l in r.stdout.splitlines():
        w = l.split()
        if w[0] == 'launch':
            p['launch'].append((w[1], int(w[2]), int(w[3]), int(w[4]), int(w[5])))
        else:
            p[w[0]] = int(w[1])
    return p


def gs_draw(path, g, nvert, ninst, cb=(0, 0, 0, 0), so_size=(0, 0, 0, 0), vs_nout=3, seed=3):
    """agx_d11_prerast_draw of a point / line / triangle draw with a GS: the planner's launches and heap layout, the parameter words d11state writes (AGX3C_GSCS_P_*, PS_P_*, PG_P_*),
    the kernels on the interpreter, then the final draw's inputs: the strips of its index buffer fetched from its vertex buffer (the passthrough program's records)"""
    rnd = random.Random(seed)
    nso_buf = 1 + max([e[0] for e in g.so]) if g.so else 0
    args = ['--gscs', '0,%d,%d,%d,%d' % (g.topo, vs_nout, g.nout, g.rast)]
    if g.so:
        args += ['--gscs-bs', ','.join(str(x) for x in g.bufstream), '--vscs-so', '0,0,%d,%s' % (nso_buf, ','.join(str(x) for x in g.strides))]
        args += sum([['--vscs-soent', '%d,%d,%d,%d,%d' % e] for e in g.so], [])
    props, prog = G.compile_gs(path, args)
    dynamic = bool(g.so) and any(x < 0 for x in props['static'])
    p = plan(shape=2, topology=g.topo, count=nvert, instances=ninst, vs_nout=vs_nout, gs_nout=g.nout, gs_maxvert=g.maxvert, gs_instances=g.inv,
             gs_out_topo=g.npv, gs_nrs=props['nrs'], gs_dynamic=int(dynamic), so=int(bool(g.so)))
    assert [l[0] for l in p['launch']] == ['vs_cs'] + (['gs_count', 'prefix_sum', 'pre_gs'] if dynamic else []) + ['gs_cs']
    assert p['gs_win'] == props['win'] and p['gs_maxv'] == props['maxv']
    vsrec = [[[rnd.getrandbits(32) & 0x3fffffff | 0x3c000000 for _ in range(4)] for _ in range(vs_nout)] for _ in range(nvert * ninst)]
    room = [so_size[b] if so_size[b] else None for b in range(4)]
    ref = G.model(g, nvert, ninst, vsrec, cb, (0, 0, 0, 0), room)
    mem = G.Mem(p['bytes'], {1 + b: max(so_size[b], 16) for b in range(4)})
    for i, r in enumerate(vsrec):                  # what vs_cs writes (GG6F / GG6S: tested on its own)
        mem.put(mem.heap, p['vsout_off'] + 16 * vs_nout * i, sum(r, []))
    cbs = 1 + nso_buf
    mem.bufs[cbs] = bytearray(256)
    mem.put(mem.bufs[cbs], 0, list(cb))
    slots = [1 + b for b in range(nso_buf)] + [cbs]
    gs_po = p['launch'][-1][4]
    T = p['gs_threads']
    used = [any(e[0] == b for e in g.so) and so_size[b] > 0 for b in range(4)]
    for name, groups, base, threads, po in p['launch'][1:]:     # every parameter block first (agx_d11_prerast_draw writes them all before the first dispatch)
        if name in ('gs_cs', 'gs_count'):
            lim = [0] * 4 if dynamic else ref['written']        # dynamic: pre_gs writes the limits into the GS_CS block
            mem.put(mem.heap, po, [threads, base, G.nprims(g.topo, nvert), nvert, p['vsout_off'] - po, p['gsout_off'] - po, p['ib_off'] - po, p['counts_off'] - po] + [0] * 4 + lim)
        elif name == 'prefix_sum':
            mem.put(mem.heap, po, [T, p['counts_off'] - po])
        else:
            stat = [props['static'][s] & 0xffffffff if props['static'][s] >= 0 else 0xffffffff for s in range(4)]
            bs = [g.bufstream[b] if used[b] else 0xffffffff for b in range(4)]
            mem.put(mem.heap, po, [T, p['counts_off'] - po, gs_po - po, p['result_off'] - po, g.npv] + stat + bs + list(g.strides) + [so_size[b] if used[b] else 0 for b in range(4)])
    for name, groups, base, threads, po in p['launch'][1:]:
        if name in ('gs_cs', 'gs_count'):
            G.run(prog if name == 'gs_cs' else G.compile_gs(path, ['--gscs', '1' + args[1][1:]] + args[2:])[1], mem, po, threads, slots=slots)
        elif name == 'prefix_sum':
            G.run(G.compile_internal('prefix'), mem, po, 64, tgmem=256)
        else:
            G.run(G.compile_internal('pregs'), mem, po, 1, local=1)
    if dynamic:                                    # what agx_d11_so_resolve reads back: generated, written, overflow, bytes per buffer
        r = mem.get(mem.heap, p['result_off'], 16)
        assert r[0:4] == ref['generated'] and r[4:8] == ref['written']
        assert r[12:16] == [ref['written'][g.bufstream[b]] * g.npv * g.strides[b] if used[b] else 0 for b in range(4)]
    for b in range(nso_buf):
        assert mem.get(mem.bufs[1 + b], 0, so_size[b] // 4) == [ref['so'][b].get(4 * i, 0) for i in range(so_size[b] // 4)], 'SO buffer %d' % b
    if g.rast > 3:
        return ref, None
    # the final draw: R32_UINT indices with restart, vertex buffer = the records at final_vb_off (stride 16 * nout), the output topology's strips
    assert p['final_indexed'] == 1 and p['final_nout'] == g.nout and p['final_stride'] == 16 * g.nout
    assert p['final_topology'] == {1: 1, 2: 3, 3: 5}[g.npv]
    idx = mem.get(mem.heap, p['ib_off'], p['final_count'])
    fetch = lambda i: [mem.get(mem.heap, p['final_vb_off'] + p['final_stride'] * i + 16 * c, 4) for c in range(g.nout)]
    got, cur = [], []
    for i in idx + [G.RESTART]:
        if i == G.RESTART or g.npv == 1:
            if i != G.RESTART:
                cur.append(fetch(i))
            if len(cur) >= g.npv:
                got.append(cur)
            cur = []
        else:
            cur.append(fetch(i))
    exp = []
    for t in range(T):
        th = [k for k in ref['rec'] if (k // ref['maxv']) == t * ref['nrs']]
        verts = {k - t * ref['nrs'] * ref['maxv']: ref['rec'][k] for k in th}
        for st in ref['strips'][t]:
            if g.npv == 1:
                exp += [[verts[v]] for v in st]
            elif len(st) >= g.npv:
                exp.append([verts[v] for v in st])
    assert got == exp
    return ref, got


def test_e2e_wine_geometry_shader_final_draw():
    """Wine test_geometry_shader: 3 points -> a triangle strip of 4 each; the final draw sees 3 strips of the GS's vertices (static, no SO: vs_cs -> gs_cs)"""
    g = G.GSDesc(G.gs_wine_geometry_shader, 1, 3, 4, 1, 3)
    ref, got = gs_draw(G.wine_dxbc('test_geometry_shader'), g, 3, 1)
    assert len(got) == 3 and all(len(s) == 4 for s in got)


def test_e2e_four_streams_dynamic_so_and_final_draw():
    """s6: 4 streams (9 cells: no rasterised stream, the passthrough holds 8), SO of every stream, data-dependent: vs_cs -> gs_count -> prefix_sum -> pre_gs -> gs_cs at the planner's offsets; the result block is
    what the CPU readback applies"""
    g = G.GSDesc(G.gs_s6, 1, 9, 8, 1, 1, rast=4, so=[(0, 2, 0, 4, 0), (1, 4, 0, 4, 0), (2, 6, 0, 4, 0), (3, 8, 0, 4, 0)], bufstream=(0, 1, 2, 3), strides=(16, 16, 16, 16))
    ref, got = gs_draw(G.dxil('s6_streams'), g, 20, 2, cb=(5, 12, 0, 20), so_size=(16 * 8, 16 * 20, 16, 16 * 50))
    assert ref['generated'] == [10, 48, 0, 40] and ref['written'] == [8, 20, 0, 40] and got is None


def test_e2e_nested_ifs_strip_instances():
    """s7 (Emit in nested ifs, state in locals) as a 2-instance draw; and s1 (static strip with SO) through the plan"""
    g = G.GSDesc(G.gs_s7, 1, 3, 8, 1, 1, so=[(0, 2, 0, 4, 0)], strides=(16, 0, 0, 0))
    gs_draw(G.dxil('s7_nested'), g, 8, 2, cb=(5, 3, 6, 0), so_size=(16 * 64, 0, 0, 0))
    g = G.GSDesc(G.gs_s1, 1, 3, 4, 1, 3, so=[(0, 2, 0, 4, 0)], strides=(16, 0, 0, 0))
    ref, got = gs_draw(G.dxil('s1_strip'), g, 5, 2, so_size=(16 * 3 * 20, 0, 0, 0))
    assert len(got) == 10


def test_e2e_wine_so_statistics_no_rasterised_stream():
    g = G.GSDesc(G.gs_wine_so_statistics, 1, 5, 32, 1, 1, rast=4, so=[(b, 1 + b, 0, 4, 0) for b in range(4)], bufstream=(0, 1, 2, 3), strides=(16, 16, 16, 16))
    ref, got = gs_draw(G.wine_dxbc('test_so_statistics_query'), g, 7, 1, cb=(2, 8, 3, 7), so_size=(256, 256, 256, 64), vs_nout=2)
    assert got is None and ref['written'] == [2, 7, 3, 4]
