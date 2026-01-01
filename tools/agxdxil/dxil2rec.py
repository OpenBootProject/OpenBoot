#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""HLSL -> DXIL container -> dxil-spirv -> SPIR-V -> our compiler (agx3c) -> shader code record.

    python3 -I tools/agxdxil/dxil2rec.py [--out DIR] [--root ./scratch/agxdxil-build] [--agxgen ~/the generator tree]

Stages (all run for real; nothing is simulated):
  1. dxc (release binary, `-Od`: see README, section 3)  tri_ps.hlsl / tri_vs.hlsl -> DXBC container with a DXIL part, signed by libdxil (what the D3D12 runtime hands a driver)
  2. dxil-spirv                                            container -> SPIR-V 1.6 (Vulkan memory model)
  3. spvnorm.py                                            dense user-varying Locations (the one thing our back end's ABI assumes of glslang output that dxil-spirv does not give)
  4. THE SEAM: the stage drivers of the compiler (tools/agx3c/frag/compile.py `compile_fragment`, vertex.py `compile_vertex`) call `glsl_to_spv` / `glsl_vertex_to_spv`
     and then run `agx3c fragment|vertex FILE.spv`.  Those two functions are replaced here (in this process only; the compiler's files are not touched) by a copy of the
     SPIR-V from step 3.  The GLSL reference source of the same shader (./scratch/agxgen/s2/s2_r6_both_own.{frag,vert}) is still passed as `src`: it is used ONLY as the
     oracle of the compiler's own checks (interpreter vs GLSL evaluator in vertex host_check) and for the listing header, never for code generation.
  5. byte comparison of the records with the records of the GLSL path.
Writes DIR/{tri_ps,tri_vs}.dxil, .spv, .n.spv, DIR/rec/*.rec.bin, DIR/report.json.  Exit 0 only when every stage ran; the comparison result is in the report (not an exit code).
"""
import argparse
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import spvnorm  # noqa: E402

REF_DIR = './scratch/agxgen/s2'
REF = {'fragment': ('s2_r6_both_own.frag', 's2_r6_both_own.fs.rec.bin'), 'vertex': ('s2_r6_both_own.vert', 's2_r6_both_own.vs.rec.bin')}
SHADERS = [('vertex', 'tri_vs', 'vs_6_0'), ('fragment', 'tri_ps', 'ps_6_0')]


def fnv1a64(b):
    h = 0xcbf29ce484222325
    for x in b:
        h = ((h ^ x) * 0x100000001b3) & 0xffffffffffffffff
    return h


def parts(b):
    """parts of a DXBC container -> [(fourcc, size)]; raises on a malformed one"""
    if b[:4] != b'DXBC':
        raise ValueError('not a DXBC container')
    total, n = struct.unpack_from('<I', b, 24)[0], struct.unpack_from('<I', b, 28)[0]
    if total != len(b):
        raise ValueError('container size field %d != file size %d' % (total, len(b)))
    out = []
    for i in range(n):
        o = struct.unpack_from('<I', b, 32 + 4 * i)[0]
        out.append((b[o:o + 4].decode('latin1'), struct.unpack_from('<I', b, o + 4)[0]))
    return out


def run(cmd, env=None):
    r = subprocess.run(cmd, capture_output=True, text=True, env=env)
    if r.returncode != 0:
        raise SystemExit('FAILED: %s\n%s%s' % (' '.join(cmd), r.stdout, r.stderr))
    return r.stdout + r.stderr


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--root', default='./scratch/agxdxil-build')
    ap.add_argument('--out', default=None)
    ap.add_argument('--agxgen', default='~/the generator tree')
    ap.add_argument('--agx3c-bin', default='./scratch/agx3c-build/agx3c-s2a/agx3c', help='the agx3c binary that has the `vertex` command (the OUT=./scratch/agx3c-build/agx3c one predates it)')
    ap.add_argument('--opt', default='-Od', help='dxc optimisation switch (default -Od)')
    a = ap.parse_args(argv)
    out = a.out or os.path.join(a.root, 'out')
    dxc = os.path.join(a.root, 'dl-dxc/bin/dxc')
    dxs = os.path.join(a.root, 'build-dxil-spirv/dxil-spirv')
    for t in (dxc, dxs, a.agx3c_bin):
        if not os.path.exists(t):
            print('tool absent: %s (tools/agxdxil/fetch_build.sh builds the host tools under %s)' % (t, a.root), file=sys.stderr)
            return 3
    os.makedirs(os.path.join(out, 'rec'), exist_ok=True)
    env = dict(os.environ, LD_LIBRARY_PATH=os.path.join(a.root, 'dl-dxc/lib'))
    report = {'dxc_opt': a.opt, 'shaders': {}}
    for stage, base, prof in SHADERS:
        w = {}
        hlsl = os.path.join(HERE, 'hlsl', base + '.hlsl')
        dxil = os.path.join(out, base + '.dxil')
        run([dxc, '-T', prof, '-E', 'main', a.opt, hlsl, '-Fo', dxil], env)
        blob = open(dxil, 'rb').read()
        w['container'] = {'file': dxil, 'bytes': len(blob), 'sha256': hashlib.sha256(blob).hexdigest(), 'fnv1a64': '%016x' % fnv1a64(blob), 'parts': parts(blob),
                          'signed': blob[4:20] != b'\0' * 16}
        assert any(p[0] == 'DXIL' for p in w['container']['parts'])
        spv, nspv = os.path.join(out, base + '.spv'), os.path.join(out, base + '.n.spv')
        run([dxs, dxil, '--output', spv])
        data, mapping = spvnorm.normalise(open(spv, 'rb').read(), stage)
        open(nspv, 'wb').write(data)
        run(['spirv-val', nspv])
        w['spirv'] = {'raw': spv, 'normalised': nspv, 'location_map': {str(k): v for k, v in mapping.items()}}
        report['shaders'][stage] = w
    # the compiler, in a child process (own interpreter state; the seam is installed there)
    child = r'''
import json, os, shutil, sys
sys.path.insert(0, sys.argv[1])
os.environ['AGX3C_BIN'] = sys.argv[2]
from tools.agx3c.frag import compile as C
from tools.agx3c.frag import vertex as V
out, ref = sys.argv[3], sys.argv[4]
n = {'fragment': os.path.join(out, 'tri_ps.n.spv'), 'vertex': os.path.join(out, 'tri_vs.n.spv')}
C.glsl_to_spv = lambda src, spv: shutil.copy(n['fragment'], spv)           # THE SEAM (fragment)
V.glsl_vertex_to_spv = lambda src, spv: shutil.copy(n['vertex'], spv)      # THE SEAM (vertex)
res = {}
m = C.compile_fragment(os.path.join(ref, 's2_r6_both_own.frag'), 'rgba8_unorm', os.path.join(out, 'rec'), name='tri_ps')
res['fragment'] = {'record': m['files']['record'], 'record_sha256': m['record_sha256'], 'ninstr': m['ninstr'], 'byte_sources': m['byte_sources'], 'tiers': m['precedent']['tiers'], 'unproven': m['unproven']}
m = V.compile_vertex(os.path.join(ref, 's2_r6_both_own.vert'), os.path.join(out, 'rec'), name='tri_vs')
res['vertex'] = {'record': m['files']['record'], 'record_sha256': m['record_sha256'], 'byte_sources': m['byte_sources'], 'host_check': {k: m['host_check'][k] for k in m['host_check'] if k in ('count', 'nverts', 'nsets')}, 'unproven': m['unproven']}
print(json.dumps(res))
'''
    cenv = dict(os.environ, PYTHONDONTWRITEBYTECODE='1')
    r = subprocess.run([sys.executable, '-I', '-c', child, a.agxgen, a.agx3c_bin, out, REF_DIR], capture_output=True, text=True, env=cenv, cwd=a.agxgen)
    if r.returncode != 0:
        sys.stderr.write(r.stdout + r.stderr)
        return 1
    res = json.loads(r.stdout.strip().splitlines()[-1])
    for stage, ent in res.items():
        rec = open(ent['record'], 'rb').read()
        ref = open(os.path.join(REF_DIR, REF[stage][1]), 'rb').read()
        ent['reference'] = os.path.join(REF_DIR, REF[stage][1])
        ent['identical_to_glsl_path_record'] = rec == ref
        if rec != ref:
            ent['differing_bytes'] = [i for i in range(min(len(rec), len(ref))) if rec[i] != ref[i]][:64]
            ent['sizes'] = [len(rec), len(ref)]
        report['shaders'][stage]['compiler'] = ent
    json.dump(report, open(os.path.join(out, 'report.json'), 'w'), indent=1, sort_keys=True)
    for stage in ('vertex', 'fragment'):
        w = report['shaders'][stage]
        print('%-8s container %5d bytes fnv %s | spirv varying map %s | record %s | identical to GLSL-path record: %s' % (
            stage, w['container']['bytes'], w['container']['fnv1a64'], w['spirv']['location_map'], w['compiler']['record_sha256'][:16], w['compiler']['identical_to_glsl_path_record']))
    return 0


if __name__ == '__main__':
    sys.exit(main())
