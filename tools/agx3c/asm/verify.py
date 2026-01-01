# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Verification of the black box's bytes, independent of the tool's own word.

(a) roundtrip: dis(asm(listing)) gives back the listing's instructions (ids and operands; label operands as the displacement that was given): blackbox.roundtrip.
(b) the bytes run in OUR interpreter through OUR decoder and give the words of (1) the listing's text path (interp/textasm.py) and (2) the json's expected words.
    Decoders: `own` = enc/decode.py (table-driven stream decode), `interp` = the interpreter's learned decoder (interp/decoder.py); the second is a cross-check, it is known to
    mis-decode some bytes that the table decodes (reported, not hidden).
"""
import json
import os
from typing import Dict, List, Optional

from . import blackbox as B
from . import kernelbytes as observation


def kernel_json(path: str) -> Optional[dict]:
    p = path[:-len('.agx3s')] + '.json'
    return json.load(open(p)) if os.path.exists(p) else None


def seed_cases(d: dict):
    """-> [(label, inp words, expected words, xin {slot: words})] for the seeds the json carries (the top-level inp / expw when there are no seeds: the probes)"""
    if d.get('seeds'):
        return [('seed%d' % s['seed'], s['inp'], s['expw'], {int(k): v for k, v in s.get('xin', {}).items()}) for s in d['seeds']]
    return [('inp', d['inp'], d['expw'], {})]


def seed_raw(d: dict) -> list:
    """per seed_cases() entry: the raw pointer-table slots {slot: 64-bit value} (S6; {} when there are none)"""
    if d.get('seeds'):
        return [{int(a): b for a, b in s.get('raw', {}).items()} for s in d['seeds']]
    return [{}]


def make_kernel(d: dict, inp, expw, xin, raw=None):
    from tools.agx3c.interp import ktab
    c = d['cfg']
    cfg = ktab.Cfg(grid=tuple(c['grid']), local=tuple(c['local']), tgmem=c.get('tgmem', 0), nbuf=c['nbuf'], nin=c['nin'], nout=c['nout'],
                   slot_off={int(k): v for k, v in c.get('slot_off', {}).items()}, xin=xin, tgslot=c.get('tgslot', 0),
                   init=list(c.get('init', [])), ninit=len(c.get('init', [])), frame=c.get('frame', 0), rawmask=c.get('rawmask', 0), raw=dict(raw or {}))
    return ktab.Kernel(0, d['name'], 0, d.get('fk', 0), b'', inp, expw, cfg)


def run_prog(prog, d, inp, expw, xin, nwords: int, raw=None):
    """-> ('ok', words[:nwords]) or ('exc', class name, message)"""
    from tools.agx3c.interp import runner
    try:
        _m, out = runner.run_kernel(make_kernel(d, inp, expw, xin, raw), strict=False, prog=prog)
        return ('ok', list(out[:nwords]))
    except Exception as e:                    # noqa: BLE001  the interpreter's own exception classes are reported by name
        return ('exc', type(e).__name__, str(e)[:120])


def _canon(op, tokens):
    return (op, B.canon_operands(tokens))


def bytes_program(data: bytes, offsets: List[int], lengths: List[int]):
    """bytes -> (interpreter program, per-instruction source list). Instruction boundaries come from the black box's layout. Per instruction two OUR decoders are asked:
    A = enc/decode.py (table; all candidates, ranked), I = the interpreter's learned decoder on that chunk. The bytes alone do not always fix the instruction (layout families and
    alias operand codes: the table cannot tell them apart), so the decoders vote: when I's reading is one of A's candidates it wins (`vote`), else A's best candidate (`own`),
    else I's reading (`interp`), else the instruction is `undecoded` and no program is built."""
    from tools.agx3c.enc.decode import default_decoder
    from tools.agx3c.interp import decoder as ID
    from tools.agx3c.interp.insn import Insn, parse_operand, fmt_operand
    d = default_decoder()
    prog, src = [], []
    for off, ln in zip(offsets, lengths):
        chunk = bytes(data[off:off + ln])
        cands = d.decode_at(chunk, 0, ln)
        try:
            i = ID.decode_one(chunk, 0)
            ir = i if (i.length == ln and '?' not in i.text()) else None
        except Exception:                     # noqa: BLE001
            ir = None
        pick, how = None, None
        if ir is not None:
            ik = _canon(ir.op, [fmt_operand(o) for o in ir.ops])
            for c in cands:
                if _canon(c.op, c.operands) == ik:
                    pick, how = c, 'vote'
                    break
        if pick is None and cands:
            pick, how = cands[0], 'own'
        if pick is not None:
            prog.append(Insn(pick.op, [parse_operand(t) for t in pick.operands], ln, off, chunk))
        elif ir is not None:
            prog.append(Insn(ir.op, ir.ops, ln, off, chunk))
            how = 'interp'
        else:
            prog.append(None)
            how = 'undecoded'
        src.append(how)
    return (None if None in prog else prog), src


