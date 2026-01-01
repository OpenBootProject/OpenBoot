# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""gaps item 1 / 2: a vertex shader that comes from DXIL (dxilfe --spv) through the back end to bytes.

    AGX3C_BIN=.../agx3c python3 -m tools.agx3c.frag.dxil_vs SHADER.dxil -o DIR [--name X] [--base code/<item>] [--vin NIRLOC.COMP=ATTR_LOC.COMP ...] [--vout NIRLOC=BASEVARYINGLOC ...] [--fetch]

Same three-part program as frag/vertex.py (docs/VERTEX.md): fetch template (only with --fetch: the attributes of the base capture), body = compiler output (agx3c vertex, black-box bytes),
output block = the base capture's captured copies / uvst / end. Without --fetch the program has no attribute fetch (SV_VertexID shaders): the body starts with the compiler's own `rld SR_VERTEXID`.
The NIR varying slot of a DXIL output is renumbered to the base capture's varying location with --vout NIRLOC=BASELOC (dxil-spirv: COLOR0 = VARYING_SLOT_VAR1 = NIR location 2 in the back end's numbering
-> base varying 0). The record is the base's record with the main program replaced (Q27.2 applies)."""
import argparse
import json
import os
import re
import subprocess
import sys

sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..')))
from tools.agx3c.asm import blackbox as BB  # noqa: E402
from tools.agx3c.frag import compile as C  # noqa: E402
from tools.agx3c.frag import vertex as V  # noqa: E402

DXILFE = os.environ.get('DXILFE', './scratch/dxil-fe-wt/build/dxilfe')


def dxil_to_spv(dxil, spv):
    r = subprocess.run([DXILFE, '--spv', spv, dxil], capture_output=True, text=True)
    if r.returncode != 0:
        raise V.Refused('dxilfe: ' + (r.stderr.strip() or r.stdout.strip())[-300:])


def run(dxil, outdir, name=None, base_item='code/c090d9489102e05c', vin=None, vout=None, fetch=False):
    name = name or os.path.splitext(os.path.basename(dxil))[0]
    bs = V.base(base_item)
    if not fetch:
        import copy
        bs = copy.copy(bs)
        bs.fetch, bs.fetch_tokens, bs.abi_in = [], [], []
    os.makedirs(outdir, exist_ok=True)
    spv = os.path.join(outdir, name + '.spv')
    if dxil.endswith('.vert'):                       # GLSL source (tests): same back end, no DXIL front end
        r = subprocess.run([C.GLSLANG, '-V', '--target-env', 'vulkan1.1', '-S', 'vert', dxil, '-o', spv], capture_output=True, text=True)
        if r.returncode != 0:
            raise V.Refused('glslang: ' + ((r.stdout + r.stderr).strip().splitlines() or ['failed'])[-1][:300])
    else:
        dxil_to_spv(dxil, spv)
    vin = vin or {}
    vout = vout or {}
    b = C.agx3c_bin()
    cmd = [b, 'vertex', spv, '--name', name, '--out', outdir]
    inv_in = {v: k for k, v in vin.items()}           # --vin NIRLOC=BASEATTR: the NIR input location that reads base attribute BASEATTR
    for loc, comp, reg in bs.abi_in:
        cmd += ['--vin', '%d.%d=%d' % (inv_in.get(loc, 100 + loc), comp, reg)]
    for loc, comp, reg, _i, _m in bs.abi_out:
        nl = loc
        if loc >= 1:
            inv = {v: k for k, v in vout.items()}     # --vout NIRSLOT=BASEVARYING
            nl = inv.get(loc - 1, 100 + loc - 1) + 1  # base varying L -> back-end location 1 + NIR varying slot (VARYING_SLOT_VARn)
        cmd += ['--vout', '%d.%d=%d' % (nl, comp, reg)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise V.Refused(re.sub(r'^[^:]*: error: ', '', (r.stderr.strip().splitlines() or [r.stdout.strip()])[-1]))
    body_text = open(os.path.join(outdir, name + '.vs.agx3s')).read()
    info = json.load(open(os.path.join(outdir, name + '.vs.info.json')))
    lines = [l.rstrip() for l in body_text.splitlines() if l.split(';')[0].strip()]
    lines, legal = C.legalize(lines) if lines else ([], [])
    body = [V.parse_text(l) for l in lines]
    nshort = V.short_copies(body)
    waits = V.add_fetch_waits(body, bs)
    main, rows = V.compose(bs, body)
    record, grows = V.vertex_record(bs, main)
    findings = V.validate(bs, body, rows, main, record)
    res = {'name': name, 'base_capture': bs.item, 'ninstr': len(rows), 'body_instructions': len(body), 'program_bytes': len(main), 'record_bytes': len(record),
           'record_grows': grows, 'validator_findings': findings, 'moves_as_op606': nshort, 'legalized': legal, 'inputs_read': info.get('inputs'), 'nbuf': info.get('nbuf')}
    with open(os.path.join(outdir, name + '.vs.s'), 'w') as f:
        f.write('; agx3c dxil_vs %s  base capture %s  fetch=%s\n' % (name, bs.item, fetch))
        for r_ in rows:
            tag = {'template': '  ; template', 'blackbox': '', 'capture-verbatim': '  ; CAPTURE-VERBATIM %s' % r_['origin']}[r_['source']]
            f.write(r_['text'] + tag + '\n')
    open(os.path.join(outdir, name + '.vs.main.bin'), 'wb').write(main)
    open(os.path.join(outdir, name + '.vs.rec.bin'), 'wb').write(record)
    json.dump(res, open(os.path.join(outdir, name + '.vs.json'), 'w'), indent=1, sort_keys=True)
    return res


def main_():
    ap = argparse.ArgumentParser()
    ap.add_argument('dxil')
    ap.add_argument('-o', '--out', required=True)
    ap.add_argument('--name')
    ap.add_argument('--base', default='code/c090d9489102e05c')
    ap.add_argument('--vout', action='append', default=[])
    ap.add_argument('--vin', action='append', default=[])
    ap.add_argument('--fetch', action='store_true')
    a = ap.parse_args()
    vout = {int(x.split('=')[0]): int(x.split('=')[1]) for x in a.vout}
    vin = {int(x.split('=')[0]): int(x.split('=')[1]) for x in a.vin}
    res = run(a.dxil, a.out, a.name, a.base, vin, vout, a.fetch)
    print(json.dumps(res, indent=1, sort_keys=True))
    return 1 if res['validator_findings'] else 0


if __name__ == '__main__':
    sys.exit(main_())
