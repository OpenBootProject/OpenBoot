# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The vertex stage of the compiler (s2a, the s2 design; docs/VERTEX.md).

    python3 -m tools.agx3c.frag vertex SRC.vert -o DIR [--name X] [--base code/<item>]

A vertex program is three parts (the byte source of every instruction is in the json):

    fetch template   the instructions of the base capture's `vs_main` that fetch the attributes (`rld VERTEXID`, `imadd32` address, `lddev` loads): the TEXT is copied from the capture,
                     the BYTES come from the black box (the black box round-trips all of them: tools/agxgen s2 census)             -> byte source `template` (black box)
    body             COMPILER OUTPUT: the code the GLSL source says, between the attribute registers and the output registers (agx3c vertex, be/agx3_isel.c "s2a: vertex stage"; the values
                     are PINNED to the registers of the template / of the block), bytes from the black box                          -> byte source `blackbox`
    output block     the captured instructions from the first `copy U <- R` (op612) to `end`: the copies (destination = stage-output staging register, token in the flags word: the black box
                     loses the token, E21.1) are copied VERBATIM from the capture; the `uvst` and `end` are assembled by the black box (they round-trip) -> `capture-verbatim` / `blackbox`

Decision D2 (lead, under the standing rule "an unknown is an opaque value copied from a named capture"): only those copies are verbatim, each recorded with capture item, scene, offset and reason,
the validator checks that the bytes still equal the capture and that the registers they read are the ones the compiler pinned its outputs to. D3 (a token-field patch rule) is NOT used: no
instruction here is synthesised, no output order, source or token of the captured block can differ from the base capture's.
"""
import hashlib
import json
import os
import re
import subprocess
import tempfile

from tools.agx3c.asm import blackbox as BB
from tools.agx3c.frag import compile as C
from tools.agx3c.frag import roles as R
from tools.agx3c.frag import tier as TIER
from tools.agx3c.frag import vcaptures as VC

Q27_1 = 'Q27.1 (no capture shows the ESL of a real vertex `constant` buffer binding)'
Q27_2 = 'Q27.2 (a vertex record of another size / pointers into it)'
E21_1_IDS = {612, 12717, 12477, 12513, 12518, 3280, 10786, 17766}
ATTR_OFFSET = {0: 0x00, 1: 0x10, 2: 0x20}              # attribute location -> byte offset in Vtx { float pos[4]; float col[4]; float uv[2]; float pad[2]; } (obcap_render.h), stride 0x30
OFFSET_ATTR = {v: k for k, v in ATTR_OFFSET.items()}
VARYING_OF_OFFSET = {0x10: 0, 0x20: 1}                 # varying location that carries the attribute at that offset in the captured vs_main (`o.col = v.col`, `o.uv = v.uv`)
# base capture per set of varyings written (location 0 = col, location 1 = uv): the four vs_main variants of obcap_render.h with captures
BASES = {frozenset(): 'code/8fa00e6ba853a9fe', frozenset({1}): 'code/dba086f48e3cc0ae', frozenset({0}): 'code/c090d9489102e05c', frozenset({0, 1}): 'code/4e5e44df53aa4cdc'}
VERTEX_STRIDE = 0x30
HW_SCENES = {'code/8fa00e6ba853a9fe': 'r_tri (hardware replay g12_rtri, gen_rtri byte PASS)'}


class Ins(object):
    def __init__(self, op, toks, off, length, raw, text):
        self.op, self.toks, self.off, self.length, self.raw, self.text = op, toks, off, length, raw, text


def iv(tok):
    return int(tok.strip().lstrip('#'), 0)


def regs_of(tok):
    m = re.match(r'^R(\d+)((?:_R\d+)*)[LH]?$', tok.strip())
    if not m:
        return []
    return [int(m.group(1))] + [int(x) for x in re.findall(r'_R(\d+)', m.group(2))]


def parse_text(text):
    m = re.match(r'^op(\d+)\s*(.*)$', text.strip())
    return int(m.group(1)), tuple(t.strip() for t in m.group(2).split(',')) if m.group(2).strip() else ()


class Base(object):
    """analysis of one captured vertex program: fetch template, output block, register interface (the ABI the compiler pins its values to)"""
    def __init__(self, item):
        self.item = item
        sn = VC.snapshot()['programs'][item]
        self.snap = sn
        self.main = bytes.fromhex(sn['main'])
        self.record = bytes.fromhex(sn['record'])
        self.ins = []
        for k, line in enumerate(sn['listing']):
            text = line.split(';')[0].strip()
            op, toks = parse_text(text)
            off, ln = sn['offsets'][k], sn['lengths'][k]
            self.ins.append(Ins(op, toks, off, ln, self.main[off:off + ln], text))
        ops = [i.op for i in self.ins]
        self.b0 = ops.index(612)                       # first instruction of the output block
        self.fetch = self.ins[:self.b0]
        self.block = self.ins[self.b0:]
        self.block_off = self.ins[self.b0].off
        # fetch: attribute at byte offset o -> registers
        self.attr = {}                                  # offset -> [regs]
        self.fetch_tokens = []                          # (regs, token)
        for i in self.fetch:
            if i.op in (13588, 13570):
                regs = regs_of(i.toks[0])
                self.attr[iv(i.toks[6])] = regs
                self.fetch_tokens.append((regs, (iv(i.toks[1]) >> 20) & 0xf))
            elif i.op not in (14980, 11721):
                raise ValueError('%s: unexpected instruction %s in the fetch template' % (item, i.text))
        self.reg_sem = {r: (o, j) for o, regs in self.attr.items() for j, r in enumerate(regs)}
        # output block: copy U <- R, uvst index <- U
        ucopy, self.uvst = {}, []
        for i in self.block:
            if i.op == 612:
                ucopy[i.toks[0]] = regs_of(i.toks[3])[0]
            elif i.op == 17766:
                self.uvst.append((iv(i.toks[1]), iv(i.toks[0]), ucopy[i.toks[2]], i.toks[2]))
        self.abi_in = [(OFFSET_ATTR[o], j, r) for o, regs in sorted(self.attr.items()) for j, r in enumerate(regs)]
        self.abi_out = []                               # (loc, comp, reg, uvst index, mask)
        for idx, mask, reg, _u in sorted(self.uvst):
            o, j = self.reg_sem[reg]
            if idx < 4:
                assert (o, j) == (0, idx), 'position output %d is not attribute 0 component %d' % (idx, idx)
                self.abi_out.append((0, idx, reg, idx, mask))
            else:
                self.abi_out.append((1 + VARYING_OF_OFFSET[o], j, reg, idx, mask))
        self.max_reg = max(r for i in self.ins for t in i.toks for r in regs_of(t)) if self.ins else 0
        self.outputs_word = len(self.uvst) | len(self.uvst) << 8


_BASES = {}


def base(item):
    if item not in _BASES:
        _BASES[item] = Base(item)
    return _BASES[item]


class Refused(C.Refused):
    pass


def glsl_vertex_to_spv(src, spv):
    text = open(src).read()
    if re.search(r'\buniform\b', text) and re.search(r'layout\s*\([^)]*\)\s*uniform', text):
        raise Refused('unsupported: a uniform-buffer binding in a vertex shader: %s; read the data from the vertex buffer with `layout(std430, binding = 0) readonly buffer` instead' % Q27_1)
    if re.search(r'^\s*#\s*version', text, re.M) is None:
        raise Refused('%s: no #version line (GLSL 4.50 vertex source expected)' % os.path.basename(src))
    r = subprocess.run([C.GLSLANG, '-V', '--target-env', 'vulkan1.1', '-S', 'vert', src, '-o', spv], capture_output=True, text=True)
    if r.returncode != 0:
        raise Refused('glslang: ' + ((r.stdout + r.stderr).strip().splitlines() or ['failed'])[-1][:300])


def declared_varyings(src):
    return sorted(int(m.group(1)) for m in re.finditer(r'layout\s*\(\s*location\s*=\s*(\d+)\s*\)\s*out\b', open(src).read()))


def run_backend(spv, name, bs, workdir):
    b = C.agx3c_bin()
    if not os.path.exists(b):
        raise Refused('the agx3c binary %s is missing: make -C tools/agx3c be (OUT=...) or set AGX3C_BIN' % b)
    cmd = [b, 'vertex', spv, '--name', name, '--out', workdir]
    for loc, comp, reg in bs.abi_in:
        cmd += ['--vin', '%d.%d=%d' % (loc, comp, reg)]
    for loc, comp, reg, _i, _m in bs.abi_out:
        cmd += ['--vout', '%d.%d=%d' % (loc, comp, reg)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        msg = (r.stderr.strip().splitlines() or [r.stdout.strip()])[-1]
        raise Refused(re.sub(r'^[^:]*: error: ', '', msg))
    return open(os.path.join(workdir, name + '.vs.agx3s')).read(), json.load(open(os.path.join(workdir, name + '.vs.info.json')))


def short_copies(body):
    """the back end's register move is `op11079 Rd, #0, #0, Rs, #m` (an add of 0: the phi copy of the compute kernels; 12 bytes). The captured vertex program of vs_geo (code/ebc8f9db9309242c) copies
    registers with `op606 Rd, #0x20, Rs, #0x20` (4 bytes): same effect, and the base records have little room. Every pure move of the body (immediate 0, flags only wait bits) becomes that form
    (flags 0x20 as captured, wait bits kept, the source modifier word kept). -> number rewritten"""
    n = 0
    for k, (op, toks) in enumerate(body):
        if op == 11079 and len(toks) == 5 and R.is_reg(toks[0]) and R.is_reg(toks[3]) and iv(toks[2]) == 0 and not iv(toks[1]) & ~0xff000000:
            body[k] = (606, (toks[0], '#%#x' % (0x20 | iv(toks[1])), toks[3], toks[4]))
            n += 1
    return n


def add_waits(body, tokens):
    """the first instruction of the body that reads a register of a pending load / sample result carries the wait bit of its token (bit 23 + token of its flags word): what the compute pass does for its own
    loads (agx3_waits.c), here for results of TEMPLATE instructions (the vertex fetch, the texture sample), whose tokens are the capture's. tokens = [(regs, token)]. -> [(index, token)]"""
    pending = [(set(regs), tok) for regs, tok in tokens]
    added = []
    for k, (op, toks) in enumerate(body):
        pat = R.pattern(op, len(toks))
        if pat is None:
            raise Refused('the body contains an instruction (op%d) with no known operand pattern' % op)
        reads = set()
        for p, ch in enumerate(pat):
            if ch in 'sS':
                reads.update(regs_of(toks[p]))
            elif ch == 'd':                    # a write of a register that a load / sample still has to fill is ordered after it too (the token model's "overwrite of a pending destination")
                reads.update(regs_of(toks[p]))
        waits = 0
        for regs, tok in list(pending):
            if regs & reads:
                waits |= 1 << (23 + tok)
        if waits:
            fi = 1 if pat[0] in 'dSf' else 0
            toks = list(toks)
            toks[fi] = '#%#x' % (int(toks[fi][1:], 0) | waits)
            body[k] = (op, tuple(toks))
            for tk in [t for t in range(1, 9) if waits >> (23 + t) & 1]:
                pending = [(r, t) for r, t in pending if t != tk]
                added.append((k, tk))
    return added


