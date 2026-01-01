#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S7 GLSL compute front end: glslangValidator -V (SPIR-V) -> `agx3c glsl` (spirv_to_nir, the stage-1 pipeline, back end, NIR evaluator as the reference) -> listing + json.
The header line `// agx3c: grid X,Y,Z local X,Y,Z nout N [in N] [xin N] [args N]` of a shader gives the dispatch and the buffer sizes.
    python3 tools/agx3c/glsl.py kernels/glsl/h02_hash.comp [--out DIR]
-> one of: 'ok', 'refused <message>' (a clean refusal), 'glslang <message>' (the GLSL does not compile), 'wrong' / 'crash' (a bug)"""
import json
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.environ.get('OUT', './scratch/agx3c-build/agx3c')
GLSLANG = 'glslangValidator'


def header(path: str) -> dict:
    h = {'grid': '64,1,1', 'local': '64,1,1', 'nout': '64', 'in': None, 'xin': None, 'args': None}
    for ln in open(path):
        m = re.match(r'//\s*agx3c:\s*(.*)', ln)
        if m:
            toks = m.group(1).split()
            for k in range(0, len(toks) - 1, 2):
                h[toks[k]] = toks[k + 1]
            break
    return h


def compile_glsl(path: str, outdir: str, seeds: int = 8, extra=()):
    """-> (status, message, name)"""
    os.makedirs(outdir, exist_ok=True)
    name = os.path.splitext(os.path.basename(path))[0]
    spv = os.path.join(outdir, name + '.spv')
    r = subprocess.run([GLSLANG, '-V', '--target-env', 'vulkan1.1', path, '-o', spv], capture_output=True, text=True)
    if r.returncode != 0:
        return 'glslang', (r.stdout + r.stderr).strip().splitlines()[-1][:200] if (r.stdout + r.stderr).strip() else 'failed', name
    h = header(path)
    cmd = [os.path.join(OUT, 'agx3c'), 'glsl', spv, '--grid', h['grid'], '--local', h['local'], '--nout', h['nout'], '--out', outdir, '--seeds', str(seeds)]
    if h['in']:
        cmd += ['--in-words', h['in']]
    if h['xin']:
        cmd += ['--xin-words', h['xin']]
    if h['args']:
        cmd += ['--args', h['args']]
    r = subprocess.run(cmd + list(extra), capture_output=True, text=True)
    if r.returncode < 0 or 'Assertion' in r.stderr or 'Segmentation' in r.stderr:
        return 'crash', (r.stderr.strip().splitlines() or ['signal %d' % -r.returncode])[-1][:200], name
    line = (r.stdout.strip().splitlines() or [''])[-1]
    if r.returncode == 0 and ': ok' in line:
        return 'ok', line, name
    m = re.search(r'error: (.*)', line)
    return 'refused', (m.group(1) if m else (line or r.stderr.strip()))[:200], name


def main():
    from tools.agx3c import fuzz7
    out = './scratch/agx3c-scratch-s7/glsl'
    paths = [a for a in sys.argv[1:] if not a.startswith('--')]
    if '--out' in sys.argv:
        out = sys.argv[sys.argv.index('--out') + 1]
        paths = [p for p in paths if p != out]
    rc = 0
    for p in paths:
        st, msg, name = compile_glsl(p, out)
        extra = ''
        if st == 'ok':
            why = fuzz7.check_one(os.path.join(out, name + '.json'))
            st, extra = ('ok', 'interpreter == evaluator on 8 seeds') if why is None else ('wrong', why)
        print('%s: %s %s %s' % (name, st, msg if st != 'ok' else '', extra))
        rc |= st in ('wrong', 'crash')
    return rc


if __name__ == '__main__':
    sys.path.insert(0, os.path.join(HERE, '..', '..'))
    sys.exit(main())