def dis_program(data: bytes, offsets: List[int], lengths: List[int]):
    """the black box's own reading of the bytes as an interpreter program (byte offsets, like the decoders' programs): shows whether the interpreter runs the tool's text"""
    from tools.agx3c.interp.insn import Insn, parse_operand
    out = []
    for dl, off, ln in zip(B.tool_dis(data), offsets, lengths):
        out.append(Insn(dl.op, [parse_operand(t) for t in dl.operands], ln, off, bytes(data[off:off + ln])))
    return out


def programs(listing_text: str, data: bytes, offsets: List[int], lengths: List[int]):
    """-> ({path name: program or Exception}, sources): text = the listing as the compiler wrote it, bytes = bytes_program (our decoders), dis = the tool's dis reading as a program
    (not independent of the tool), interp = the interpreter's stream decoder on the whole code"""
    from tools.agx3c.interp import textasm, decoder
    out = {'text': textasm.load(listing_text)}
    bp, src = bytes_program(data, offsets, lengths)
    out['bytes'] = bp if bp is not None else RuntimeError('undecoded instructions: %d' % src.count('undecoded'))
    try:
        out['dis'] = dis_program(data, offsets, lengths)
    except Exception as e:                    # noqa: BLE001
        out['dis'] = e
    try:
        out['interp'] = decoder.decode(data)
    except Exception as e:                    # noqa: BLE001
        out['interp'] = e
    return out, src


def verify_listing(path: str) -> dict:
    """-> {'name', 'roundtrip_bad', 'cases': [{'label', 'text', 'own', 'interp', 'expected'} -> 'same' | 'differs' | exception text], 'own_equal_text', ...}"""
    text = open(path).read()
    rec = observation.bytes_record(path)
    res = {'name': rec['json']['listing'], 'roundtrip_bad': B.roundtrip(rec['listing_aligned']), 'bytes': len(rec['data'])}
    d = kernel_json(path)
    res['cases'] = []
    if d is None:
        return res
    a = B.assemble_ex(rec['listing_aligned'])
    progs, src = programs(text, rec['data'], a.offsets, a.lengths)
    res['decode_sources'] = {k: src.count(k) for k in ('vote', 'own', 'interp', 'undecoded')}
    for (label, inp, expw, xin), raw in zip(seed_cases(d), seed_raw(d)):
        n = len(expw)
        outs = {k: (run_prog(p, d, inp, expw, xin, n, raw) if not isinstance(p, Exception) else ('exc', type(p).__name__, str(p)[:120])) for k, p in progs.items()}
        case = {'label': label, 'text_equals_expected': outs['text'] == ('ok', list(expw))}
        for k in ('bytes', 'dis', 'interp'):
            case[k + '_equals_text'] = outs[k] == outs['text']
            case[k + '_equals_expected'] = outs[k] == ('ok', list(expw))
        case['outs'] = {k: (v if v[0] == 'exc' else ('ok',)) for k, v in outs.items()}
        res['cases'].append(case)
    return res


def reading_report(data: bytes, offsets: List[int], lengths: List[int]) -> List[dict]:
    """per instruction: how OUR decoders read the bytes, checked against the tool: `same` (id and operands equal the tool's dis), `alias` (other text, but the tool assembles
    our text to the same bytes: the bytes cannot tell the two readings apart), `wrong` (the tool assembles our text to other bytes, or refuses it), `undecoded`.
    source = vote | own | interp | undecoded as in bytes_program"""
    from tools.agx3c.interp.insn import fmt_operand
    from .ktabcheck import asm_lines
    prog, src = bytes_program(data, offsets, lengths)
    # bytes_program gives None for the whole program when one instruction is undecoded: rebuild per instruction
    items = []
    from tools.agx3c.enc.decode import default_decoder
    dis = B.tool_dis(data)
    lines = {}
    per = []
    if prog is None:
        # decode again instruction by instruction to see which ones are readable
        for k, (off, ln) in enumerate(zip(offsets, lengths)):
            p1, s1 = bytes_program(data[off:off + ln], [0], [ln])
            per.append((p1[0] if p1 else None, s1[0]))
    else:
        per = list(zip(prog, src))
    for k, (ins, how) in enumerate(per):
        if ins is None:
            items.append({'index': k, 'source': how, 'class': 'undecoded', 'dis': dis[k].text, 'reading': ''})
            continue
        line = 'op%d %s' % (ins.op, ', '.join(fmt_operand(o) for o in ins.ops)) if ins.ops else 'op%d' % ins.op
        lines[k] = line
        items.append({'index': k, 'source': how, 'class': None, 'dis': dis[k].text, 'reading': line})
    res = asm_lines(list(lines.values()))
    for it in items:
        if it['class'] is not None:
            continue
        k = it['index']
        d = dis[k]
        mine = it['reading']
        m = mine.split(None, 1)
        same = (int(m[0][2:]), B.canon_operands([t.strip() for t in m[1].split(',')] if len(m) > 1 else [])) == (d.op, B.canon_operands(d.operands))
        got, _err = res[mine]
        chunk = data[offsets[k]:offsets[k] + lengths[k]]
        it['class'] = 'same' if same else 'alias' if got == chunk else 'wrong'
    return items