def add_fetch_waits(body, bs):
    return add_waits(body, bs.fetch_tokens)


def line_of(op, toks):
    return 'op%d %s' % (op, ', '.join(toks)) if toks else 'op%d' % op


def check_fetch_waits(instrs, bs=None):
    """static check over the WHOLE program (template, body, block): a read or a write of a register that a load (lddev: token in bits 20..23 of its flags word) still has to fill must carry the wait
    bit of that token (bit 23 + token). -> [messages]"""
    pending = []
    msgs = []
    for k, (op, toks) in enumerate(instrs):
        pat = R.pattern(op, len(toks))
        if op == 612:
            pat = 'd##s#'
        if pat is None:
            pat = ''
        touched = set()
        for p, ch in enumerate(pat):
            if ch in 'sSd' and p < len(toks):
                touched.update(regs_of(toks[p]))
        fi = 2 if op == 612 else (1 if pat[:1] in ('d', 'S', 'f') else 0)
        fl = iv(toks[fi]) if fi < len(toks) and toks[fi].startswith('#') else 0
        for regs, tok in list(pending):
            if regs & touched and not fl >> (23 + tok) & 1:
                msgs.append('instruction %d (%s) touches a register of a load with token %d without its wait bit' % (k, line_of(op, toks), tok))
        for tk in range(1, 9):
            if fl >> (23 + tk) & 1:
                pending = [(r, t) for r, t in pending if t != tk]
        if op in (13588, 13570, 13582, 15677):
            tok = (iv(toks[1]) >> 20) & 0xf
            if tok:
                pending.append((set(regs_of(toks[0])), tok))
    return msgs


