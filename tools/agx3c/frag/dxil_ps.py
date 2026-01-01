# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""gaps item 3 / 4: a pixel shader that comes from DXIL (dxilfe --spv) through the back end to bytes, on the captured texture template (code/a5be49b55f4dc6b1, docs/FRAGMENT.md 10.5).

    AGX3C_BIN=.../agx3c python3 -m tools.agx3c.frag.dxil_ps SHADER.cso -o DIR [--name X] [--rt-format rgba8_unorm]

Program = the template's staging + `smp` (verbatim / template rows of frag/tmpl.py) + the compiler's code: the sample is R0..R3, extra varyings (the colour of ps_textured) are interpolated
after the sample into slots 3.. (the coordinate varying has slots 1, 2), the pack / store epilogue of the render target format. The host check runs the interpreter on the final listing
against a Python model of the DXIL source (texel function of the model: the descriptors' business)."""
import argparse
import json
import os
import re
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..')))
from tools.agx3c.frag import compile as C  # noqa: E402
from tools.agx3c.frag import tmpl as T  # noqa: E402
from tools.agx3c.frag import vertex as V  # noqa: E402

DXILFE = os.environ.get('DXILFE', './scratch/dxil-fe-wt/build/dxilfe')


def compile_ps_texture(dxil, outdir, name=None, rt_format='rgba8_unorm', texfn=None, model=None):
    name = name or os.path.splitext(os.path.basename(dxil))[0]
    os.makedirs(outdir, exist_ok=True)
    spv = os.path.join(outdir, name + '.spv')
    r = subprocess.run([DXILFE, '--spv', spv, dxil], capture_output=True, text=True)
    if r.returncode != 0:
        raise C.Refused('dxilfe: ' + (r.stderr.strip() or r.stdout.strip())[-300:])
    r = subprocess.run([C.agx3c_bin(), 'fragment', spv, '--rt-format', rt_format, '--sample-template', '--name', name, '--out', outdir], capture_output=True, text=True)
    if r.returncode != 0:
        raise C.Refused(re.sub(r'^[^:]*: error: ', '', (r.stderr.strip().splitlines() or [r.stdout.strip()])[-1]))
    gen_text = open(os.path.join(outdir, name + '.fs.agx3s')).read()
    info = json.load(open(os.path.join(outdir, name + '.fs.info.json')))
    lines = [l.rstrip() for l in gen_text.splitlines() if l.split(';')[0].strip()]
    lines, legal = C.legalize(lines)
    body = [T.parse(l) for l in lines]
    waits = V.add_waits(body, [({0, 1, 2, 3}, T.SMP_TOKEN)])
    body_lines = [V.line_of(o, t) for o, t in body]
    f = T._tail_check(body_lines)
    if f:
        raise C.Refused('validator: ' + '; '.join(f[:4]))
    sn, main_cap, ins = T._cap_instrs(T.TEX_ITEM)
    npre = [k for k, x in enumerate(ins) if x is None][0]
    ins = ins[:npre]
    rows = T._template_rows(T.TEX_ITEM, ins)
    smp_bytes = V.assemble_line(T.SMP_TEXT)
    rows.append(T._row(T.SMP_TEXT, 'template', smp_bytes, 'knowledge-DB text of op15677 = the 22 captured bytes of %s' % T.TEX_ITEM, template_off=ins[-1][1] + len(ins[-1][2])))
    rows += [T._row(V.line_of(o, t), 'blackbox', V.assemble_line(V.line_of(o, t)), 'compiler output') for o, t in body]
    main = b''.join(x['bytes'] for x in rows)
    d = V.BB.tool_dis(main)
    for k, (x, r_) in enumerate(zip(d, rows)):
        if x.op is None:
            if r_['text'].split()[0] != 'op15677':
                raise C.Refused('dis: instruction %d does not decode' % k)
        elif T.parse(x.text) != T.parse(r_['text']):
            raise C.Refused('dis: instruction %d decodes to %s, composed as %s' % (k, x.text, r_['text']))
    final_lines = [x['text'] for x in rows]
    res = {'name': name, 'ninstr': len(rows), 'template_instructions': len(rows) - len(body), 'body_instructions': len(body), 'program_bytes': len(main),
           'varyings': info['varyings'], 'wait_bits_added': [{'body_index': k, 'token': t} for k, t in waits], 'legalized': legal}
    with open(os.path.join(outdir, name + '.fs.s'), 'w') as fh:
        fh.write('; agx3c dxil_ps %s  rt %s  template %s\n' % (name, rt_format, T.TEX_ITEM))
        for x in rows:
            fh.write(x['text'] + {'template': '  ; template', 'capture-verbatim': '  ; CAPTURE-VERBATIM ' + x['origin'], 'blackbox': ''}[x['source']] + '\n')
    open(os.path.join(outdir, name + '.fs.main.bin'), 'wb').write(main)
    json.dump(res, open(os.path.join(outdir, name + '.fs.json'), 'w'), indent=1, sort_keys=True)
    res['lines'] = final_lines
    res['info'] = info
    return res


def main_():
    ap = argparse.ArgumentParser()
    ap.add_argument('dxil')
    ap.add_argument('-o', '--out', required=True)
    ap.add_argument('--name')
    ap.add_argument('--rt-format', default='rgba8_unorm')
    a = ap.parse_args()
    res = compile_ps_texture(a.dxil, a.out, a.name, a.rt_format)
    res.pop('lines'), res.pop('info')
    print(json.dumps(res, indent=1, sort_keys=True))


if __name__ == '__main__':
    main_()
