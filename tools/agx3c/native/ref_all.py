#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The Python + black box path as the REFERENCE build target of the native path (item 4 of the native task): builds the five shaders m2_vs, m2_ps, vs_cbuffer, ps_textured, cs_small with the old drivers
(frag/dxil_vs.py, frag/dxil_ps.py, frag/compile.py pieces, asm/kernelbytes.py) into REFDIR as X.code.bin / X.rec.bin, then runs agx3cc on the same inputs and compares byte for byte.
    AGX3C_BIN=<agx3c> DXILFE=<dxilfe> DXILFE_BE=<dxilfe-be> python3 tools/agx3c/native/ref_all.py REFDIR NATIVEDIR AGX3CC
Inputs: M2_DIR (win/gpu/agxumd/m2 of a development stream), SHADERS (tools/dxilfe/shaders of a development stream)."""
import os, re, shutil, subprocess, sys, tempfile
sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..')))
from tools.agx3c.asm import blackbox as BB, kernelbytes as observation  # noqa
from tools.agx3c.frag import compile as C, captures as CAP, dxil_ps, dxil_vs, record as REC, snap as SNAP, tmpl as T  # noqa

M2 = os.environ.get('M2_DIR', './scratch/agxumd-m2-wt/win/gpu/agxumd/m2')
SH = os.environ.get('SHADERS', './scratch/dxil-fe-wt/tools/dxilfe/shaders')
DXILFE = os.environ.get('DXILFE', './scratch/dxil-fe-wt/build/dxilfe')
DXILFE_BE = os.environ.get('DXILFE_BE', './scratch/dxil-fe-wt/build/dxilfe-be')

# name -> (input, agx3cc arguments)
SHADERS = {
    'm2_vs': (M2 + '/m2_vs.dxil', ['--vout', '1=0']),
    'vs_cbuffer': (SH + '/vs_cbuffer.cso', ['--vs-base', 'col_uv', '--vin', '0=0', '--vin', '1=2', '--vout', '2=0', '--vout', '1=1', '--fetch']),
    'ps_textured': (SH + '/ps_textured.cso', []),
    'm2_ps': (M2 + '/m2_ps.dxil', []),
    'cs_small': (SH + '/cs_small.cso', ['--uav-base', '1']),
}


def ref_plain_ps(dxil, d, name, rt='rgba8_unorm'):
    """frag/compile.py compile_fragment from `agx3c fragment` on: schedule adoption (snap), legalize, black box bytes, record"""
    spv = os.path.join(d, name + '.spv')
    r = subprocess.run([DXILFE, '--spv', spv, dxil], capture_output=True, text=True)
    if r.returncode:
        raise C.Refused(r.stderr)
    gen, info = C.run_backend(spv, name, rt, 'ldimm', d)
    glines = C.listing_lines(gen)
    snapped = SNAP.snap(glines, CAP.snapshot()['programs'])
    final = snapped.listing if snapped else C.legalize(glines)[0]
    main = BB.assemble_ex('\n'.join(final) + '\n').data
    return main, REC.code_record(main), bool(snapped)


def ref_cs(cso, d, name):
    out = subprocess.run([DXILFE_BE, '--uav-base', '1', cso], capture_output=True, text=True).stdout
    lines = out.split('\n')
    k = [i for i, l in enumerate(lines) if l.startswith('; agx3c back end')][0]
    p = os.path.join(d, name + '.agx3s')
    open(p, 'w').write('\n'.join(lines[k:]))
    return observation.bytes_record(p, d)['data']


def build_ref(refdir):
    os.makedirs(refdir, exist_ok=True)
    for name, (inp, _a) in SHADERS.items():
        d = tempfile.mkdtemp(prefix='ref-')
        try:
            if name in ('m2_vs', 'vs_cbuffer'):
                if name == 'm2_vs':
                    r = dxil_vs.run(inp, d, name, vout={1: 0})
                else:
                    r = dxil_vs.run(inp, d, name, base_item='code/4e5e44df53aa4cdc', vin={0: 0, 1: 2}, vout={2: 0, 1: 1}, fetch=True)
                code, rec = open(os.path.join(d, name + '.vs.main.bin'), 'rb').read(), open(os.path.join(d, name + '.vs.rec.bin'), 'rb').read()
            elif name == 'ps_textured':
                dxil_ps.compile_ps_texture(inp, d, name)
                code = open(os.path.join(d, name + '.fs.main.bin'), 'rb').read()
                rec = REC.code_record(code, bytes.fromhex(CAP.snapshot()['programs'][T.TEX_ITEM]['pre']))
            elif name == 'm2_ps':
                code, rec, snapped = ref_plain_ps(inp, d, name)
                if snapped:
                    print('note: m2_ps schedule was adopted from a capture (snap): the native path has no snap')
            else:
                code, rec = ref_cs(inp, d, name), None
            open(os.path.join(refdir, name + '.code.bin'), 'wb').write(code)
            if rec is not None:
                open(os.path.join(refdir, name + '.rec.bin'), 'wb').write(rec)
        finally:
            shutil.rmtree(d, ignore_errors=True)


def run_native(natdir, agx3cc):
    os.makedirs(natdir, exist_ok=True)
    for name, (inp, args) in SHADERS.items():
        r = subprocess.run([agx3cc, inp, '-o', natdir, '--name', name] + args, capture_output=True, text=True)
        if r.returncode:
            print('agx3cc failed on', name, r.stderr.strip())


def compare(refdir, natdir):
    bad = 0
    for name in SHADERS:
        for ext in ('code.bin', 'rec.bin'):
            a, b = os.path.join(refdir, name + '.' + ext), os.path.join(natdir, name + '.' + ext)
            if not os.path.exists(a) and not os.path.exists(b):
                continue
            ok = os.path.exists(a) and os.path.exists(b) and open(a, 'rb').read() == open(b, 'rb').read()
            print('%-12s %-9s %s' % (name, ext, ('EQUAL %d bytes' % os.path.getsize(a)) if ok else 'DIFFERENT / MISSING'))
            bad += not ok
    return bad


if __name__ == '__main__':
    refdir, natdir, cc = sys.argv[1:4]
    build_ref(refdir)
    run_native(natdir, cc)
    sys.exit(1 if compare(refdir, natdir) else 0)