def assemble_line(text):
    return BB.tool_asm(text if text.endswith('\n') else text + '\n')


def compose(bs, body):
    """-> (program bytes, rows) rows = per instruction {text, source, bytes, ...}"""
    rows = []
    for i in bs.fetch:
        rows.append({'text': i.text, 'source': 'template', 'bytes': assemble_line(i.text), 'origin': 'text of %s +%#x (black-box bytes)' % (bs.item, i.off)})
    for op, toks in body:
        t = line_of(op, toks)
        rows.append({'text': t, 'source': 'blackbox', 'bytes': assemble_line(t), 'origin': 'compiler output'})
    for i in bs.block:
        if i.op == 612:
            rows.append({'text': i.text, 'source': 'capture-verbatim', 'bytes': i.raw, 'origin': '%s +%#x' % (bs.item, i.off), 'capture_off': i.off, 'capture_len': i.length})
        else:
            rows.append({'text': i.text, 'source': 'blackbox', 'bytes': assemble_line(i.text), 'origin': 'captured text of %s +%#x, black-box bytes' % (bs.item, i.off), 'template_block': True})
    return b''.join(r['bytes'] for r in rows), rows


def vertex_record(bs, main):
    """the base record with the main program replaced: header, preamble block and everything before +0x80 from the base (template), zero padding to the base size. A program that does not fit gets the
    next multiple of 0x40 (u16 size at +0 updated: the record layout of all captured records): that is a vertex record of ANOTHER SIZE than the base capture (Q27.2); the json says so"""
    import struct
    size = len(bs.record)
    grows = 0x80 + len(main) > size
    if grows:
        size = (0x80 + len(main) + 0x3f) & ~0x3f
    rec = bytearray(bs.record[:0x80]) + main
    rec += bytes(size - len(rec))
    struct.pack_into('<H', rec, 0, size)
    return bytes(rec), grows


