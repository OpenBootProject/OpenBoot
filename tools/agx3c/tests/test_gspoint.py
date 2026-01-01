# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""GSPOINT (VSDROP / GSPRIMID / POINTS): host checks of the three compiler keys with agx3cc on a dxc DXIL.  vscs_drop: a VS_CS whose VS writes a register above the record's cells compiles with the
key and is still refused without it; vs_points: the general-mode VS has one more output (the constant point size after the varyings); gscs_primid / ps_primid: the GS's SV_PrimitiveID
output and the pixel program's SV_PrimitiveID input compile with their keys and stay refused without.  SKIPs without agx3cc (AGX3CC) or dxc (DXC)."""
import os
import subprocess
import tempfile

import pytest

AGX3CC = os.environ.get('AGX3CC', './scratch/agx-gspoint-build/agx3cc')
DXC = os.environ.get('DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DXC, os.X_OK), reason='agx3cc or dxc not available')

VS = 'struct vs_data { float4 pos : SV_POSITION; float4 color : COLOR; };\nvoid main(in struct vs_data i, out struct vs_data o) { o.pos = i.pos; o.color = i.color; }\n'
GS = ('struct gs_in { float4 pos : SV_Position; float4 color : COLOR; };\nstruct gs_out { float4 pos : SV_Position; float4 color : COLOR; uint id : SV_PrimitiveID; };\n'
      '[maxvertexcount(4)] void main(point gs_in i[1], uint pid : SV_PrimitiveID, inout TriangleStream<gs_out> s) { gs_out o; o.color = i[0].color; o.id = 0; o.pos = i[0].pos; s.Append(o); o.id = 1; s.Append(o); s.Append(o); s.Append(o); }\n')
PS = 'float4 main(float4 p : SV_Position, float4 c : COLOR, uint id : SV_PrimitiveID) : SV_Target { return float4(c.xyz, id * 0.25); }\n'


def dxil(src, profile, tmp):
    h = os.path.join(tmp, 'a.hlsl')
    o = os.path.join(tmp, profile + '.dxil')
    open(h, 'w').write(src)
    subprocess.run([DXC, '-T', profile, '-Vd', '-E', 'main', h, '-Fo', o], check=True, capture_output=True)
    return o


def cc(args, tmp):
    return subprocess.run([AGX3CC] + args + ['-o', tmp], capture_output=True, text=True)


def field(r, name):
    for l in r.stdout.splitlines():
        if l.startswith(name + ' '):
            return int(l.split()[1])
    return None


def test_vscs_drop_compiles_only_with_the_key():
    with tempfile.TemporaryDirectory() as t:
        v = dxil(VS, 'vs_6_0', t)
        r0 = cc(['--stage', 'vscs', '--vscs', '2', v], t)
        assert r0.returncode != 0 and 'not a record cell' in (r0.stderr + r0.stdout)
        assert cc(['--stage', 'vscs', '--vscs', '2', '--vscs-drop', v], t).returncode == 0
        assert cc(['--stage', 'vscs', '--vscs', '3', v], t).returncode == 0       # the first draw of geometry.shader_test: nothing to drop


def test_vs_points_adds_the_point_size_output():
    with tempfile.TemporaryDirectory() as t:
        v = dxil(VS, 'vs_6_0', t)
        base = ['--stage', 'vs', '--io-by-semantic', '--vgen', '32', '--vattr', '0,0,4', '--vattr', '1,16,4'] + [x for k in range(4) for x in ('--vvary', '0.%d' % k)]
        a = cc(base + [v], t)
        b = cc(base + ['--vs-points', v], t)
        assert a.returncode == 0 and b.returncode == 0
        assert field(b, 'nouts') == field(a, 'nouts') + 1


def test_gs_and_ps_primitive_id_keys():
    with tempfile.TemporaryDirectory() as t:
        g = dxil(GS, 'gs_6_0', t)
        p = dxil(PS, 'ps_6_0', t)
        assert cc(['--stage', 'gscs', '--gscs', '0,1,3,4,0', g], t).returncode != 0          # GG6X refusal without the key
        assert cc(['--stage', 'gscs', '--gscs', '0,1,3,4,0', '--gscs-primid', '4', g], t).returncode == 0
        assert cc(['--stage', 'gscs', '--gscs', '1,1,3,4,0', '--gscs-primid', '4', g], t).returncode == 0   # the count kernel drops the store
        assert cc(['--rt-format', 'rgba32_float', '--io-by-semantic', p], t).returncode != 0   # load_primitive_id refused without ps_primid
        assert cc(['--rt-format', 'rgba32_float', '--io-by-semantic', '--ps-primid', '3', p], t).returncode == 0
