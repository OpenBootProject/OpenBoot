# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Driver of the fragment stage: GLSL source -> listing -> bytes -> code record + json.

    python3 -m tools.agx3c.frag fragment SRC.glsl --rt-format rgba8_unorm -o DIR [--name X] [--consts ldimm|uniform] [--no-snap]

writes   DIR/X.fs.s            the final listing (what the black box assembled); DIR/X.fs.generic.s = the back end's own output before capture-schedule adoption
         DIR/X.fs.rec.bin      the complete code record (u16 size, preamble block at +0x40, main program at +0x80, padded to 0x40), main bytes from the BLACK BOX
         DIR/X.fs.json         interface for the generator (docs/FRAGMENT.md section 5)
         DIR/X.fs.own.rec.bin  the twin record with long forms from OUR encoder, only when the own encoder can emit at least one (asm/twin.py rules); not written otherwise
Refusals (vertex stage, texture, depth output, discard, unknown format ...) exit 1 with `error: unsupported: ...` and write nothing.
"""
import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile

from tools.agx3c.asm import blackbox as BB
from tools.agx3c.frag import captures as CAP
from tools.agx3c.frag import record as REC
from tools.agx3c.frag import snap as SNAP
from tools.agx3c.frag import tier as TIER
from tools.agx3c.frag import validate as VAL

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.environ.get('OUT', './scratch/agx3c-build/agx3c')
SCRATCH = os.environ.get('AGX3C_FRAG_SCRATCH', './scratch/agx3c-scratch-frag/tmp')
GLSLANG = os.environ.get('GLSLANG', 'glslangValidator')

E21_1 = 'E21.1 (the black box loses the destination token of uniform-register writes)'


class Refused(Exception):
    pass


def agx3c_bin():
    return os.environ.get('AGX3C_BIN') or os.path.join(OUT, 'agx3c')


def listing_lines(text):
    return [ln.rstrip() for ln in text.splitlines() if ln.split(';')[0].strip()]


def sha(x):
    return hashlib.sha256(x if isinstance(x, bytes) else x.encode()).hexdigest()


def glsl_to_spv(src, spv):
    name = os.path.basename(src)
    text = open(src).read()
    if src.endswith('.vert') or re.search(r'\bgl_Position\b|\bgl_VertexIndex\b|\bgl_InstanceIndex\b|\bgl_VertexID\b', text):
        raise Refused('unsupported: vertex shaders: every vertex shader writes its outputs with `copy` / `ldimm` / `isel` into uniform registers, whose destination token the black box loses %s' % E21_1)
    if re.search(r'^\s*#\s*version', text, re.M) is None:
        raise Refused('%s: no #version line (GLSL 4.50 fragment source expected)' % name)
    r = subprocess.run([GLSLANG, '-V', '--target-env', 'vulkan1.1', '-S', 'frag', src, '-o', spv], capture_output=True, text=True)
    if r.returncode != 0:
        raise Refused('glslang: ' + ((r.stdout + r.stderr).strip().splitlines() or ['failed'])[-1][:300])


def run_backend(spv, name, rt_format, consts, workdir):
    b = agx3c_bin()
    if not os.path.exists(b):
        raise Refused('the agx3c binary %s is missing: make -C tools/agx3c be (OUT=...) or set AGX3C_BIN' % b)
    cmd = [b, 'fragment', spv, '--rt-format', rt_format, '--name', name, '--out', workdir, '--frag-consts', consts]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        msg = (r.stderr.strip().splitlines() or [r.stdout.strip()])[-1]
        raise Refused(re.sub(r'^[^:]*: error: ', '', msg))
    return open(os.path.join(workdir, name + '.fs.agx3s')).read(), json.load(open(os.path.join(workdir, name + '.fs.info.json')))


def precedent_rows(main_bytes):
    """per instruction of the final bytes: render tier, else compute tiers"""
    from tools.agx3c.asm import precedent as P
    rows = []
    for k, x in enumerate(P.dis_instructions(main_bytes)):
        text = 'op%d %s' % (x.op, ', '.join(x.toks))
        v = TIER.classify(x.op, x.toks, x.length)
        if v is not None and v.verdict in (TIER.V_OWN, TIER.V_HW, TIER.V_CAP):
            rows.append({'index': k, 'text': text, 'length': x.length, 'tier': v.verdict, 'capture': v.capture, 'detail': v.detail})
            continue
        c = P.classify(P.Ins(x.op, x.toks, x.length), replay=True)
        if c.verdict == 'exact precedent':
            rows.append({'index': k, 'text': text, 'length': x.length, 'tier': 'compute: exact precedent', 'capture': c.kernel, 'detail': c.detail})
        elif c.verdict == P.VERDICT_REPLAY:
            rows.append({'index': k, 'text': text, 'length': x.length, 'tier': 'compute: replay precedent', 'capture': c.kernel, 'detail': c.detail})
        else:
            rows.append({'index': k, 'text': text, 'length': x.length, 'tier': 'NO PRECEDENT (' + (v.verdict if v else c.verdict) + ')', 'capture': '',
                         'detail': (v.detail if v else c.detail)[:200]})
    return rows


def _try_asm(line):
    try:
        return BB.tool_asm(line + '\n')
    except BB.BlackBoxError:
        return None


def legalize(lines):
    """The black box encodes a form only for the flags / modifier words it knows (E22.1: `op3664 R0, #0x20, R0, #0x10, #0x0` is refused: `0xdead0000 ?`, the captured forms have #0x0 and #0x20 there).
    Modifier words are hints (#0x10 = last use, #0x20 = used soon, #0x0 = none; dropping a hint never changes what the program computes): a line the tool refuses gets the nearest word it
    accepts, tried in the order original, #0x0, #0x20, #0x10 per source modifier and, for the destination flags word, with and without 0x20. -> (lines, [what changed])"""
    from tools.agx3c.frag import roles as R
    import itertools
    out, changes = [], []
    for k, ln in enumerate(lines):
        if ln.split(';')[0].strip().endswith(':') or '@' in ln or _try_asm(ln) is not None:
            out.append(ln)
            continue
        m = re.match(r'^op(\d+)\s*(.*)$', ln)
        op, toks = int(m.group(1)), [t.strip() for t in m.group(2).split(',')]
        pat = R.pattern(op, len(toks))
        if pat is None:
            raise Refused('the black box refuses instruction %d (%s) and its operand shape is unknown here' % (k, ln))
        modpos = [p for p in range(1, len(pat)) if pat[p - 1] == 's' and pat[p] == '#' and re.match(r'^R', toks[p - 1])]
        flagpos = [p for p in range(1, len(pat)) if pat[p - 1] in 'dS' and pat[p] == '#']
        ok = None
        space = [[toks[p]] + [t for t in ('#0x0', '#0x20', '#0x10') if t != toks[p]] for p in modpos]
        fl = [[toks[p]] + ([('#%#x' % (int(toks[p][1:], 0) ^ 0x20))] if pat[p - 1] == 'd' else []) for p in flagpos]
        for combo in sorted(itertools.product(*(space + fl)), key=lambda c: sum(1 for a, b in zip(c, [toks[p] for p in modpos + flagpos]) if a != b)):
            cand = list(toks)
            for p, v in zip(modpos + flagpos, combo):
                cand[p] = v
            line = 'op%d %s' % (op, ', '.join(cand))
            if _try_asm(line) is not None:
                ok = line
                break
        if ok is None:
            raise Refused('the black box refuses instruction %d (%s) with every hint word tried (E22.1)' % (k, ln))
        changes.append({'index': k, 'was': ln, 'now': ok})
        out.append(ok)
    return out, changes


def own_twin(main_bytes):
    """-> (twin main bytes, info) when the own encoder can emit at least one long form under the twin rules (asm/twin.py), else (None, why)"""
    try:
        from tools.agx3c.asm import twin as TW
        from tools.agx3c.asm import precedent as P
        ins = P.dis_instructions(main_bytes)
        if any(x.op in (602, 603, 597, 598, 599, 478, 482) for x in ins):
            return None, 'no twin for a program with control flow (the jump displacements would have to be laid out again for the own encodings)'
        items = [TW.Item(i, x.op, tuple(x.toks), main_bytes[x.offset:x.offset + x.length].hex(), False) for i, x in enumerate(ins)]
        ch = TW.choose_all([{'items': items}])
        longs = sum(1 for it in items if ch[(it.op, it.toks, it.bb_hex)].kind == 'own-long')
        if not longs:
            same = sum(1 for it in items if ch[(it.op, it.toks, it.bb_hex)].kind == 'own-same')
            return None, 'the own encoder emits no long form (%d of %d instructions encodable at the black box length, %d refused)' % (same, len(items), len(items) - same)
        data = b''.join(ch[(it.op, it.toks, it.bb_hex)].data for it in items)
        return data, 'own-long forms: %d' % longs
    except Exception as e:             # noqa: BLE001  the twin is optional
        return None, 'twin not built: %s' % e


def compile_fragment(src, rt_format, outdir, name=None, consts='ldimm', do_snap=True, write=True):
    """-> dict (the json written as X.fs.json, plus 'files'); raises Refused"""
    src = os.path.abspath(src)
    name = name or os.path.splitext(os.path.basename(src))[0]
    _text = open(src).read()
    if re.search(r'\btexture\s*\(', _text) or re.search(r'\bdiscard\b', _text):       # s2a: the template paths (frag/tmpl.py)
        from tools.agx3c.frag import tmpl
        if rt_format != 'rgba8_unorm':
            raise Refused('unsupported: render target format %s (texture / discard templates exist for the captured rgba8_unorm programs)' % rt_format)
        return (tmpl.compile_texture if re.search(r'\btexture\s*\(', _text) else tmpl.compile_discard)(src, outdir, name, write)
    os.makedirs(SCRATCH, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=SCRATCH) as work:
        spv = os.path.join(work, name + '.spv')
        glsl_to_spv(src, spv)
        generic_text, info = run_backend(spv, name, rt_format, consts, work)
    glines = listing_lines(generic_text)
    caps = CAP.snapshot()['programs']
    snapped = SNAP.snap(glines, caps) if do_snap else None
    final = snapped.listing if snapped else glines
    legal = []
    if not snapped:
        final, legal = legalize(final)
    gen_lines, _gl = legalize(glines) if snapped else (final, [])
    gen_asm = BB.assemble_ex('\n'.join(gen_lines) + '\n')
    asm = BB.assemble_ex('\n'.join(final) + '\n')
    if BB.roundtrip('\n'.join(final) + '\n'):
        raise Refused('black box round trip of the final listing differs (dis(asm(L)) != L)')
    main = asm.data
    rows = precedent_rows(main)
    final_text = '\n'.join(final) + '\n'
    fnd = VAL.check(final_text, main, nrt=info['outputs']) + VAL.existing_checks(final_text, agx3c_bin())
    if fnd:
        raise Refused('validator: ' + '; '.join(str(f) for f in fnd[:4]))
    rec = REC.code_record(main)
    pre = REC.preamble_template()
    tw_main, tw_note = own_twin(main)
    if tw_main is not None:                  # proof 3: the twin's bytes, read back by the black box dis, compute what the source says (the interpreter on the dis text)
        from tools.agx3c.frag import check as CHECK
        chk = CHECK.check(open(src).read(), listing_lines(BB.disassemble(tw_main)), info, nsamples=64)
        if chk['count'] or BB.tool_dis(tw_main)[-1].op != 706:
            tw_main, tw_note = None, 'twin discarded: its bytes do not compute the source (%s)' % (chk['mismatches'][:1],)
        else:
            tw_note += '; twin checked by the interpreter on %d pixels (dis text of the twin bytes), equal to the source' % chk['pixels']
    tiers = {}
    for r in rows:
        tiers[r['tier']] = tiers.get(r['tier'], 0) + 1
    unproven = []
    if any(o in (602, 603, 597, 598, 599, 478, 482) for o in (int(m.group(1)) for m in (re.match(r'op(\d+)', l) for l in final) if m)):
        unproven.append('control flow in a fragment program: no captured fragment program branches or loops (E21.6); compute-proven forms only')
    for r in rows:
        if r['tier'].startswith('NO PRECEDENT'):
            unproven.append('instruction %d %s: %s' % (r['index'], r['text'], r['tier']))
    if any(l.startswith('op12715') for l in final) and consts == 'ldimm':
        unproven.append('constants outside the five packflt codes are loaded with ldimm (compute precedent only) and packed from registers (E21.2)')
    header = ['; agx3c fragment %s  source %s (sha256 %s)  render target %s' % (name, os.path.basename(src), sha(open(src).read())[:16], rt_format),
              '; schedule: %s' % ('ADOPTED from capture %s (%s): same instructions and data flow as the back end\'s own listing, the capture\'s order / registers / hint words'
                                   % (snapped.capture, ','.join(snapped.scenes[:3])) if snapped else 'the back end\'s own (no captured program with the same data-flow graph)'),
              '; bytes: black box assembler; record: %s' % ('+0x80 main program, no nop before end (render program)')]
    for r in rows:
        r.setdefault('byte_source', 'blackbox')
    nsel = [int(m.group(1), 0) for m in (re.search(r'^op10605 [^,]+, #0x0, #(0x[0-9a-f]+),', l) for l in final) if m]
    meta = {
        'byte_sources': {'blackbox_instructions': len(rows), 'capture_verbatim_instructions': 0, 'template_record_bytes': len(rec) - len(main),
                         'note': 'main program: every instruction assembled by the black box; record header / preamble block / padding: template from capture + record writer'},
        'targets': [{'target': k, 'format': rt_format, 'lstcol_selector': 4 * k} for k in range(info['outputs'])],
        'textures': [], 'samplers': [], 'float_compare_codes': sorted(set(nsel)) if nsel else [],
        'name': name, 'stage': 'fragment', 'rt_format': rt_format, 'source': src, 'source_sha256': sha(open(src).read()), 'consts': consts,
        'record_size': len(rec), 'record_sha256': sha(rec), 'main_size': len(main), 'main_sha256': sha(main), 'end_offset': len(main) - 4,
        'ninstr': len(final), 'registers': info['num_gprs'], 'uvst': 0, 'outputs': info['outputs'],
        'varyings': info['varyings'], 'uniforms': info['uniforms'], 'pack_codes': info['pack_codes'],
        'schedule': {'adopted_from_capture': snapped.capture if snapped else None, 'scenes': snapped.scenes if snapped else [], 'substituted_data_operands': snapped.substituted if snapped else 0,
                     'generic_main_sha256': sha(gen_asm.data), 'generic_equals_final': gen_asm.data == main},
        'precedent': {'instructions': len(rows), 'tiers': tiers, 'per_instruction': rows},
        'unproven': unproven,
        'bytes': REC.ranges(len(main), len(pre), len(rec)),
        'legalized_hint_words': legal,
        'own_encoder': tw_note,
    }
    files = {}
    if write:
        os.makedirs(outdir, exist_ok=True)
        base = os.path.join(outdir, name)
        open(base + '.fs.s', 'w').write('\n'.join(header) + '\n' + final_text)
        open(base + '.fs.generic.s', 'w').write(generic_text)
        open(base + '.fs.rec.bin', 'wb').write(rec)
        files = {'listing': base + '.fs.s', 'record': base + '.fs.rec.bin', 'json': base + '.fs.json'}
        if tw_main is not None:
            twrec = REC.code_record(tw_main)
            open(base + '.fs.own.rec.bin', 'wb').write(twrec)
            files['own_record'] = base + '.fs.own.rec.bin'
            meta['own_record_sha256'] = sha(twrec)
        json.dump(meta, open(base + '.fs.json', 'w'), indent=1, sort_keys=True)
    meta['files'] = files
    return meta


def main(argv=None):
    ap = argparse.ArgumentParser(prog='agx3c fragment', description=__doc__.split('\n')[0])
    ap.add_argument('cmd', choices=['fragment', 'vertex'])
    ap.add_argument('src')
    ap.add_argument('--rt-format', default='rgba8_unorm')
    ap.add_argument('--base', help='vertex: the captured vs_main whose fetch template and output block are used (default: chosen from the varyings written)')
    ap.add_argument('-o', '--out', required=True)
    ap.add_argument('--name')
    ap.add_argument('--consts', choices=['ldimm', 'uniform'], default='ldimm')
    ap.add_argument('--no-snap', action='store_true')
    a = ap.parse_args(argv)
    try:
        if a.cmd == 'vertex':
            from tools.agx3c.frag import vertex as V
            return V.main([a.src, '-o', a.out] + (['--name', a.name] if a.name else []) + (['--base', a.base] if a.base else []))
        m = compile_fragment(a.src, a.rt_format, a.out, a.name, a.consts, not a.no_snap)
    except Refused as e:
        print('%s: error: %s' % (a.name or os.path.basename(a.src), e), file=sys.stderr)
        return 1
    print('%s: ok, record %#x bytes (main %d), %d instructions, schedule %s, precedent %s' % (m['name'], m['record_size'], m['main_size'], m['ninstr'],
          m['schedule']['adopted_from_capture'] or 'generic', m['precedent']['tiers']))
    return 0