def validate(bs, body, rows, main, record):
    """-> findings (strings); each rule is a test"""
    F = []
    # 1. verbatim instructions equal the capture
    for r in rows:
        if r['source'] == 'capture-verbatim':
            if r['bytes'] != bs.main[r['capture_off']:r['capture_off'] + r['capture_len']]:
                F.append('verbatim: %s differs from the capture' % r['origin'])
    # 2. the output block (from its first copy to end) equals the capture's, byte for byte
    if main[len(main) - (len(bs.main) - bs.block_off):] != bs.main[bs.block_off:]:
        F.append('block: the output block differs from the base capture\'s')
    # 3. no U destination / E21.1 id in the compiler's code
    for k, (op, toks) in enumerate(body):
        pat = R.pattern(op, len(toks))
        if op in E21_1_IDS or (pat and pat[0] == 'd' and toks[0].startswith('U')):
            F.append('noU: body instruction %d op%d writes a stage-output / uniform register (E21.1): only the captured block may' % (k, op))
    # 4. the registers the verbatim copies read are the registers the compiler pinned its outputs to (the ABI of the block)
    pinned = {r for _l, _c, r, _i, _m in bs.abi_out}
    for i in bs.block:
        if i.op == 612 and regs_of(i.toks[3])[0] not in pinned:
            F.append('abi: the copy %s reads R%d, which is not an output register of the ABI' % (i.text, regs_of(i.toks[3])[0]))
    # 5. waits on the fetch results
    for m in check_fetch_waits([parse_text(r['text']) for r in rows], bs):
        F.append('waits: ' + m)
    # 6. the whole program decodes to the instructions we composed and ends with one end
    d = BB.tool_dis(main)
    if len(d) != len(rows) or any(x.op is None for x in d):
        F.append('dis: the bytes do not decode to %d instructions' % len(rows))
    else:
        for k, (x, r) in enumerate(zip(d, rows)):
            if parse_text(x.text) != parse_text(r['text']):
                F.append('dis: instruction %d decodes to %s, composed as %s' % (k, x.text, r['text']))
                break
    if main[-4:] != b'\x0e\x00\x00\x00':
        F.append('end: the program does not end with end')
    # 7. no instruction uses a register above the 126 limit
    for r in rows:
        for t in parse_text(r['text'])[1]:
            if any(x >= 126 for x in regs_of(t)):
                F.append('regs: %s' % r['text'])
    return F


