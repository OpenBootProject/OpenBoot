# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""ONE strict precedent database and checker (fix pass 1, finding A of the independent review).

Source of the database: the kernels of the hardware kernel table (win/gpu/agxkmd/core/agx_ktab_data.h, our own data) whose verdict in tests/data/hw_verdicts.json is PASS or
RETRY_PASS (never a kernel with only failing verdicts), disassembled by the BLACK BOX `dis` (asm/blackbox.py: bytes in, text out). Our own decoder (interp/decoder.py) is not used.
Kernels that also have a failing verdict in the table history are marked `mixed` (the table was regenerated after FAIL / HANG runs, hardware fact: whether the PASS belongs to
today's bytes is not known); they are in the database (the review used them too), and a precedent is reported with a non-mixed kernel when one exists.

An instruction (as disassembled from the bytes the hardware will see) has the KEY
    (id, operand kinds, ENCODED LENGTH, per operand position: the value of every `#` operand that is a modifier / last-use field, a semantic immediate or a flags word)
where the kinds are R, RL / RH (half), Rx2 / Rx4 (tuples), U/<n>, SR, FLAG, FLAGTRUE and `#`. The operand roles come from the encoder table (enc/data, role names `mod`, `imm`, `flags`
of the fields `oN.<role>`), the wait part of a flags word is compared separately (token number in bits 20..23, wait bits 24..31, bit 37), and immediates that are DATA (ldimm values, ALU
constants, jump displacements: `FREE`, or at least FREE_N distinct values in hardware) are not compared.

Verdicts per instruction (`classify`):
    exact precedent            a passed kernel has the id, the kinds, the length, and every compared position has a value seen at that position
    other length               a passed kernel has the id and kinds but never this encoded length
    other modifier             length ok, but a modifier / last-use field (or a wait / token field) has a value never seen at that position
    other immediate            length and modifiers ok, but a semantic immediate / flags base has a value never seen at that position
    no precedent               no passed kernel has this id with these kinds
Priority when several apply: no precedent > other length > other modifier > other immediate.

Second tier (E20 / step 2): `replay precedent by analysis result (E19.x, kernel name, offset)`. tests/data/replay_precedent.json holds one entry per answered form, each citing the answer
(the open-questions list); a form moves from `other length` / `other modifier` / `no precedent` to `replay precedent` only when the answer states exactly that form (id, operand shape, length;
a modifier statement carries the instruction text). We may not disassemble the replays ourselves: the entries are what the answer says, nothing is read from replay code here.

    python3 -m tools.agx3c.asm.precedent build       # (re)write tests/data/precedent_db.json from the black box
    python3 -m tools.agx3c.asm.precedent check X.bytes.json | X.bin ...
"""
import collections
import json
import os
import re
import sys
from typing import Dict, List, NamedTuple, Optional, Tuple

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', '..'))
from tools.agx3c.asm import blackbox as B  # noqa: E402

DB_PATH = os.path.join(HERE, '..', 'tests', 'data', 'precedent_db.json')
VERDICTS = os.path.join(HERE, '..', 'tests', 'data', 'hw_verdicts.json')
M64 = (1 << 64) - 1
WAITMASK = 0xfff00000 | (1 << 37)            # token number (20..23), wait bits (24..31), bit 37 of a flags word
FREE_N = 8                                    # a position with at least this many distinct values in hardware is data
CAP = 64
VERDICT_NAMES = ('exact precedent', 'other length', 'other modifier', 'other immediate', 'no precedent')
VERDICT_REPLAY = 'replay precedent'          # second tier: the form is not in the passed KERNEL-TABLE kernels but an analysis result names it in hardware-passed replay kernels (data/replay_precedent.json)
REPLAY_PATH = os.path.join(HERE, '..', 'tests', 'data', 'replay_precedent.json')

# positions whose immediate is DATA (not compared), by (id, position); position None = every position
FREE = {
    (478, None), (482, None), (466, None),                 # jump displacements, control words
    (12715, 2),                                            # ldimm value
    (13555, 7), (13519, 7), (13564, 7), (13582, 7), (13573, 7), (17333, 7), (17297, 7), (17342, 7), (17360, 7), (17351, 7), (13237, 7), (14209, 7),     # byte offset of a memory access
    (13231, 6), (14203, 6),                                # the same in the 8-operand threadgroup form
}
# `imm`-role positions that are SEMANTIC even when hardware shows many values (compared by set): (id, position)
SEMANTIC = set()


class Ins(NamedTuple):
    op: int
    toks: Tuple[str, ...]
    length: int
    offset: int = 0


def kind(t: str) -> str:
    t = t.strip()
    if t.startswith('#') or t.startswith('@'):
        return '#'
    if t.startswith('SR_'):
        return 'SR'
    if t == 'FLAGTRUE':
        return 'FLAGTRUE'
    if t.startswith('FLAG'):
        return 'FLAG'
    if t.startswith('U'):
        return 'U/' + t.split('/')[1] if '/' in t else 'U'
    m = re.match(r'R\d+((?:_R\d+)*)([LH]?)$', t)
    if m:
        n = t.count('_') + 1
        return 'Rx%d' % n if n > 1 else 'R' + m.group(2)
    return '?' + t


def kinds(toks) -> Tuple[str, ...]:
    return tuple(kind(t) for t in toks)


def ival(t: str) -> int:
    return int(t.strip()[1:], 0) & M64


# ---------------------------------------------------------------------- operand roles from the encoder table

_ROLES = None


def roles() -> Dict[Tuple[int, int, int], str]:
    """(id, encoded length, operand position) -> 'mod' | 'imm' | 'flags' (the roles of the table variant of that length); (id, None, position): first role seen for the id"""
    global _ROLES
    if _ROLES is None:
        from tools.agx3c.enc import table as T
        r = {}
        flg = set()
        for ln in open(T.TSV):
            f = ln.rstrip('\n').split('\t')
            if len(f) < 5 or not f[0].isdigit():
                continue
            m = re.match(r'o(\d+)\.(mod|imm|flags)(?:\.(\d+)_(\d+))?\b', f[4])
            if m:
                k3 = (int(f[0]), int(f[3]), int(m.group(1)))
                r.setdefault(k3, m.group(2))
                r.setdefault((k3[0], None, k3[2]), m.group(2))
                if m.group(3) and 20 <= int(m.group(3)) <= 31:        # a field in the token / wait bits: the operand is a flags word whatever the table calls it
                    flg.add(k3)
        for k3 in flg:
            r[k3] = 'flags'
            r[(k3[0], None, k3[2])] = r[(k3[0], None, k3[2])] if r[(k3[0], None, k3[2])] == 'flags' else r[(k3[0], None, k3[2])]
        _ROLES = r
    return _ROLES


def role(op: int, pos: int, length: Optional[int] = None) -> Optional[str]:
    r = roles().get((op, length, pos)) or roles().get((op, None, pos))
    if r == 'imm' and ((op, pos) in FREE or (op, None) in FREE):
        return None
    if r == 'flags' and (op, None) in FREE:
        return None
    return r


# 602 carries its wait word in operand 0 (role `imm` in the table)
WAIT_POS = {602: 0}


def split_wait(op: int, pos: int, v: int) -> Tuple[int, int]:
    """-> (base, wait part) of a flags word"""
    return v & ~WAITMASK, v & WAITMASK


def is_flags_pos(op: int, pos: int, length: Optional[int] = None) -> bool:
    return role(op, pos, length) == 'flags' or WAIT_POS.get(op) == pos


# ---------------------------------------------------------------------- the database

def passed_kernels():
    """-> [(name, code, mixed)] of the kernel table kernels with a PASS or RETRY_PASS verdict"""
    from tools.agx3c.interp import ktab
    v = json.load(open(VERDICTS))
    out = []
    for k in ktab.load():
        d = v.get(k.name, {})
        if d.get('PASS') or d.get('RETRY_PASS'):
            out.append((k.name, k.code, any(x not in ('PASS', 'RETRY_PASS') for x in d)))
    return out


def dis_instructions(code: bytes) -> List[Ins]:
    d = B.tool_dis(code)
    res = []
    for i, x in enumerate(d):
        end = d[i + 1].offset if i + 1 < len(d) else len(code)
        if x.op is None:
            raise B.BlackBoxError('undecodable at %d' % x.offset)
        res.append(Ins(x.op, x.operands, end - x.offset, x.offset))
    return res


def value_key(op: int, pos: int, v: int, length: Optional[int] = None) -> Tuple[str, int]:
    """-> (class, compared value) of an immediate at a position; class 'mod' | 'sem' | 'flags' | 'free'"""
    if is_flags_pos(op, pos, length):
        return 'flags', split_wait(op, pos, v)[0]
    r = role(op, pos, length)
    if r == 'mod':
        return 'mod', v
    if r == 'imm' and (op, pos) in SEMANTIC:
        return 'sem', v
    if r == 'imm':
        return 'imm', v          # decided against the hardware value count in the database (FREE_N)
    return 'free', v


def build_db() -> dict:
    forms = {}
    waits = collections.defaultdict(lambda: {'bits': {}, 'n': 0})
    kernels = {}
    for name, code, mixed in passed_kernels():
        ins = dis_instructions(code)
        kernels[name] = {'mixed': mixed, 'instructions': len(ins), 'bytes': len(code)}
        for x in ins:
            ks = kinds(x.toks)
            f = forms.setdefault('%d|%s' % (x.op, ' '.join(ks)), {})
            L = f.setdefault(str(x.length), {'kernels': [], 'pos': {}, 'joint': {}})
            if name not in L['kernels'] and len(L['kernels']) < 12:
                L['kernels'].append(name)
            joint = []
            for p, t in enumerate(x.toks):
                if ks[p] != '#':
                    continue
                v = ival(t)
                cls, cv = value_key(x.op, p, v, x.length)
                if cls == 'free':
                    continue
                s = L['pos'].setdefault(str(p), {'cls': cls, 'vals': {}})
                if len(s['vals']) < 4 * CAP and ('%#x' % cv) not in s['vals']:
                    s['vals']['%#x' % cv] = name
                joint.append('%d=%#x' % (p, cv))
                if cls == 'flags':
                    w = split_wait(x.op, p, v)[1]
                    wd = waits[str(x.op)]
                    wd['n'] += 1
                    tok = (w >> 20) & 0xf
                    for b in range(24, 32):
                        if w >> b & 1:
                            wd['bits'].setdefault('w%d' % (b - 23), name)
                    if w >> 37 & 1:
                        wd['bits'].setdefault('b37', name)
                    if tok:
                        wd['bits'].setdefault('t%d' % tok, name)
            j = ','.join(joint)
            if j not in L['joint'] and len(L['joint']) < 400:
                L['joint'][j] = name
    return {'version': 1, 'source': 'black box dis of the PASS / RETRY_PASS kernels of agx_ktab_data.h', 'kernels': kernels, 'forms': forms, 'waits': waits}


_DB = None


def load_db(path: str = DB_PATH) -> dict:
    global _DB
    if _DB is None or path != DB_PATH:
        d = json.load(open(path))
        if path == DB_PATH:
            _DB = d
        else:
            return d
    return _DB


def wait_names(w: int) -> List[str]:
    out = []
    tok = (w >> 20) & 0xf
    if tok:
        out.append('t%d' % tok)
    for b in range(24, 32):
        if w >> b & 1:
            out.append('w%d' % (b - 23))
    if w >> 37 & 1:
        out.append('b37')
    return out


def _best(db, names):
    for n in names:
        if not db['kernels'].get(n, {}).get('mixed'):
            return n
    return names[0] if names else ''


def _pos_tables(f: dict, length: int) -> dict:
    """the per-position value tables of the (id, kinds) form at this length; at a length that no passed kernel has: the union over the lengths there are (so that modifier / immediate
    findings are still reported for an instruction whose length has no precedent)"""
    if str(length) in f:
        return f[str(length)]['pos']
    u = {}
    for L in f.values():
        for p, t in L['pos'].items():
            e = u.setdefault(p, {'cls': t['cls'], 'vals': {}})
            e['vals'].update(t['vals'])
    return u


def issues_of(ins: Ins, f: dict, db: dict) -> Tuple[List[str], List[str], List[Optional[str]]]:
    """-> (modifier / wait findings, immediate findings, names of kernels that show the compared values)"""
    ks = kinds(ins.toks)
    pos = _pos_tables(f, ins.length)
    bad_mod, bad_imm, seen = [], [], []
    for p, t in enumerate(ins.toks):
        if ks[p] != '#':
            continue
        v = ival(t)
        cls, cv = value_key(ins.op, p, v, ins.length)
        if cls == 'free':
            continue
        s = pos.get(str(p))
        if cls == 'imm':
            if s is None or len(s['vals']) >= FREE_N:
                continue                       # data
            cls = 'sem'
        vals = s['vals'] if s else {}
        if cls == 'flags' and len(vals) >= FREE_N * 4:
            pass
        elif ('%#x' % cv) not in vals:
            (bad_mod if cls == 'mod' else bad_imm).append('pos%d %#x not in {%s}' % (p, cv, ','.join(sorted(vals, key=lambda x: int(x, 16))[:8])))
        else:
            seen.append(vals.get('%#x' % cv))
        if cls == 'flags':
            w = split_wait(ins.op, p, v)[1]
            wd = db['waits'].get(str(ins.op), {'bits': {}})
            miss = [n for n in wait_names(w) if n not in wd['bits']]
            if miss:
                anywhere = [n for n in miss if any(n in d['bits'] for d in db['waits'].values())]
                bad_mod.append('pos%d wait/token field %s never seen on op%d (seen: %s)%s' % (p, ','.join(miss), ins.op, ','.join(sorted(wd['bits'])) or 'none',
                                                                                          '; seen on other ids: %s' % ','.join(anywhere) if anywhere else ''))
    return bad_mod, bad_imm, seen


class Verdict(NamedTuple):
    verdict: str
    detail: str
    kernel: str
    also_modifier: bool = False         # a modifier / wait finding exists whatever the primary verdict is
    also_immediate: bool = False


_REPLAY = None
_AUG = {}


def load_replay(path: str = REPLAY_PATH) -> dict:
    global _REPLAY
    if path != REPLAY_PATH:
        return json.load(open(path))
    if _REPLAY is None:
        _REPLAY = json.load(open(path))
    return _REPLAY


def entry_name(e: dict) -> str:
    return 'replay:%s:%s%s' % (e['answer'], e.get('kernel') or 'kernel-not-named', ('@%s' % e['offset']) if e.get('offset') is not None else '')


def entry_text(e: dict) -> str:
    return 'replay precedent by analysis result (%s, %s, %s)' % (e['answer'], e.get('kernel') or 'kernel not named', e['offset'] if e.get('offset') is not None else 'offset not given')


def entry_key(e: dict) -> str:
    if e.get('text'):
        m = re.match(r'op(\d+)\s*(.*)$', e['text'].strip())
        toks = tuple(t.strip() for t in m.group(2).split(',')) if m.group(2).strip() else ()
        return '%d|%s' % (int(m.group(1)), ' '.join(kinds(toks)))
    return '%d|%s' % (e['id'], ' '.join(e['kinds']))


def augmented_db(db: dict = None, replay: dict = None) -> dict:
    """tier-1 database + the replay entries (names 'replay:<answer>:<kernel>@<offset>'); a copy, the tier-1 data is never changed"""
    base = db or load_db()
    rp = replay or load_replay()
    ck = (id(base), id(rp))
    if ck in _AUG:
        return _AUG[ck]
    import copy
    d = copy.deepcopy(base)
    d['waits'] = {k: dict(v, bits=dict(v['bits'])) for k, v in d['waits'].items()}
    for e in rp['entries']:
        if not e.get('promote', True):
            continue
        name = entry_name(e)
        key = entry_key(e)
        op = int(key.split('|')[0])
        f = d['forms'].setdefault(key, {})
        toks = None
        if e.get('text'):
            toks = tuple(t.strip() for t in re.match(r'op\d+\s*(.*)$', e['text'].strip()).group(1).split(',') if t.strip())
        lengths = [e['length']] if e.get('length') else [int(x) for x in f]
        for L in lengths:
            Lf = f.setdefault(str(L), {'kernels': [], 'pos': {}, 'joint': {}})
            if name not in Lf['kernels']:
                Lf['kernels'].append(name)
            if toks is not None:
                ks = kinds(toks)
                for p_, t in enumerate(toks):
                    if ks[p_] != '#':
                        continue
                    v = ival(t)
                    cls, cv = value_key(op, p_, v, L)
                    if cls == 'free':
                        continue
                    Lf['pos'].setdefault(str(p_), {'cls': cls, 'vals': {}})['vals'].setdefault('%#x' % cv, name)
                    if cls == 'flags':
                        w = split_wait(op, p_, v)[1]
                        wd = d['waits'].setdefault(str(op), {'bits': {}, 'n': 0})
                        for n in wait_names(w):
                            wd['bits'].setdefault(n, name)
            elif e.get('length'):
                # the answer states id, operand shape and length only: modifier / immediate values are the ones the passed kernel table shows for the same shape at any length
                for other, Lo in f.items():
                    if other == str(L):
                        continue
                    for p_, t in Lo['pos'].items():
                        tt = Lf['pos'].setdefault(p_, {'cls': t['cls'], 'vals': {}})
                        for val, nm in t['vals'].items():
                            tt['vals'].setdefault(val, nm)
    _AUG[ck] = d
    return d


def classify(ins: Ins, db: dict = None, replay: bool = False) -> Verdict:
    """tier 1 (the passed kernel-table kernels) and, with replay=True, tier 2: a form that is not exact in tier 1 but exact once the replay entries of the analysis results are added gets the verdict
    `replay precedent` (kernel = the citation). The tier-1 verdict is returned unchanged whenever it is `exact precedent`."""
    v = _classify(ins, db)
    if not replay or v.verdict == 'exact precedent':
        return v
    v2 = _classify(ins, augmented_db(db))
    if v2.verdict != 'exact precedent':
        return v
    key = '%d|%s' % (ins.op, ' '.join(kinds(ins.toks)))
    cites = [e for e in load_replay()['entries'] if e.get('promote', True) and entry_key(e) == key and (not e.get('length') or e['length'] == ins.length)]
    return Verdict(VERDICT_REPLAY, '; '.join(sorted({entry_text(e) for e in cites})) or 'replay entries', v2.kernel, v.also_modifier, v.also_immediate)


def _classify(ins: Ins, db: dict = None) -> Verdict:
    db = db or load_db()
    ks = kinds(ins.toks)
    key = '%d|%s' % (ins.op, ' '.join(ks))
    f = db['forms'].get(key)
    if f is None:
        others = [k for k in db['forms'] if k.startswith('%d|' % ins.op)]
        if others:
            return Verdict('no precedent', 'id seen only with other operand kinds: %s' % '; '.join(o.split('|', 1)[1] for o in others[:3]),
                           _best(db, db['forms'][others[0]][next(iter(db['forms'][others[0]]))]['kernels']))
        return Verdict('no precedent', 'id %d in no passed kernel' % ins.op, '')
    bad_mod, bad_imm, seen_pos = issues_of(ins, f, db)
    am, ai = bool(bad_mod), bool(bad_imm)
    extra = ('; ' + '; '.join(bad_mod + bad_imm)) if (bad_mod or bad_imm) else ''
    L = f.get(str(ins.length))
    if L is None:
        ls = sorted(int(x) for x in f)
        return Verdict('other length', 'hardware lengths %s, this %d%s' % (','.join(map(str, ls)), ins.length, extra), _best(db, f[str(ls[0])]['kernels']), am, ai)
    if bad_mod:
        return Verdict('other modifier', '; '.join(bad_mod + bad_imm), _best(db, L['kernels']), am, ai)
    if bad_imm:
        return Verdict('other immediate', '; '.join(bad_imm), _best(db, L['kernels']), am, ai)
    joint = []
    for p, t in enumerate(ins.toks):
        if ks[p] == '#':
            cls, cv = value_key(ins.op, p, ival(t), ins.length)
            if cls == 'free' or (cls == 'imm' and (str(p) not in L['pos'] or len(L['pos'][str(p)]['vals']) >= FREE_N)):
                continue
            joint.append('%d=%#x' % (p, cv))
    jk = ','.join(joint)
    if jk in L['joint']:
        return Verdict('exact precedent', 'joint tuple seen', L['joint'][jk])
    names = [n for n in seen_pos if n]
    return Verdict('exact precedent', 'per-position values seen, joint tuple not seen together', _best(db, names or L['kernels']))


# ---------------------------------------------------------------------- listings and files

def instructions_of_bytes(data: bytes) -> List[Ins]:
    return dis_instructions(data)


def classify_bytes(data: bytes, db: dict = None, replay: bool = False) -> List[Tuple[Ins, Verdict]]:
    return [(x, classify(x, db, replay)) for x in instructions_of_bytes(data)]


def key_text(x: Ins) -> str:
    ks = kinds(x.toks)
    parts = []
    for p, t in enumerate(x.toks):
        if ks[p] == '#':
            cls, cv = value_key(x.op, p, ival(t), x.length)
            if cls == 'free':
                continue
            if cls == 'flags':
                b, w = split_wait(x.op, p, ival(t))
                parts.append('p%d=%#x%s' % (p, b, ('+' + '/'.join(wait_names(w))) if w else ''))
            else:
                parts.append('p%d=%#x' % (p, cv))
    return 'op%d [%s] L%d %s' % (x.op, ' '.join(ks), x.length, ' '.join(parts))


def tsv_rows(data: bytes, db: dict = None, replay: bool = False):
    """-> (index, instruction text, key, verdict, detail, passed kernel, modifier issue y/n, immediate issue y/n); the two flags are independent of the primary verdict (an instruction of
    an unseen length can also have an unseen modifier)"""
    res = []
    for i, (x, v) in enumerate(classify_bytes(data, db, replay)):
        res.append((i, 'op%d %s' % (x.op, ', '.join(x.toks)), key_text(x), v.verdict, v.detail, v.kernel,
                    'y' if (v.also_modifier or v.verdict == 'other modifier') else 'n', 'y' if (v.also_immediate or v.verdict == 'other immediate') else 'n'))
    return res


def write_tsv(path: str, data: bytes, db: dict = None, replay: bool = False) -> collections.Counter:
    rows = tsv_rows(data, db, replay)
    with open(path, 'w') as fh:
        fh.write('index\tinstruction\tkey\tverdict\tdetail\tpassed_kernel\tmodifier_issue\timmediate_issue\n')
        for r in rows:
            fh.write('\t'.join(str(c) for c in r) + '\n')
    return collections.Counter(r[3] for r in rows)


def summary_counts(data: bytes, db: dict = None, replay: bool = False) -> dict:
    rows = tsv_rows(data, db, replay)
    c = collections.Counter(r[3] for r in rows)
    extra = {'replay': c[VERDICT_REPLAY]} if replay else {}
    return dict(extra, **{'instructions': sum(c.values()), 'exact': c['exact precedent'], 'other_length': c['other length'], 'other_modifier': c['other modifier'],
            'other_immediate': c['other immediate'], 'none': c['no precedent'],
            'modifier_issues': sum(r[6] == 'y' for r in rows), 'immediate_issues': sum(r[7] == 'y' for r in rows)})


def forms_without_exact(data: bytes, db: dict = None, replay: bool = False) -> Dict[str, Tuple[int, str, str]]:
    """distinct (key text) of the instructions without exact precedent -> (count, verdict, detail)"""
    out = {}
    for i, (x, v) in enumerate(classify_bytes(data, db, replay)):
        if v.verdict != 'exact precedent' and not (replay and v.verdict == VERDICT_REPLAY):
            k = key_text(x)
            c = out.get(k, (0, v.verdict, v.detail))[0]
            out[k] = (c + 1, v.verdict, v.detail)
    return out


def kernel_summary_md(name: str, data: bytes, db: dict = None, max_forms: int = 12) -> str:
    """generated per-kernel precedent summary (replaces hand-written precedent claims)"""
    s = summary_counts(data, db)
    L = ['- **%s**: %d instructions: %d with exact precedent, %d other length, %d other modifier, %d other immediate, %d no precedent (an unseen modifier / wait occurs in %d instructions and an unseen immediate in %d, whatever their primary verdict).' %
         (name, s['instructions'], s['exact'], s['other_length'], s['other_modifier'], s['other_immediate'], s['none'], s['modifier_issues'], s['immediate_issues'])]
    fw = forms_without_exact(data, db)
    for k, (n, v, d) in sorted(fw.items(), key=lambda kv: (-kv[1][0], kv[0]))[:max_forms]:
        L.append('    - %d x %s: %s (%s)' % (n, k, v, d[:160]))
    if len(fw) > max_forms:
        L.append('    - ... %d more forms without exact precedent: see %s.precedent.tsv' % (len(fw) - max_forms, name))
    return '\n'.join(L)


def exact_fraction(data: bytes, db: dict = None) -> float:
    s = summary_counts(data, db)
    return s['exact'] / max(1, s['instructions'])


def listing_bytes(text: str) -> bytes:
    """listing text -> the bytes the hardware run gets: the black box's, with the alignment nop of asm/kernelbytes.py"""
    from tools.agx3c.asm import kernelbytes as observation
    al, _info = observation.align(text)
    return B.assemble_ex(al).data


def main(argv=None):
    a = (argv or sys.argv)[1:]
    if not a:
        raise SystemExit(__doc__)
    if a[0] == 'build':
        d = build_db()
        with open(DB_PATH, 'w') as fh:
            json.dump(d, fh, indent=0, sort_keys=True)
            fh.write('\n')
        print('%d kernels, %d forms -> %s' % (len(d['kernels']), len(d['forms']), DB_PATH))
    elif a[0] == 'baseline':
        import subprocess
        import tempfile
        out = os.environ.get('OUT', './scratch/agx3c-build/agx3c')
        base = {'compact': {}, 'note': 'made by `python3 -m tools.agx3c.asm.precedent baseline` with the default switches (--precedent=strict, register policy compact); the shape tests fail when a kernel gets worse'}
        with tempfile.TemporaryDirectory(dir=os.environ.get('AGX3C_BB_SCRATCH', './scratch/agx3c-bb/scratch')) as d:
            for i in range(1, 31):
                k = 'k%02d' % i
                r = subprocess.run([os.path.join(out, 'agx3c'), 'compile', k, '--out', d, '--seeds', '1'], capture_output=True, text=True)
                if r.returncode:
                    continue
                base['compact'][k] = summary_counts(listing_bytes(open(os.path.join(d, k + '.agx3s')).read()))
        with open(os.path.join(HERE, '..', 'tests', 'data', 'precedent_baseline.json'), 'w') as fh:
            json.dump(base, fh, indent=1, sort_keys=True)
            fh.write('\n')
        print('%d kernels' % len(base['compact']))
    elif a[0] == 'listing':
        for p in a[1:]:
            data = listing_bytes(open(p).read())
            print(p, summary_counts(data))
            for r in tsv_rows(data):
                if r[3] != 'exact precedent':
                    print('  %3d %-60s %-16s %s' % (r[0], r[1][:60], r[3], r[4][:100]))
    elif a[0] == 'check':
        for p in a[1:]:
            if p.endswith('.json'):
                p = p[:-len('.bytes.json')] + '.bin'
            data = open(p, 'rb').read()
            print(p, summary_counts(data))
            for r in tsv_rows(data):
                if r[3] != 'exact precedent':
                    print('  %3d %-60s %-16s %s' % (r[0], r[1][:60], r[3], r[4][:100]))
    else:
        raise SystemExit(__doc__)


if __name__ == '__main__':
    main()
