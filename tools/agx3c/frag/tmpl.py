# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Fragment programs whose head is a captured template block (s2a, S2-4 / S2-5; docs/FRAGMENT.md section "texture and discard").

    python3 -m tools.agx3c.frag fragment SRC.frag ...      (a source with `texture(...)` or `discard` takes these paths automatically)

A texture program = [captured staging + sample block of fs_tex (code/a5be49b55f4dc6b1)] + [compiler code: R0..R3 = the sample -> colour -> packs -> epilogue]
A discard program = [captured coverage block of fs_discard (code/5a951114944f4f8a)]     + [compiler code: the colour of the source -> packs -> epilogue]

Every instruction of the template block is recorded with its byte source (json `byte_sources`, listing marks): `capture-verbatim` = bytes copied from the capture (the instructions that write a
stage staging / uniform register with a token: op3280 into U0 / U1, op612 into U0: E21.1, D2), `template` = TEXT of the capture, bytes from the black box (the smp is assembled from its knowledge-DB
text because `dis` cannot decode it inside the program, E21.5; the bytes equal the capture's), `blackbox` = compiler output. D3 (a token-field rule) is not used. Own coordinates: refused (E23.1);
discard conditions other than a bit test of (x ^ y): refused (E23.6).
"""
import json
import os
import re
import tempfile

from tools.agx3c.asm import blackbox as BB
from tools.agx3c.frag import captures as CAP
from tools.agx3c.frag import compile as C
from tools.agx3c.frag import record as REC
from tools.agx3c.frag import roles as R
from tools.agx3c.frag import snap as SNAP
from tools.agx3c.frag import tier as TIER
from tools.agx3c.frag import validate as VAL
from tools.agx3c.frag import vertex as V

TEX_ITEM = 'code/a5be49b55f4dc6b1'
DISCARD_ITEM = 'code/5a951114944f4f8a'
# the sample instruction of fs_tex: the knowledge DB's operand text (gpudb insn --opcode 15677 --scene r_tex_nearest); `dis` prints `<undecodable>` for it inside the program (E21.5), `asm` of this text gives the 22 captured bytes
SMP_TEXT = 'op15677 R0_R1_R2_R3, #0x201100040, #0x21e804, #0x0, #0x0, U0/8, #0x0, #0x0, U2/8, #0x0, #0x0, U0/8, #0x100010'
SMP_TOKEN = 1
E23_1 = 'E23.1 (the black box loses the destination token of uniform-register writes: texture coordinates other than the captured staging)'
E23_6 = 'E23.6 (the cmsk coverage word is known only for the captured bit test)'
# stage-staging writes with a token in the flags word: kept as captured bytes
VERBATIM_IDS = {3280, 612}
VERBATIM_REASON = ('destination is a stage staging register (U): the black box drops the token field of the flags word (E21.1, bits 20..23); copied identically from the capture '
                   'with its id, operands and token')


def _cap_instrs(item, upto=None):
    sn = CAP.snapshot()['programs'][item]
    main = bytes.fromhex(sn['main'])
    offs = sn['offsets'] + [len(main)]
    out = []
    for k, line in enumerate(sn['listing']):
        text = line.split(';')[0].strip()
        if text.startswith('<undecodable'):
            out.append(None)
            continue
        out.append((text, offs[k], main[offs[k]:offs[k + 1]]))
        if upto is not None and k + 1 == upto:
            break
    return sn, main, out


def parse(text):
    return V.parse_text(text)


def _row(text, source, raw, origin, **kw):
    r = {'text': text, 'source': source, 'bytes': raw, 'origin': origin}
    r.update(kw)
    return r


def _template_rows(item, ins, patch=None):
    """capture instructions -> rows; `patch` = {index: new text} for the discard bit test"""
    rows = []
    for k, x in enumerate(ins):
        text, off, raw = x
        op, _toks = parse(text)
        if patch and k in patch:
            text2 = patch[k]
            rows.append(_row(text2, 'template-patched', V.assemble_line(text2), 'captured text of %s +%#x with the immediate of the bit test changed, black-box bytes' % (item, off), template_off=off))
        elif op in VERBATIM_IDS:
            rows.append(_row(text, 'capture-verbatim', raw, '%s +%#x' % (item, off), capture_off=off, capture_len=len(raw)))
        else:
            rows.append(_row(text, 'template', V.assemble_line(text), 'text of %s +%#x (black-box bytes)' % (item, off), template_off=off))
    return rows


def _backend(src, name, extra):
    os.makedirs(C.SCRATCH, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=C.SCRATCH) as work:
        spv = os.path.join(work, name + '.spv')
        C.glsl_to_spv(src, spv)
        b = C.agx3c_bin()
        if not os.path.exists(b):
            raise C.Refused('the agx3c binary %s is missing: make -C tools/agx3c be (OUT=...) or set AGX3C_BIN' % b)
        import subprocess
        cmd = [b, 'fragment', spv, '--rt-format', 'rgba8_unorm', '--name', name, '--out', work] + list(extra)
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            msg = (r.stderr.strip().splitlines() or [r.stdout.strip()])[-1]
            raise C.Refused(re.sub(r'^[^:]*: error: ', '', msg))
        return open(os.path.join(work, name + '.fs.agx3s')).read(), json.load(open(os.path.join(work, name + '.fs.info.json')))


def _tail_check(body_lines, nrt=1):
    """the compiler's part after a template: pack(s), pixwait #2 #0xc, lstcol, pixrel #0x20c, end (the template holds the pixwait #1 #0x200); the render rules of frag/validate.py that apply to it"""
    F = []
    prog = VAL._lines('\n'.join(body_lines))
    ops = [p[0] for p in prog]
    if ops.count(706) != 1 or ops[-1] != 706:
        F.append('end: the program must end with exactly one end')
    want = [(14764, ['#0x0', '#0x2', '#0xc']), (13971, None), (14763, ['#0x0', '#0x20c']), (706, ['#0x0'])]
    tail = prog[-4:]
    if len(prog) < 4 or any(o != wo or (wa is not None and a != wa) for (o, a), (wo, wa) in zip(tail, want)):
        F.append('epilogue: the last four instructions must be pixwait #2 #0xc, lstcol, pixrel #0x20c, end (the template carries pixwait #1 #0x200)')
    for o in (14764, 13971, 14763):
        if any(p[0] == o for p in prog[:-4]):
            F.append('epilogue: op%d outside the epilogue' % o)
    for i, (o, a) in enumerate(prog):
        if o in VAL.E21_1_IDS:
            F.append('noU: op%d at body instruction %d writes a uniform register / is a stage-output form (E21.1)' % (o, i))
        if o in VAL.STACK_IDS:
            F.append('nostack: op%d' % o)
        if o == 13971 and (len(a) != 8 or int(a[2][1:], 0) != 0xf0):
            F.append('outputs: lstcol mask')
    return F


def _precedent(rows):
    out = []
    for k, r in enumerate(rows):
        op, toks = parse(r['text'])
        n = len(r['bytes'])
        v = TIER.classify(op, list(toks), n)
        if r['source'] == 'template' and op == 15677:
            tier, cap, detail = 'render capture (hardware replay)', TEX_ITEM, 'the captured instruction of fs_tex (scene r_tex_nearest = hardware replay g12_texnear); `dis` cannot decode it inside the program (E21.5), its knowledge-DB text assembles to the 22 captured bytes'
        elif v is not None and v.verdict in (TIER.V_OWN, TIER.V_HW, TIER.V_CAP):
            tier, cap, detail = v.verdict, v.capture, v.detail
        else:
            c = C.precedent_rows(r['bytes'])[0] if r['bytes'] else None
            if c:
                tier, cap, detail = c['tier'], c['capture'], c['detail']
            else:
                tier, cap, detail = 'NO PRECEDENT', '', ''
        if r['source'] == 'capture-verbatim':
            tier = 'capture-verbatim (' + tier + ')'
        out.append({'index': k, 'text': r['text'], 'length': n, 'tier': tier, 'capture': cap, 'detail': detail, 'byte_source': r['source']})
    return out


def _finish(name, kind, src, rows, body_lines, info, pre, base_item, chk, extra_meta, unproven, outdir, write, texinfo=None):
    main = b''.join(r['bytes'] for r in rows)
    rec = REC.code_record(main, pre)
    # decode back: the bytes are the composed instructions
    d = BB.tool_dis(main)
    for k, (x, r) in enumerate(zip(d, rows)):
        if x.op is None:
            if r['text'].split()[0] != 'op15677':
                raise C.Refused('dis: instruction %d does not decode' % k)
        elif parse(x.text) != parse(r['text']):
            raise C.Refused('dis: instruction %d decodes to %s, composed as %s' % (k, x.text, r['text']))
    if main[-4:] != b'\x0e\x00\x00\x00':
        raise C.Refused('end: the program does not end with end')
    wm = V.check_fetch_waits([parse(r['text']) for r in rows])
    if wm:
        raise C.Refused('waits: ' + '; '.join(wm[:3]))
    for r in rows:
        if r['source'] == 'capture-verbatim':
            cs = CAP.snapshot()['programs'][base_item]
            if r['bytes'] != bytes.fromhex(cs['main'])[r['capture_off']:r['capture_off'] + r['capture_len']]:
                raise C.Refused('verbatim: %s differs from the capture' % r['origin'])
    prow = _precedent(rows)
    tiers, nsrc = {}, {}
    for r in prow:
        tiers[r['tier']] = tiers.get(r['tier'], 0) + 1
    for r in rows:
        nsrc[r['source']] = nsrc.get(r['source'], 0) + 1
    for r in prow:
        if r['tier'].startswith('NO PRECEDENT'):
            unproven.append('instruction %d %s: %s' % (r['index'], r['text'], r['tier']))
    pos, byte_rows = 0, []
    for r in rows:
        byte_rows.append({'from': 0x80 + pos, 'to': 0x80 + pos + len(r['bytes']), 'what': r['text'], 'source': r['source'], 'origin': r['origin']})
        pos += len(r['bytes'])
    verb = []
    pos = 0
    for r in rows:
        if r['source'] == 'capture-verbatim':
            verb.append({'capture_item': base_item, 'scenes': CAP.snapshot()['programs'][base_item]['scenes'][:6], 'record_offset': 0x80 + r['capture_off'], 'main_offset': r['capture_off'],
                         'length': r['capture_len'], 'text': r['text'], 'bytes': r['bytes'].hex(), 'program_offset': 0x80 + pos, 'reason': VERBATIM_REASON})
        pos += len(r['bytes'])
    cap = CAP.snapshot()['programs'][base_item]
    capmain = bytes.fromhex(cap['main'])
    meta = {
        'name': name, 'stage': 'fragment', 'kind': kind, 'rt_format': 'rgba8_unorm', 'source': src, 'source_sha256': C.sha(open(src).read()), 'base_capture': base_item, 'base_scenes': cap['scenes'],
        'record_size': len(rec), 'record_sha256': C.sha(rec), 'main_size': len(main), 'main_sha256': C.sha(main), 'end_offset': len(main) - 4, 'ninstr': len(rows),
        'registers': max([int(m.group(1)) for r in rows for m in re.finditer(r'\bR(\d+)', r['text'])] + [0]) + 1, 'uvst': 0, 'outputs': info['outputs'],
        'targets': [{'target': 0, 'format': 'rgba8_unorm', 'lstcol_selector': 0}], 'uniforms': [], 'pack_codes': info['pack_codes'],
        'byte_sources': {'blackbox_instructions': nsrc.get('blackbox', 0), 'template_instructions': nsrc.get('template', 0) + nsrc.get('template-patched', 0),
                         'capture_verbatim_instructions': nsrc.get('capture-verbatim', 0), 'template_patched_instructions': nsrc.get('template-patched', 0),
                         'bytes': {k: sum(len(r['bytes']) for r in rows if r['source'] == k) for k in ('blackbox', 'template', 'template-patched', 'capture-verbatim')},
                         'template_record_bytes': len(rec) - len(main),
                         'note': 'template = text copied from the base capture, bytes from the black box; blackbox = compiler output; capture-verbatim = bytes copied from the capture'},
        'verbatim': verb, 'bytes': byte_rows,
        'byte_exact_vs_capture': {'capture': base_item, 'program_equal': main == capmain, 'record_equal': rec == CAP.payload(base_item) if CAP.available() else (rec == REC.code_record(capmain, pre))},
        'precedent': {'instructions': len(prow), 'tiers': tiers, 'per_instruction': prow}, 'host_check': chk, 'unproven': unproven, 'schedule': {'adopted_from_capture': None},
        'textures': [], 'samplers': [],
    }
    meta.update(extra_meta)
    files = {}
    if write:
        os.makedirs(outdir, exist_ok=True)
        base_path = os.path.join(outdir, name)
        header = ['; agx3c fragment %s (%s)  source %s (sha256 %s)  base capture %s' % (name, kind, os.path.basename(src), meta['source_sha256'][:16], base_item),
                  '; template = text of the base capture (black-box bytes); capture-verbatim = bytes copied from the capture (E21.1); blackbox = compiler output']
        lst = []
        for r in rows:
            tag = {'template': '  ; template', 'template-patched': '  ; TEMPLATE, immediate changed (%s)' % r['origin'], 'blackbox': '',
                   'capture-verbatim': '  ; CAPTURE-VERBATIM %s' % r['origin']}[r['source']]
            lst.append(r['text'] + tag)
        open(base_path + '.fs.s', 'w').write('\n'.join(header) + '\n' + '\n'.join(lst) + '\n')
        open(base_path + '.fs.rec.bin', 'wb').write(rec)
        files = {'listing': base_path + '.fs.s', 'record': base_path + '.fs.rec.bin', 'json': base_path + '.fs.json'}
        json.dump(meta, open(base_path + '.fs.json', 'w'), indent=1, sort_keys=True)
    meta['files'] = files
    return meta


# ---------------------------------------------------------------- texture
def default_texfn(u, v):
    """the texel function of the host check (any function would do: the model is `R0..R3 = texfn(U0, U1)`)"""
    import math

    def fr(x):
        return x - math.floor(x)
    return (fr(u * 3.0 + 0.125), fr(v * 5.0 + 0.25), fr((u + v) * 0.5), 0.75 + 0.25 * fr(u * 7.0))


def compile_texture(src, outdir, name=None, write=True):
    src = os.path.abspath(src)
    name = name or os.path.splitext(os.path.basename(src))[0]
    text = open(src).read()
    gen_text, info = _backend(src, name, ['--sample-template'])
    if info.get('varyings'):      # the back end takes further varyings after the sample now (gaps item 3, frag/dxil_ps.py); the GLSL product path keeps its refusal: its host check models the coordinate slots only
        raise C.Refused('unsupported: a varying besides the texture coordinate in a GLSL texture program (the DXIL path frag/dxil_ps.py takes them, slots 3..): %s' % E23_1)
    lines = [l.rstrip() for l in gen_text.splitlines() if l.split(';')[0].strip()]
    lines, legal = C.legalize(lines)
    body = [parse(l) for l in lines]
    waits = V.add_waits(body, [({0, 1, 2, 3}, SMP_TOKEN)])
    body_lines = [V.line_of(o, t) for o, t in body]
    f = _tail_check(body_lines)
    if f:
        raise C.Refused('validator: ' + '; '.join(f[:4]))
    sn, main_cap, ins = _cap_instrs(TEX_ITEM)
    npre = [k for k, x in enumerate(ins) if x is None][0]          # the smp (undecodable for dis)
    ins = ins[:npre]
    pre_rows = _template_rows(TEX_ITEM, ins)
    smp_bytes = V.assemble_line(SMP_TEXT)
    if smp_bytes != main_cap[ins[-1][1] + len(ins[-1][2]):][:22]:
        raise C.Refused('the knowledge-DB text of the sample does not assemble to the captured bytes')
    pre_rows.append(_row(SMP_TEXT, 'template', smp_bytes, 'knowledge-DB text of op15677 (gpudb insn --opcode 15677 --scene r_tex_nearest) = the 22 captured bytes of %s +%#x; dis cannot decode it in place (E21.5)' % (TEX_ITEM, ins[-1][1] + len(ins[-1][2])),
                         template_off=ins[-1][1] + len(ins[-1][2])))
    rows = pre_rows + [_row(V.line_of(o, t), 'blackbox', V.assemble_line(V.line_of(o, t)), 'compiler output') for o, t in body]
    m = re.search(r'layout\s*\(\s*location\s*=\s*(\d+)\s*\)\s*in\s+vec2', text)
    loc = int(m.group(1)) if m else 0
    varyings = [{'slot': 1, 'location': loc, 'component': 0}, {'slot': 2, 'location': loc, 'component': 1}]
    final_lines = [r['text'] for r in rows]
    from tools.agx3c.frag import check as CH
    chk = CH.check(text, final_lines, {'varyings': varyings, 'uniforms': []}, texfn=default_texfn)
    if chk['count']:
        raise C.Refused('host check: the interpreter and the GLSL evaluator disagree: %s' % (chk['mismatches'][:2],))
    pre = bytes.fromhex(sn['pre'])
    unproven = ['the sample result is read as R0..R3 by compiler code that has not run on hardware; the template (staging, sample) is the capture\'s',
                'the model of the host check is texfn(U0, U1): the filtering / wrap / format are the descriptor\'s (not modelled)']
    if any(op not in (10246, 10248, 10256, 14764, 13971, 14763, 706) for op, _t in body):
        unproven.append('ALU forms after the sample are render hardware-pass / compute forms (see per-instruction tiers); their combination with the sample is new')
    meta = _finish(name, 'texture', src, rows, body_lines, info, pre, TEX_ITEM, {'values': chk['pixels'], 'mismatches': chk['count']},
                   {'varyings': varyings, 'wait_bits_added': [{'body_index': k, 'token': t} for k, t in waits], 'legalized_hint_words': legal,
                    'textures': [{'binding': 0, 'dimension': '2d', 'sample': 'implicit lod, float', 'coordinates': 'varying location %d (vec2), slots 1 and 2, staged by the template (f32mul into U0 / U1, verbatim)' % loc,
                                  'formats_with_hardware_precedent': {'rgba8_unorm': 'nearest (gen_texnear byte PASS), linear (gen_texlin), repeat (gen_c_b12)', 'bc1': 'mirror + nearest (gen_c_b11 pixel PASS)'},
                                  'note': 'the code is the same for every format: the format and the sampler state live in the texture / sampler descriptors of the scene'}],
                    'samplers': [{'binding': 0, 'combined_with_texture': 0}],
                    'sample_result_registers': [0, 1, 2, 3], 'sample_token': SMP_TOKEN},
                   unproven, outdir, write)
    return meta


# ---------------------------------------------------------------- discard
DISC_RE = re.compile(r'if\(*uint\(gl_FragCoord\.x\)\)*\^\(*uint\(gl_FragCoord\.y\)\)*&(\d+)u\)*!=0u\)*discard;')


def compile_discard(src, outdir, name=None, write=True):
    src = os.path.abspath(src)
    name = name or os.path.splitext(os.path.basename(src))[0]
    text = open(src).read()
    flat = re.sub(r'\s+', '', re.sub(r'//[^\n]*', '', text))
    m = DISC_RE.search(flat)
    if not m or flat.count('discard') != 1:
        raise C.Refused('unsupported: discard with this condition: only `if ((((uint)gl_FragCoord.x ^ (uint)gl_FragCoord.y) & K) != 0u) discard;` (the captured fs_discard with its bit test) has a coverage block; '
                        'arbitrary conditions: %s' % E23_6)
    k = int(m.group(1))
    if k == 0 or k & (k - 1) or k >= 1 << 15:
        raise C.Refused('unsupported: the bit mask %du is not a single bit below 2^15 (the captured block tests one bit of x ^ y): %s' % (k, E23_6))
    bit = k.bit_length() - 1
    # the rest of the source: the colour (the `if ... discard` removed)
    rest = re.sub(r'if\s*\(.*?\)\s*discard\s*;', '', re.sub(r'//[^\n]*', '', text), flags=re.S)
    with tempfile.TemporaryDirectory(dir=C.SCRATCH if os.path.isdir(C.SCRATCH) else None) as work:
        p = os.path.join(work, name + '.frag')
        open(p, 'w').write(rest)
        gen_text, info = _backend(p, name, ['--template-tail'])
    gl = [l.rstrip() for l in gen_text.splitlines() if l.split(';')[0].strip()]
    sn, main_cap, ins = _cap_instrs(DISCARD_ITEM)
    nblock = [i for i, x in enumerate(ins) if x and x[0].startswith('op14763')][0] + 1          # the block ends with its pixrel #0x1
    tail_cap = [x[0] for x in ins[nblock:]]
    snapped = SNAP.snap(gl, {'discard_tail': {'listing': tail_cap, 'scenes': sn['scenes']}})
    lines = snapped.listing if snapped else gl
    if not snapped:
        lines, _legal = C.legalize(lines)
    body = [parse(l) for l in lines]
    body_lines = [V.line_of(o, t) for o, t in body]
    f = _tail_check(body_lines)
    if f:
        raise C.Refused('validator: ' + '; '.join(f[:4]))
    patch = {}
    for i, x in enumerate(ins[:nblock]):
        if x[0].startswith('op17195') and bit != 2:
            toks = list(parse(x[0])[1])
            toks[5] = '#%#x' % bit
            patch[i] = V.line_of(17195, toks)
    rows = _template_rows(DISCARD_ITEM, ins[:nblock], patch) + [_row(V.line_of(o, t), 'blackbox', V.assemble_line(V.line_of(o, t)), 'compiler output') for o, t in body]
    final_lines = [r['text'] for r in rows]
    # host check of the colour part (the coverage block has no interpreter semantics: E23.6)
    from tools.agx3c.frag import check as CH
    chk = CH.check(rest, body_lines, {'varyings': [{'slot': v['slot'], 'location': v['location'], 'component': v['component']} for v in info['varyings']], 'uniforms': []})
    if chk['count']:
        raise C.Refused('host check of the colour part: the interpreter and the GLSL evaluator disagree: %s' % (chk['mismatches'][:2],))
    unproven = ['discard: the coverage block is the capture\'s; what op17195 / op423 / op11089 / op11095 / cmsk compute is NOT modelled (E23.6): the interpreter does not run the block, the host check covers the colour part only',
                'schedule of the colour part: %s' % ('adopted from the capture\'s tail' if snapped else 'the back end\'s own')]
    if bit != 2:
        unproven.append('the bit test is changed from `& 4u` to `& %du` by changing the shift immediate of op17195 from #0x2 to #%#x (the design\'s r4 hypothesis; the meaning of that immediate is inferred from the Metal source, not documented)' % (k, bit))
    pre = bytes.fromhex(sn['pre'])
    meta = _finish(name, 'discard', src, rows, body_lines, info, pre, DISCARD_ITEM, {'values': chk['pixels'], 'mismatches': chk['count'], 'note': 'colour part only'},
                   {'varyings': info['varyings'], 'discard': {'condition': '((uint(x) ^ uint(y)) & %du) != 0u' % k, 'bit': bit, 'captured_bit': 2, 'coverage_block_instructions': nblock},
                    'schedule': {'adopted_from_capture': DISCARD_ITEM + ' (tail)' if snapped else None}},
                   unproven, outdir, write)
    return meta