def precedent_rows(rows, bs):
    out = []
    for k, r in enumerate(rows):
        op, toks = parse_text(r['text'])
        length = len(r['bytes'])
        v = TIER.classify_vertex(op, list(toks), length)
        if v is not None and v.verdict in (TIER.V_VHW, TIER.V_VCAP):
            tier, cap, detail = v.verdict, v.capture, v.detail
        else:
            w = TIER.classify(op, list(toks), length)
            if w is not None and w.verdict in (TIER.V_OWN, TIER.V_HW, TIER.V_CAP):
                tier, cap, detail = w.verdict + ' [fragment-stage form]', w.capture, w.detail
            else:
                from tools.agx3c.asm import precedent as P
                c = P.classify(P.Ins(op, list(toks), length), replay=True)
                if c.verdict == 'exact precedent':
                    tier, cap, detail = 'compute: exact precedent', c.kernel, c.detail
                elif c.verdict == P.VERDICT_REPLAY:
                    tier, cap, detail = 'compute: replay precedent', c.kernel, c.detail
                else:
                    tier, cap, detail = 'NO PRECEDENT (' + (v.verdict if v else (w.verdict if w else c.verdict)) + ')', '', (v.detail if v else (w.detail if w else c.detail))[:200]
        out.append({'index': k, 'text': r['text'], 'length': length, 'tier': tier, 'capture': cap, 'detail': detail, 'byte_source': r['source']})
    return out


