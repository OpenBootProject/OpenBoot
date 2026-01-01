# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Twin bytes: a second byte file per hand-over kernel from OUR OWN encoder (X.own.bin / X.own.hex / X.own.bytes.json) next to the black box's X.bin.

maintainer decision 2026-11-21: long-form encodings from our encoder are allowed for kernels that go to hardware, with a control (each kernel runs in both encodings in one boot:
X.bin = control, X.own.bin = test). The earlier rule still binds: the table (enc/, version 2) is used ONLY for ids with zero mismatches in verify.tsv (Encoder.table_usable,
restrict=True, mode 'generic': the forms file is not consulted). The twin is MIXED, instruction by instruction:

  own-long   the black box's (shortest) length has no kernel-table precedent for this (id, operand kinds) ("other length"), the id is zero-mismatch, the encoder accepts the operands at a
             length that HAS precedent, and the bytes pass the per-instruction checks below -> our bytes at that length
  own-same   the black box's length has exact precedent, the id is zero-mismatch and our encoder gives exactly the black box's bytes at that length -> our (identical) bytes
  black box  everything else (jumps, ids outside the gate, operands the table refuses, forms without exact precedent at any length, nops): the black box's bytes unchanged
             (jumps are re-assembled by the black box with the displacement of the twin's layout, given as an immediate)

Layout is computed over the final lengths (offsets, jump displacements = signed byte distance from the start of the jump to its target, the alignment nop in front of the final `end`
iff `end` would start at 2 mod 4, docs/BYTES.md section 3). Proofs on the FINAL bytes (a twin that fails any is not written):
  (1) the black box's `dis` of the whole twin gives the listing's instruction sequence (id, operands) and the jump TARGETS as instruction indices;
  (2) every own-encoded instruction, read back by `dis`, has (id, operand kinds, length, modifiers) as an exact entry of the precedent database;
  (3) the interpreter runs the twin's bytes on every seed of X.json and gives the expected words (the black box's reading as a program: mandatory; our own decoders' program where it can decode);
  (4) the `dis` text of every own-encoded instruction, assembled again by the black box, gives the bytes of X.bin for that instruction (the short form: same semantics).
"""
import hashlib
import json
import os
import re
from typing import Dict, List, NamedTuple, Optional, Tuple

from . import blackbox as B
from . import kernelbytes as observation
from . import precedent as P

OWN = 'own encoder (table v2, id zero-mismatch)'
BB = 'black box'
NOP_OP = 14404


class Item(NamedTuple):
    index: int                  # position in the listing (without the alignment nop)
    op: int
    toks: Tuple[str, ...]       # operands as the black box's dis prints the X.bin instruction
    bb_hex: str
    jump: bool


def load_kernel(base: str) -> dict:
    """base = path without .agx3s -> listing, X.bin, items (listing instructions, the alignment nop of X.bin excluded)"""
    listing = open(base + '.agx3s').read()
    data = open(base + '.bin', 'rb').read()
    bj = json.load(open(base + '.bytes.json'))
    prog, labels = B.parse(listing)
    ins = P.dis_instructions(data)
    ins = [x for x, e in zip(ins, bj['instructions']) if not e['inserted']]
    assert len(ins) == len(prog), (base, len(ins), len(prog))
    items = []
    for i, (x, ln) in enumerate(zip(ins, prog)):
        assert x.op == ln.op
        jump = any(t.startswith('@') for t in ln.tokens)
        items.append(Item(i, x.op, tuple(x.toks), data[x.offset:x.offset + x.length].hex(), jump))
    return {'base': base, 'listing': listing, 'data': data, 'bj': bj, 'items': items}


# ---------------------------------------------------------------------- batched black-box calls (one emulator start per batch)

def dis_each(chunks: List[bytes], batch: int = 120) -> Dict[bytes, list]:
    """bytes of single instructions -> the DisLine list of each (one entry when the chunk is one instruction). Chunks go through the black box in batches (dis of the concatenation);
    a batch whose instruction boundaries do not come out as given is redone chunk by chunk."""
    uniq = sorted(set(chunks))
    out = {}
    for s in range(0, len(uniq), batch):
        part = uniq[s:s + batch]
        offs, o = [], 0
        for c in part:
            offs.append(o)
            o += len(c)
        d = B.tool_dis(b''.join(part))
        if [x.offset for x in d] == offs:
            for c, x in zip(part, d):
                out[c] = [x]
        else:
            for c in part:
                out[c] = B.tool_dis(c)
    return out


def asm_each(lines: List[str], batch: int = 120) -> Dict[str, bytes]:
    """one instruction line each -> its bytes (batched assembly; boundaries from the black box's dis of the result, redone line by line when they do not fit)"""
    uniq = sorted(set(lines))
    out = {}
    for s in range(0, len(uniq), batch):
        part = uniq[s:s + batch]
        try:
            data = B.tool_asm('\n'.join(part) + '\n')
            offs, lens = B.layout(data, len(part))
            for ln, o, l in zip(part, offs, lens):
                out[ln] = data[o:o + l]
        except B.BlackBoxError:
            for ln in part:
                out[ln] = B.tool_asm(ln + '\n')
    return out


# ---------------------------------------------------------------------- per-instruction choice

class Choice(NamedTuple):
    kind: str                   # 'own-long' | 'own-same' | 'black box'
    data: bytes
    why: str


_ENC = None


def enc():
    global _ENC
    if _ENC is None:
        from tools.agx3c.enc import encode as E
        _ENC = E.default_encoder()
    return _ENC


def own_bytes(op: int, toks, length: int) -> Tuple[Optional[bytes], str]:
    """table-only encoding at a forced length, gate on (zero-mismatch ids): (bytes, '') or (None, reason)"""
    from tools.agx3c.enc import encode as E
    try:
        return enc().encode(op, list(toks), 'generic', length=length, strict=True, restrict=True).data, ''
    except E.Unencodable as e:
        return None, e.reason[:160]
    except Exception as e:           # noqa: BLE001  an operand the encoder cannot parse is a refusal
        return None, 'error: %s' % e


def precedent_lengths(db, op, toks) -> List[int]:
    f = db['forms'].get('%d|%s' % (op, ' '.join(P.kinds(toks))))
    return sorted(int(x) for x in f) if f else []


def candidates(it: Item, db) -> Tuple[List[Tuple[int, bytes]], str]:
    """-> ([(length, own bytes)], note): the encodings to try for a non-jump instruction"""
    bb_len = len(it.bb_hex) // 2
    v = P.classify(P.Ins(it.op, it.toks, bb_len), db)
    if v.verdict == 'exact precedent':
        b, why = own_bytes(it.op, it.toks, bb_len)
        return ([(bb_len, b)] if b else []), ('same length: ' + why if not b else '')
    if v.verdict == 'other length':
        res, whys = [], []
        for L in precedent_lengths(db, it.op, it.toks):
            if L == bb_len:
                continue
            b, why = own_bytes(it.op, it.toks, L)
            if b:
                res.append((L, b))
            else:
                whys.append('L%d: %s' % (L, why))
        return res, '; '.join(whys)
    return [], 'black-box form is %s' % v.verdict


class Ok(NamedTuple):
    ok: bool
    why: str


def check_own(it: Item, data: bytes, dis_line: list, db, reasm: Optional[bytes]) -> Ok:
    """the per-instruction conditions of proofs (2) and (4) plus the semantic equality, for own bytes `data` read back as `dis_line`; `reasm` = black-box bytes of the dis text"""
    if len(dis_line) != 1 or dis_line[0].op is None:
        return Ok(False, 'dis does not read the bytes as one instruction')
    d = dis_line[0]
    if d.op != it.op or B.canon_operands(d.operands) != B.canon_operands(it.toks):
        return Ok(False, 'dis reads other operands: %s' % d.text)
    v = P.classify(P.Ins(d.op, d.operands, len(data)), db)
    if v.verdict != 'exact precedent':
        return Ok(False, 'no exact precedent at length %d (%s: %s)' % (len(data), v.verdict, v.detail[:100]))
    if reasm != bytes.fromhex(it.bb_hex):
        return Ok(False, 're-assembly of the dis text gives %s, not the black-box short form %s' % (reasm.hex() if reasm else None, it.bb_hex))
    return Ok(True, '')


def choose_all(kernels: List[dict], db=None) -> Dict[Tuple[int, Tuple[str, ...], str], Choice]:
    """one Choice per distinct (op, dis operands, black-box hex) over all kernels"""
    db = db or P.load_db()
    todo = {}
    for k in kernels:
        for it in k['items']:
            if not it.jump:
                todo.setdefault((it.op, it.toks, it.bb_hex), it)
    cands, chunks = {}, []
    for key, it in todo.items():
        cs, note = candidates(it, db)
        cands[key] = (cs, note)
        chunks += [b for _, b in cs]
    dis = dis_each(chunks)
    lines = [dl[0].text for dl in dis.values() if len(dl) == 1 and dl[0].op is not None]
    re_asm = asm_each(lines) if lines else {}
    out = {}
    for key, it in todo.items():
        cs, note = cands[key]
        bb = bytes.fromhex(it.bb_hex)
        best, why_not = [], []
        for L, b in cs:
            dl = dis[b]
            r = check_own(it, b, dl, db, re_asm.get(dl[0].text) if len(dl) == 1 else None)
            if r.ok:
                best.append((L, b))
            else:
                why_not.append('L%d: %s' % (L, r.why))
        if not cs:
            out[key] = Choice(BB, bb, note or 'the table gives no encoding')
        elif not best:
            out[key] = Choice(BB, bb, '; '.join(why_not))
        else:
            long_ = [(L, b) for L, b in best if L != len(bb)]
            if long_:
                f = db['forms']['%d|%s' % (it.op, ' '.join(P.kinds(it.toks)))]
                L, b = max(long_, key=lambda lb: (len(f[str(lb[0])]['kernels']), lb[0]))
                out[key] = Choice('own-long', b, 'precedent length %d (black box %d)' % (L, len(bb)))
            else:
                b = best[0][1]
                out[key] = Choice('own-same', b, 'identical to the black box') if b == bb else Choice(
                    BB, bb, 'own bytes at the same length differ from the black box (%s vs %s)' % (b.hex(), it.bb_hex))
    return out


# ---------------------------------------------------------------------- layout and twin assembly

class Twin(NamedTuple):
    data: bytes
    instrs: List[dict]
    listing: str                # the listing with the alignment nop of THIS layout
    nop_inserted: bool


def build(k: dict, choices) -> Twin:
    items: List[Item] = k['items']
    if items[-1].op != 706:
        raise B.BlackBoxError('listing does not end in end')
    ch = [None if it.jump else choices[(it.op, it.toks, it.bb_hex)] for it in items]
    lens = [len(it.bb_hex) // 2 if c is None else len(c.data) for it, c in zip(items, ch)]
    nop = sum(lens[:-1]) % 4 == 2
    lines = k['listing'].splitlines()
    pos = max(i for i, ln in enumerate(lines) if re.match(r'^op706\b', ln.split(';')[0].strip()))
    if nop:
        lines[pos:pos] = [observation.NOP_LINE + '  ; alignment nop (tools/agx3c/asm/twin.py): the end must start at a multiple of 4']
    listing = '\n'.join(lines) + '\n'
    prog, _labels = B.parse(listing)
    seq = []
    for i in range(len(items)):
        if nop and i == len(items) - 1:
            seq.append(None)
        seq.append(i)
    assert len(seq) == len(prog)
    flens = [2 if i is None else lens[i] for i in seq]
    offs, o = [], 0
    for l in flens:
        offs.append(o)
        o += l
    total = o
    jump_bytes = {}
    if any(it.jump for it in items):
        data2 = B.tool_asm(B.normalize(listing, offs, total))
        o2, l2 = B.layout(data2, len(prog))
        for n, i in enumerate(seq):
            if i is not None and items[i].jump:
                jump_bytes[i] = data2[o2[n]:o2[n] + l2[n]]
                if l2[n] != lens[i]:
                    raise B.BlackBoxError('jump %d changes length (%d -> %d)' % (i, lens[i], l2[n]))
    parts, instrs = [], []
    for n, i in enumerate(seq):
        if i is None:
            b, src, form, why, bbl, op = B.tool_asm(observation.NOP_LINE + '\n'), BB, 'inserted nop', 'alignment nop (the end would start at 2 mod 4)', None, NOP_OP
        else:
            it = items[i]
            op, bbl = it.op, len(it.bb_hex) // 2
            if it.jump:
                b, src, form, why = jump_bytes[i], BB, 'jump', 'displacement of the twin layout, assembled by the black box'
            else:
                c = ch[i]
                b, src, form, why = c.data, (OWN if c.kind != BB else BB), c.kind, c.why
        parts.append(b)
        instrs.append({'index': n, 'listing_index': i, 'offset': offs[n], 'length': len(b), 'op': op, 'source': src, 'form': form, 'black_box_length': bbl,
                       'sha256': hashlib.sha256(b).hexdigest(), 'hex': b.hex(), 'note': why})
    data = b''.join(parts)
    assert len(data) == total
    return Twin(data, instrs, listing, nop)


# ---------------------------------------------------------------------- proofs on the final bytes

def prove(k: dict, tw: Twin, db=None, interp: bool = True) -> dict:
    """all four proofs from tw.data alone (+ listing, X.bin, X.json); rec['ok'] is True iff every proof holds"""
    db = db or P.load_db()
    items = k['items']
    prog, labels = B.parse(tw.listing)
    dis = B.tool_dis(tw.data)
    rec = {'bytes_sha256': hashlib.sha256(tw.data).hexdigest()}
    offs = [x.offset for x in dis]
    lens = [b - a for a, b in zip(offs, offs[1:] + [len(tw.data)])]
    layout_ok = all(x.op is not None for x in dis) and len(dis) == len(prog) and offs == [e['offset'] for e in tw.instrs] and lens == [e['length'] for e in tw.instrs]
    p1 = []
    off_index = {o: i for i, o in enumerate(offs)}
    if layout_ok:
        for i, (ln, dl) in enumerate(zip(prog, dis)):
            if dl.op != ln.op or len(dl.operands) != len(ln.tokens):
                p1.append('%d: id / operand count' % i)
                continue
            for t, d in zip(ln.tokens, dl.operands):
                if t.startswith('@'):
                    disp = int(d.strip()[1:], 0)
                    disp = disp - (1 << 64) if disp >> 63 else disp
                    tgt = offs[i] + disp
                    got = off_index.get(tgt, len(prog) if tgt == len(tw.data) else None)
                    if got != labels[t[1:]]:
                        p1.append('%d: jump target index %s, listing %s' % (i, got, labels[t[1:]]))
                elif B.canon_operands([t]) != B.canon_operands([d]):
                    p1.append('%d: operand %s != %s' % (i, t, d))
    rec['proof1'] = {'ok': layout_ok and not p1, 'layout_from_dis_equals_bookkeeping': layout_ok, 'instructions': len(prog),
                     'jumps': sum(1 for ln in prog if any(t.startswith('@') for t in ln.tokens)), 'mismatches': p1[:10]}
    own = [e for e in tw.instrs if e['source'] == OWN]
    p2, p4, reasm = [], [], {}
    if layout_ok and own:
        reasm = asm_each([dis[e['index']].text for e in own])
    nlong = 0
    if layout_ok:
        for e in own:
            dl = dis[e['index']]
            r = check_own(items[e['listing_index']], bytes.fromhex(e['hex']), [dl], db, reasm.get(dl.text))
            if not r.ok:
                (p4 if 're-assembly' in r.why else p2).append('%d: %s' % (e['index'], r.why))
            nlong += e['length'] != e['black_box_length']
    rec['proof2'] = {'ok': layout_ok and not p2, 'own_encoded': len(own), 'own_long': nlong, 'failures': p2[:10]}
    rec['proof4'] = {'ok': layout_ok and not p4, 'checked': len(own), 'failures': p4[:10]}
    rec['proof3'] = prove_interp(k, tw, offs, lens) if (interp and layout_ok) else {'ok': False, 'skipped': 'layout proof failed' if not layout_ok else 'not requested'}
    rec['ok'] = all(rec['proof%d' % i]['ok'] for i in (1, 2, 3, 4))
    return rec


def _paths(data: bytes, offs, lens):
    from . import verify as V
    from tools.agx3c.interp import decoder
    progs = {'dis': V.dis_program(data, offs, lens)}
    bp, src = V.bytes_program(data, offs, lens)
    progs['bytes'] = bp if bp is not None else RuntimeError('undecoded instructions: %d' % src.count('undecoded'))
    try:
        progs['interp'] = decoder.decode(data)
    except Exception as e:           # noqa: BLE001
        progs['interp'] = e
    return progs, src


def _run_paths(progs, d) -> List[dict]:
    from . import verify as V
    rows = []
    for (label, inp, expw, xin), raw in zip(V.seed_cases(d), V.seed_raw(d)):
        row = {'label': label}
        for name, p in progs.items():
            if isinstance(p, Exception):
                row[name] = 'cannot decode: %s' % str(p)[:100]
            else:
                r = V.run_prog(p, d, inp, expw, xin, len(expw), raw)
                row[name] = 'expected words' if r == ('ok', list(expw)) else ('other words' if r[0] == 'ok' else 'exception %s' % r[1])
        rows.append(row)
    return rows


def prove_interp(k: dict, tw: Twin, offs, lens) -> dict:
    """(3): mandatory = the black box's reading of the twin as a program gives the expected words on every seed; the own-decoder program ('bytes') must too wherever it decodes the twin
    (and the same paths on X.bin are recorded as the control, to tell a decoder gap from a twin fault)"""
    from . import verify as V
    d = V.kernel_json(k['base'] + '.agx3s')
    progs, src = _paths(tw.data, offs, lens)
    seeds = _run_paths(progs, d)
    bj = [e for e in k['bj']['instructions']]
    cprogs, csrc = _paths(k['data'], [e['offset'] for e in bj], [e['length'] for e in bj])
    cseeds = _run_paths(cprogs, d)
    mand = all(r['dis'] == 'expected words' for r in seeds)
    bytes_dec = not isinstance(progs['bytes'], Exception)
    # our decoders are known to misread some black-box bytes (docs/BYTES.md section 4b: wrong source registers, aliases); `can decode` therefore means: the same path gives the
    # expected words on the control X.bin. Where it does not, a wrong result on the twin cannot be told from the decoder gap and is recorded, not counted.
    control_reads = (not isinstance(cprogs['bytes'], Exception)) and all(r['bytes'] == 'expected words' for r in cseeds)
    bytes_ok = (not bytes_dec) or (not control_reads) or all(r['bytes'] == 'expected words' for r in seeds)
    return {'ok': mand and bytes_ok, 'seeds': len(seeds), 'dis_path_expected_words': sum(r['dis'] == 'expected words' for r in seeds),
            'bytes_path': ('cannot decode the twin: %d instructions undecoded by our decoders' % src.count('undecoded')) if not bytes_dec else
                          'expected words on %d of %d seeds%s' % (sum(r['bytes'] == 'expected words' for r in seeds), len(seeds),
                                                                  '' if control_reads else ' (our decoders misread the control X.bin as well: not decisive)'),
            'interp_stream_decoder': 'expected words on %d of %d seeds' % (sum(r['interp'] == 'expected words' for r in seeds), len(seeds)),
            'decode_sources': {s: src.count(s) for s in ('vote', 'own', 'interp', 'undecoded')},
            'control_x_bin': {'dis': sum(r['dis'] == 'expected words' for r in cseeds), 'bytes': sum(r['bytes'] == 'expected words' for r in cseeds),
                              'bytes_cannot_decode': isinstance(cprogs['bytes'], Exception), 'seeds': len(cseeds)},
            'per_seed': seeds}


# ---------------------------------------------------------------------- files

def own_json(k: dict, tw: Twin, rec: dict, root: str) -> dict:
    kinds = {}
    for e in tw.instrs:
        kinds[e['form']] = kinds.get(e['form'], 0) + 1
    return {
        'source': 'twin: own encoder (tools/agx3c/enc, table v2, ids with zero mismatches in verify.tsv) mixed with black-box bytes; see README.md section "Twin bytes (own encoder)"',
        'listing': os.path.relpath(k['base'] + '.agx3s', root), 'control': os.path.basename(k['base']) + '.bin',
        'listing_with_twin_alignment_sha256': hashlib.sha256(tw.listing.encode()).hexdigest(),
        'tool': B.tool_stamp(), 'bytes_length': len(tw.data), 'bytes_sha256': hashlib.sha256(tw.data).hexdigest(),
        'black_box_bytes_length': len(k['data']), 'alignment_nop_inserted': tw.nop_inserted,
        'forms': kinds, 'proofs': rec, 'instructions': tw.instrs, 'date': observation.TODAY,
        'hardware': 'nothing here has run on hardware',
    }


def write_twin(k: dict, tw: Twin, rec: dict, root: str):
    base = k['base']
    open(base + '.own.bin', 'wb').write(tw.data)
    open(base + '.own.hex', 'w').write(tw.data.hex() + '\n')
    with open(base + '.own.bytes.json', 'w') as fh:
        json.dump(own_json(k, tw, rec, root), fh, indent=1)
        fh.write('\n')


def summary(k: dict, tw: Twin) -> dict:
    c = {'own-long': 0, 'own-same': 0, 'black box': 0}
    for e in tw.instrs:
        if e['form'] in c:
            c[e['form']] += 1
    ninstr = len(k['items'])
    return {'instructions': ninstr, 'own_long': c['own-long'], 'own_same': c['own-same'], 'black_box': ninstr - c['own-long'] - c['own-same'],
            'size_black_box': len(k['data']), 'size_twin': len(tw.data)}


def kernels_of(root: str) -> List[str]:
    out = []
    for dp, dn, fn in os.walk(root):
        out += [os.path.join(dp, f)[:-len('.agx3s')] for f in fn if f.endswith('.agx3s')]
    return sorted(out, key=lambda p: (os.path.basename(os.path.dirname(p)), p))


def run(root: str, write: bool = True, interp: bool = True, only: Optional[str] = None, log=print) -> dict:
    """twins for every kernel under root (X.agx3s + X.bin + X.bytes.json + X.json) -> {name: {'summary', 'proofs', 'written', 'reason'}}"""
    bases = kernels_of(root)
    if only:
        bases = [b for b in bases if only in b]
    ks = [load_kernel(b) for b in bases]
    ch = choose_all(ks)
    res = {}
    for k in ks:
        name = os.path.relpath(k['base'], root)
        tw = build(k, ch)
        s = summary(k, tw)
        r = {'summary': s, 'written': False, 'reason': ''}
        if s['own_long'] == 0:
            r['reason'] = 'the own encoder can emit no long form for any instruction of this kernel (no instruction passes the checks at a length with precedent)'
            res[name] = r
            log('%-22s no long form: twin not written' % name)
            continue
        rec = prove(k, tw, interp=interp)
        r['proofs'] = rec
        if not rec['ok']:
            r['reason'] = 'proof failed: ' + ', '.join('proof%d' % i for i in (1, 2, 3, 4) if not rec['proof%d' % i]['ok'])
            log('%-22s PROOF FAILED %s' % (name, r['reason']))
        else:
            if write:
                write_twin(k, tw, rec, root)
            r['written'] = True
            log('%-22s own-long %4d own-same %4d black box %4d  size %5d -> %5d' % (name, s['own_long'], s['own_same'], s['black_box'], s['size_black_box'], s['size_twin']))
        res[name] = r
    return res


def load_twin(base: str) -> Optional[Twin]:
    """the twin files of a kernel as a Twin (None when X.own.bin is absent): bytes from X.own.bin, per-instruction records from X.own.bytes.json, listing recomputed from the record"""
    if not os.path.exists(base + '.own.bin'):
        return None
    data = open(base + '.own.bin', 'rb').read()
    js = json.load(open(base + '.own.bytes.json'))
    k = load_kernel(base)
    nop = js['alignment_nop_inserted']
    lines = k['listing'].splitlines()
    if nop:
        pos = max(i for i, ln in enumerate(lines) if re.match(r'^op706\b', ln.split(';')[0].strip()))
        lines[pos:pos] = [observation.NOP_LINE + '  ; alignment nop (tools/agx3c/asm/twin.py): the end must start at a multiple of 4']
    return Twin(data, js['instructions'], '\n'.join(lines) + '\n', nop)


# ---------------------------------------------------------------------- README section

SECTION_TITLE = 'Twin bytes (own encoder)'


def readme_section(root: str, set_name: str = 'k6') -> str:
    import collections
    bases = kernels_of(root)
    ks = [load_kernel(b) for b in bases]
    ch = choose_all(ks)
    rows, long_ids, fallback_reasons = [], collections.Counter(), collections.Counter()
    written, absent = [], []
    tot = collections.Counter()
    for k in ks:
        name = os.path.relpath(k['base'], root)
        tw = build(k, ch)
        s = summary(k, tw)
        has = os.path.exists(k['base'] + '.own.bin')
        if has:
            js = json.load(open(k['base'] + '.own.bytes.json'))
            assert js['bytes_sha256'] == hashlib.sha256(open(k['base'] + '.own.bin', 'rb').read()).hexdigest()
            s = {'instructions': len(k['items']), 'own_long': sum(1 for e in js['instructions'] if e['form'] == 'own-long'),
                 'own_same': sum(1 for e in js['instructions'] if e['form'] == 'own-same'), 'size_black_box': js['black_box_bytes_length'], 'size_twin': js['bytes_length']}
            s['black_box'] = s['instructions'] - s['own_long'] - s['own_same']
            for e in js['instructions']:
                if e['form'] == 'own-long':
                    long_ids[(e['op'], e['length'], e['black_box_length'])] += 1
            written.append(name)
        else:
            absent.append(name)
            tot['absent'] += 1
        for it in k['items']:
            if not it.jump:
                c = ch[(it.op, it.toks, it.bb_hex)]
                if c.kind == BB:
                    fallback_reasons[(it.op, re.sub(r'\d+', 'N', c.why)[:110])] += 1
        nol = sum(1 for it in k['items'] if not it.jump and P.classify(P.Ins(it.op, it.toks, len(it.bb_hex) // 2)).verdict == 'other length')
        s['other_length_in_control'] = nol
        if has:
            c3 = js['proofs']['proof3']['control_x_bin']
            s['bytes_path'] = 'twin and control decoded by our decoders: expected words' if c3['bytes'] == c3['seeds'] and not c3['bytes_cannot_decode'] else 'our decoders misread the control too'
        rows.append((name, has, s))
        for key in ('instructions', 'own_long', 'own_same', 'black_box'):
            tot[key] += s[key] if has else 0
    L = ['', '## %s' % SECTION_TITLE, '',
         'Added 2026-11-21 (agxgen, tools/agx3c/asm/twin.py; maintainer decision: long forms from our own encoder are allowed for kernels that go to hardware, WITH a control). '
         'Nothing here has run on hardware.', '',
         '**Naming rule.** Next to `X.bin` / `X.hex` / `X.bytes.json` (black box = CONTROL) a kernel has `X.own.bin` / `X.own.hex` / `X.own.bytes.json` (own encoder = TEST), with the same `X.json` '
         '(dispatch, kernel-table config, inputs, expected words) and the same listing `X.agx3s`. Run both in one boot: if every pair agrees, long forms are accepted. No `X.own.*` file = no twin '
         '(the table below says why). Nothing in the black-box files was changed.', '',
         '**What differs.** The twin is MIXED, instruction by instruction (`X.own.bytes.json`, per instruction: offset, length, `source` = "%s" or "black box", `form`, sha256, hex, black-box length):' % OWN, '',
         '* `own-long`: the black box\'s (shortest) length has no precedent in the passed kernel table for this (id, operand kinds) (`other length` in `X.precedent.tsv`); our encoder (table version 2, ONLY ids with zero mismatches in verify.tsv, '
         'table only, the forms file is not consulted) encodes the same operands at a length the table kernels DO have, and the instruction read back by the black box `dis` is an exact entry of the precedent database at that length;',
         '* `own-same`: the black box\'s length has exact precedent, the id is zero-mismatch and our bytes at that length are identical to the black box\'s (listed for completeness: same bytes);',
         '* `black box`: everything else, bytes unchanged: jumps (op478 / op482: re-assembled by the black box with the displacement of the twin\'s layout, given as an immediate), ids outside the gate (op12297, op12290, '
         'op13555, op17333, op615, op11169, ...), operands the table refuses (source registers outside its need rows: op14496, op17880, op443 in most kernels), forms whose long form has no exact precedent either (other modifier / no precedent), the alignment nop.', '',
         'Because lengths change, every jump displacement and the nop before `end` (docs/BYTES.md section 3: one 2-byte nop iff `end` would start at 2 mod 4) are recomputed over the final lengths; the twin may have a nop where the control has none and the reverse.', '',
         '**Proofs (all four hold for every twin written; recorded in `X.own.bytes.json` under `proofs`, recomputed by `tests/test_twin.py` from the files).** '
         '(1) the black box `dis` of the whole twin gives the listing\'s instruction sequence (ids, operands) and the jump targets as instruction indices (layout read from `dis`, not from our bookkeeping); '
         '(2) every own-encoded instruction read back by `dis` has (id, operand kinds, length, modifiers, wait / token fields) as an exact entry of the precedent database; '
         '(3) the interpreter runs the twin bytes on every seed of `X.json` and gives the expected words: the black box\'s reading of the twin as a program on all seeds (mandatory); our own decoders\' program (`bytes` path) on all seeds wherever it also reads the CONTROL bytes correctly '
         '(where it misreads the black-box bytes too, e.g. wrong source registers, the result is recorded in the json but cannot decide); the interpreter\'s own stream decoder is recorded only; '
         '(4) the `dis` text of every own-encoded instruction, assembled again by the black box, gives the control\'s bytes for that instruction (the short form: same semantics).', '',
         '**Limits.** (a) Hardware verdicts of the long forms are unknown: that is what the pair run measures. (b) The own encoder is the table of the analysis, used only for gated ids; a long form it produces is checked against the table kernels '
         '(proof 2) and against the black box (proof 4), not against Apple\'s emitter. (c) Where our own decoders misread the control they say nothing about the twin (see 3). '
         '(d) Instructions with `other modifier` / no precedent in the control stay what they are in the twin (the twin does not make them proven). (e) Kernels in which our encoder can emit no long form at all have no twin: the control is all there is.', '',
         '| kernel | instructions | own-encoded long | own-encoded same length | black-box fallback | size control (bytes) | size twin (bytes) | twin |', '|---|---|---|---|---|---|---|---|']
    for name, has, s in rows:
        if has:
            L.append('| %s | %d | %d | %d | %d | %d | %d | `%s.own.bin` |' % (name, s['instructions'], s['own_long'], s['own_same'], s['black_box'], s['size_black_box'], s['size_twin'], name))
        else:
            L.append('| %s | %d | %d | %d | %d | %d | - | twin not written: %s |' % (name, s['instructions'], s['own_long'], s['own_same'], s['black_box'], s['size_black_box'],
                     'no instruction of the control lacks precedent at its length' if not s['other_length_in_control'] else '%d instructions lack precedent at their length, none has an encodable long form' % s['other_length_in_control']))
    nmis = sum(1 for _n, h, s in rows if h and s['bytes_path'].startswith('our decoders misread'))
    L += ['', 'Our own decoders\' program (`bytes` path) reads the control X.bin correctly (expected words, all seeds) in %d of the %d kernels that have a twin; in the other %d it misreads the CONTROL as well (docs/BYTES.md 4b), so there it is recorded in `X.own.bytes.json` but cannot decide.' % (len(written) - nmis, len(written), nmis),
         '', 'Totals over the %d twins written: %d instructions, %d own-encoded long, %d own-encoded same length, %d black-box fallback.' % (len(written), tot['instructions'], tot['own_long'], tot['own_same'], tot['black_box']), '']
    if absent:
        L += ['Twin not written (%d kernels): %s. Reason per kernel in the last column of the table (the own encoder can emit no long form for any instruction: the `other length` instructions are in ids outside the gate or have operands the table refuses; or the control has none).' % (len(absent), ', '.join(absent)), '']
    L += ['Own-encoded long forms by id (id, twin length, control length: count): ' + ', '.join('op%d %d<-%d: %d' % (i, a, b, n) for (i, a, b), n in sorted(long_ids.items())), '',
          'Why instructions stayed black-box (id: reason, count; the most frequent): ' + '; '.join('op%d %s (%d)' % (i, r, n) for (i, r), n in fallback_reasons.most_common(8)), '']
    return '\n'.join(L)


def append_readme(root: str):
    p = os.path.join(root, 'README.md')
    t = open(p).read()
    if ('## %s' % SECTION_TITLE) in t:
        t = t[:t.index('\n## %s' % SECTION_TITLE)].rstrip('\n') + '\n'
    open(p, 'w').write(t + readme_section(root) + '\n')
