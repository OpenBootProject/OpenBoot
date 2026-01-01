# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""CLIPGS (vkd3d clip-cull-distance-1 :579): a geometry shader whose INPUT signature has SV_ClipDistance / SV_CullDistance.  The VS_CS record then carries ceil4(nclip) + ceil4(ncull) cells after the
register cells (agx3c rec_clip_cell; --rec-clip N,C on the vs_cs key) and the GS_CS reads them (--gscs-in-clip N,C).  Without the keys the GS is refused with
'gs_cs: input slot 19 is not a VS record cell'.  Needs AGX3CC=/path/to/agx3cc and dxc (DXC); SKIPs without them."""
import os
import subprocess
import tempfile

import pytest

AGX3CC = os.environ.get('AGX3CC', './scratch/agx-clipgs-build/native/agx3cc')
DXC = os.environ.get('DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DXC, os.X_OK), reason='agx3cc or dxc not available')

S = 'struct vo { float4 pos : SV_Position; float2 clip : SV_ClipDistance; float3 clip2 : SV_ClipDistance1; float2 cull2 : SV_CullDistance1; float1 cull : SV_CullDistance; };\n'
VS = S + 'void main(float4 p : POSITION, out vo o) { o.pos = p; o.clip = p.xy; o.clip2 = p.xyz; o.cull2 = p.zw; o.cull = p.w; }\n'
GS = S + '[maxvertexcount(3)] void main(triangle vo input[3], inout TriangleStream<vo> stream) { for (uint i = 0; i < 3; ++i) { vo o = input[i]; stream.Append(o); } }\n'


def dxil(src, profile, tmp):
    h = os.path.join(tmp, profile + '.hlsl')
    o = os.path.join(tmp, profile + '.dxil')
    open(h, 'w').write(src)
    subprocess.run([DXC, '-T', profile, '-Vd', '-E', 'main', h, '-Fo', o], check=True, capture_output=True)
    return o


def cc(args, tmp):
    return subprocess.run([AGX3CC] + args + ['--listing', '-o', tmp], capture_output=True, text=True)


def test_gs_input_clip_cull_is_refused_without_the_key_and_compiles_with_it():
    with tempfile.TemporaryDirectory() as t:
        g = dxil(GS, 'gs_6_0', t)
        base = ['--stage', 'gscs', '--gscs', '0,4,4,4,0', '--rec-clip', '5,3']
        r0 = cc(base + [g], t)
        assert r0.returncode != 0 and 'input slot 19 is not a VS record cell (4 cells)' in (r0.stderr + r0.stdout)
        assert cc(base + ['--gscs-in-clip', '5,3', g], t).returncode == 0
        # the count kernel (the dynamic-count path) takes the same keys
        assert cc(['--stage', 'gscs', '--gscs', '1,4,4,4,0', '--rec-clip', '5,3', '--gscs-in-clip', '5,3', g], t).returncode == 0


def test_gs_input_cells_beyond_the_record_are_still_refused():
    with tempfile.TemporaryDirectory() as t:
        g = dxil(GS, 'gs_6_0', t)
        r = cc(['--stage', 'gscs', '--gscs', '0,4,3,4,0', '--rec-clip', '5,3', '--gscs-in-clip', '5,3', g], t)   # a record of 3 cells cannot hold position + 3 clip / cull cells
        assert r.returncode != 0 and 'not a VS record cell' in (r.stderr + r.stdout)


def test_vs_cs_stores_the_clip_cull_cells_only_with_the_key():
    with tempfile.TemporaryDirectory() as t:
        v = dxil(VS, 'vs_6_0', t)
        a = cc(['--stage', 'vscs', '--vscs', '4', v], t)
        b = cc(['--stage', 'vscs', '--vscs', '4', '--rec-clip', '5,3', v], t)
        assert a.returncode == 0 and b.returncode == 0
        # more record stores with the key: the listing differs (byte-equal otherwise)
        assert a.stdout != b.stdout
        c = cc(['--stage', 'vscs', '--vscs', '4', v], t)
        assert a.stdout == c.stdout