def host_check(src_text, listing_lines, bs, nverts=3, nsets=40, seed=11, ulps=8):
    """interpreter (interp/vert.py) on the final listing against the plain-Python GLSL evaluator on random vertex buffers: 3 vertices (Vtx stride 0x30) + a tail of 8 floats at byte 0x90 (element 9, 10: the matrix
    rung reads its data there). Compared: every output the captured block exports, as float bits within `ulps` ulp."""
    import random
    from tools.agx3c.frag import check as CH
    from tools.agx3c.frag import glsl_eval as G
    from tools.agx3c.interp import fp
    from tools.agx3c.interp import vert as VI
    import struct
    gl = G.Interp(src_text)
    rnd = random.Random(seed)
    out_pos = {idx: (loc, comp) for loc, comp, _r, idx, _m in bs.abi_out}
    mism, n = [], 0
    for s in range(nsets):
        fl = [round(rnd.uniform(-2.0, 2.0), 3) for _ in range(3 * 12 + 8)]
        if s == 0:
            fl = [0.25, -0.5, 0.75, 1.0] + [0.5] * 8 + [1.0] * 24 + [2.0, 0.0, 0.0, 3.0] + [0.5, -0.25, 0.0, 0.0]
        buf = b''.join(struct.pack('<f', x) for x in fl)
        m = VI.run(listing_lines, [0, 1, 2], 0x10000, buf)
        for lane in range(3):
            v = fl[12 * lane:12 * lane + 12]
            ins = {}
            for name, (ty, loc) in gl.ins.items():
                o = ATTR_OFFSET[int(loc)] // 4
                ins[name] = v[o:o + G.TYPES[ty]]
            ins['__buffer'] = fl
            ref = gl.run(ins)
            for name, (ty, loc) in gl.outs.items():
                comps = ref[name]
                for j, x in enumerate(comps):
                    key = (0, j) if name == 'gl_Position' else (1 + int(loc), j)
                    idx = [i for i, lc in out_pos.items() if lc == key]
                    if not idx:
                        continue
                    got = fp.b2f(m.outputs[lane][idx[0]])
                    n += 1
                    if not CH.ulp_close(got, G.f32(x), ulps) and abs(got - x) > 1e-6:
                        mism.append((s, lane, name, j, got, x))
    return {'values': n, 'mismatches': mism[:8], 'count': len(mism)}


def compile_vertex(src, outdir, name=None, base_item=None, write=True):
    """-> dict (the json written as X.vs.json plus 'files'); raises Refused"""
    src = os.path.abspath(src)
    name = name or os.path.splitext(os.path.basename(src))[0]
    text = open(src).read()
    varyings = declared_varyings(src)
    if base_item is None:
        key = frozenset(varyings)
        if not key <= {0, 1}:
            raise Refused('unsupported: varying location(s) %s: the captured vs_main variants carry location 0 (col) and 1 (uv) only' % sorted(set(varyings) - {0, 1}))
        base_item = BASES[key]
    bs = base(base_item)
    os.makedirs(C.SCRATCH, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=C.SCRATCH) as work:
        spv = os.path.join(work, name + '.spv')
        glsl_vertex_to_spv(src, spv)
        body_text, info = run_backend(spv, name, bs, work)
    lines = [l.rstrip() for l in body_text.splitlines() if l.split(';')[0].strip()]
    lines, legal = C.legalize(lines) if lines else ([], [])
    body = [parse_text(l) for l in lines]
    nshort = short_copies(body)
    waits = add_fetch_waits(body, bs)
    main, rows = compose(bs, body)
    record, grows = vertex_record(bs, main)
    findings = validate(bs, body, rows, main, record)
    if findings:
        raise Refused('validator: ' + '; '.join(findings[:4]))
    final_lines = [r['text'] for r in rows]
    chk = host_check(text, final_lines, bs)
    if chk['count']:
        raise Refused('host check: the interpreter and the GLSL evaluator disagree: %s' % (chk['mismatches'][:2],))
    prow = precedent_rows(rows, bs)
    tiers = {}
    for r in prow:
        tiers[r['tier']] = tiers.get(r['tier'], 0) + 1
    nsrc = {}
    for r in rows:
        nsrc[r['source']] = nsrc.get(r['source'], 0) + 1
    unproven = ['no vertex program of ours has run on hardware; the capture-verbatim copies and the template are the base capture\'s, the body is new code between them']
    for r in prow:
        if r['tier'].startswith('NO PRECEDENT'):
            unproven.append('instruction %d %s: %s' % (r['index'], r['text'], r['tier']))
    if grows:
        unproven.append('the record grows from %#x to %#x bytes: a vertex record of another size than the base capture (Q27.2: the vertex ESL block\'s size class and the program properties are the generator\'s to re-derive; s1\'s fragment records of other sizes passed on hardware)' % (len(bs.record), len(record)))
    top = max([int(m.group(1)) for r in rows for m in re.finditer(r'\bR(\d+)', r['text'])] or [0])
    if top > bs.max_reg:
        unproven.append('the body uses registers up to R%d, above the base capture\'s highest register R%d (Q24.4: the register count of a vertex program is not visible in a record)' % (top, bs.max_reg))
    if info.get('nbuf'):
        unproven.append('the body reads the vertex buffer tail with the compute load form (op13582 / ld128 with an index register); the captured vertex programs fetch with op13588 / op13570 (offset field), op13582 appears in vs_buf code/e9cdadbfca11b7a2')
    byte_rows = []
    pos = 0
    for r in rows:
        byte_rows.append({'from': 0x80 + pos, 'to': 0x80 + pos + len(r['bytes']), 'what': r['text'], 'source': r['source'], 'origin': r['origin']})
        pos += len(r['bytes'])
    verb = [{'capture_item': r['origin'].split(' +')[0], 'scenes': bs.snap['scenes'][:6], 'record_offset': 0x80 + r['capture_off'], 'main_offset': r['capture_off'], 'length': r['capture_len'],
             'text': r['text'], 'bytes': r['bytes'].hex(), 'program_offset': 0x80 + sum(len(x['bytes']) for x in rows[:rows.index(r)]),
             'reason': 'destination is a stage-output staging register: the black box drops the token field of the flags word (E21.1; bits 20..23: 4b002924 -> 4b000924); copied identically with its id, operands and token'}
            for r in rows if r['source'] == 'capture-verbatim']
    vo = [{'index': idx, 'kind': 'position' if loc == 0 else 'varying', 'location': None if loc == 0 else loc - 1, 'component': comp, 'register': reg, 'uvst_mask': '%#x' % mask}
          for loc, comp, reg, idx, mask in bs.abi_out]
    ident = main == bs.main
    meta = {
        'name': name, 'stage': 'vertex', 'source': src, 'source_sha256': C.sha(text), 'base_capture': bs.item, 'base_scenes': bs.snap['scenes'], 'base_hw': HW_SCENES.get(bs.item),
        'record_size': len(record), 'base_record_size': len(bs.record), 'record_size_differs_from_base': grows, 'record_sha256': C.sha(record), 'main_size': len(main), 'main_sha256': C.sha(main), 'end_offset': len(main) - 4, 'ninstr': len(rows),
        'registers': top + 1, 'outputs': len(bs.uvst), 'outputs_word': bs.outputs_word, 'uvst': len(bs.uvst),
        'vertex_outputs': vo,
        'layout': {'vertex_stride': VERTEX_STRIDE, 'attributes': [{'location': OFFSET_ATTR[o], 'byte_offset': o, 'components': len(regs), 'registers': regs} for o, regs in sorted(bs.attr.items())],
                   'varyings': [{'location': l, 'carries_attribute': {0: 'col (offset 0x10)', 1: 'uv (offset 0x20)'}[l],
                                 'components': sorted(v['component'] for v in vo if v['kind'] == 'varying' and v['location'] == l)}
                                for l in sorted({v['location'] for v in vo if v['kind'] == 'varying'})],
                   'buffer_binding_0': 'the vertex buffer (U0/8): 3 vertices x 0x30 bytes, then the tail read by the body (storage-buffer element e = byte 16 * e: elements 9, 10 = bytes 0x90, 0xa0)'},
        'inputs_read': info['inputs'], 'outputs_written': info['outputs'], 'buffer_slots': info.get('nbuf', 0),
        'byte_sources': {'blackbox_instructions': nsrc.get('blackbox', 0), 'template_instructions': nsrc.get('template', 0), 'capture_verbatim_instructions': nsrc.get('capture-verbatim', 0),
                         'bytes': {k: sum(len(r['bytes']) for r in rows if r['source'] == k) for k in ('blackbox', 'template', 'capture-verbatim')},
                         'template_record_bytes': len(record) - len(main),
                         'note': 'template = text copied from the base capture, bytes from the black box; blackbox = compiler output (and the captured uvst / end text); capture-verbatim = bytes copied from the capture'},
        'moves_as_op606': nshort, 'verbatim': verb, 'wait_bits_added': [{'body_index': k, 'token': t} for k, t in waits],
        'byte_exact_vs_capture': {'capture': bs.item, 'program_equal': ident, 'record_equal': record == bs.record},
        'bytes': byte_rows,
        'precedent': {'instructions': len(prow), 'tiers': tiers, 'per_instruction': prow},
        'host_check': {'values': chk['values'], 'mismatches': chk['count']},
        'varyings': [{'location': v['location'], 'component': v['component'], 'vertex_output_index': v['index']} for v in vo if v['kind'] == 'varying'],
        'uniforms': [], 'textures': [], 'samplers': [], 'targets': [],
        'unproven': unproven, 'legalized_hint_words': legal,
    }
    files = {}
    if write:
        os.makedirs(outdir, exist_ok=True)
        base_path = os.path.join(outdir, name)
        header = ['; agx3c vertex %s  source %s (sha256 %s)  base capture %s' % (name, os.path.basename(src), C.sha(text)[:16], bs.item),
                  '; template = text of the base capture\'s fetch (black-box bytes); body = compiler output (black box); capture-verbatim = bytes copied from the capture (E21.1)']
        lst = []
        for r in rows:
            tag = {'template': '  ; template', 'blackbox': '', 'capture-verbatim': '  ; CAPTURE-VERBATIM %s' % r['origin']}[r['source']]
            lst.append(r['text'] + tag)
        open(base_path + '.vs.s', 'w').write('\n'.join(header) + '\n' + '\n'.join(lst) + '\n')
        open(base_path + '.vs.rec.bin', 'wb').write(record)
        files = {'listing': base_path + '.vs.s', 'record': base_path + '.vs.rec.bin', 'json': base_path + '.vs.json'}
        json.dump(meta, open(base_path + '.vs.json', 'w'), indent=1, sort_keys=True)
    meta['files'] = files
    return meta


def build_product(out, row_def):
    """products.json row for s2products (vertex rows): (name, 'vertex', source, base | None, capture item it must equal, refusal substring)"""
    from tools.agx3c.frag import s2products as S
    name, _stage, src, base_item, cap, refuse = row_def
    path = os.path.join(S.GLSL, src + '.vert')
    try:
        m = compile_vertex(path, out, name=name, base_item=base_item)
    except C.Refused as e:
        if refuse and refuse in str(e):
            return {'status': 'refused', 'stage': 'vertex', 'source': 'frag/glsl/%s.vert' % src, 'reason': str(e), 'cites': refuse}
        raise
    if refuse:
        raise SystemExit('%s: expected a refusal citing %s but it compiled' % (name, refuse))
    row = S._row(m, name, m['byte_exact_vs_capture'] if cap else None)
    for k in ('base_capture', 'verbatim', 'inputs_read', 'outputs_written', 'host_check', 'outputs_word'):
        row[k] = m[k]
    return row


def main(argv=None):
    import argparse
    import sys
    ap = argparse.ArgumentParser(prog='agx3c vertex')
    ap.add_argument('src')
    ap.add_argument('-o', '--out', required=True)
    ap.add_argument('--name')
    ap.add_argument('--base')
    a = ap.parse_args(argv)
    try:
        m = compile_vertex(a.src, a.out, a.name, a.base)
    except C.Refused as e:
        print('%s: error: %s' % (a.name or os.path.basename(a.src), e), file=sys.stderr)
        return 1
    print('%s: ok, record %#x bytes (main %d), %d instructions (%s), base %s, precedent %s' % (m['name'], m['record_size'], m['main_size'], m['ninstr'],
          ', '.join('%d %s' % (v, k) for k, v in (('blackbox', m['byte_sources']['blackbox_instructions']), ('template', m['byte_sources']['template_instructions']),
                                                  ('verbatim', m['byte_sources']['capture_verbatim_instructions']))), m['base_capture'], m['precedent']['tiers']))
    return 0
