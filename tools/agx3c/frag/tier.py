# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The precedent tier "render capture" (separate from the compute tiers of asm/precedent.py).

Database: tests/data/render_precedent_db.json, built by `python3 -m tools.agx3c.frag.tier build` from frag/data/render_capture.json = the black-box `dis` of every captured fragment program
(65 programs of the blob store, corpus 3). Key of an instruction as in asm/precedent.py: (id, operand kinds, ENCODED LENGTH) and, per operand position that is a flags word, a modifier word or a
semantic immediate, the value seen there (flags words without their token / wait bits, which are compared by name). Data operands (roles.DATA: packflt immediate codes, ldimm values) are not compared.
Each entry remembers its captures and whether one of them is a scene whose hardware replay passed (frag/captures.py HW_REPLAY).

Verdicts of `classify` (strongest first): `render capture (hardware replay)` = a capture that ALSO passed on hardware in a replay shows exactly this form; `render capture` = captured by Apple's
compiler, never run by us; then the verdicts of the compute tiers (`compute: exact precedent`: a passed kernel-table kernel shows this form; replay tier of E19.x), and `other length` /
`other modifier` / `other immediate` / `no precedent` as in asm/precedent.py. A capture proves that the instruction EXISTS in Apple's output; it does not prove the semantics we give it.
"""
import collections
import json
import os
import re
import sys
from typing import Dict, List, NamedTuple, Optional, Tuple

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', '..'))
from tools.agx3c.frag import captures as CAP  # noqa: E402
from tools.agx3c.frag import roles as R  # noqa: E402

DB_PATH = os.path.join(HERE, '..', 'tests', 'data', 'render_precedent_db.json')
WAITMASK = 0xfff00000 | (1 << 37)
M64 = (1 << 64) - 1
V_HW = 'render capture (hardware replay)'
V_CAP = 'render capture'
V_OWN = 'render hardware pass (own program)'      # s2: the form is in one of the eight s1 own programs that passed pixel-exact on hardware (RESULTS s1, image fc3e4352)
V_VHW = 'vertex capture (hardware replay)'          # s2: the 24 captured vertex programs (frag/vcaptures.py), same key as the render tier
V_VCAP = 'vertex capture'
VDB_PATH = os.path.join(HERE, '..', 'tests', 'data', 'vertex_precedent_db.json')
OWN_DB_PATH = os.path.join(HERE, '..', 'tests', 'data', 'render_own_pass_db.json')
OWN_DIR = os.path.join(HERE, '..', 'tests', 'data', 'own_pass')
# the eight s1 own programs of RESULTS s1 (set id, name): the listings in tests/data/own_pass/ are the .fs.s of ./scratch/agxgen/s1 (what ran)
OWN_SETS = {'s1_t0_const_own': 355, 's1_r1b_const_own': 357, 's1_r2_vary_own': 359, 's1_r2b_scale_own': 361, 's1_r5_depth_own': 363, 's1_r7_tenops_own': 365,
            's1_r6a_branch_own': 367, 's1_r6b_loop_own': 369}


def kind(t):
    t = t.strip()
    if t.startswith('#'):
        return '#'
    if t.startswith('SR_'):
        return 'SR'
    if t.startswith('U'):
        return 'U/' + t.split('/')[1] if '/' in t else 'U'
    m = re.match(r'R\d+((?:_R\d+)*)([LH]?)$', t)
    if m:
        n = t.count('_') + 1
        return 'Rx%d' % n if n > 1 else 'R' + m.group(2)
    return '?' + t


def ival(t):
    return int(t.strip()[1:], 0) & M64


def _positions(op, toks):
    """-> [(position, class, value)] for the compared '#' operands: class 'flags' (value without token / wait bits), 'mod', 'imm'"""
    pat = R.pattern(op, len(toks))
    out = []
    for p, t in enumerate(toks):
        if not t.startswith('#'):
            continue
        v = ival(t)
        if pat is not None and p in R.DATA.get(op, ()):
            continue
        if pat is not None and p > 0 and pat[p - 1] in 'dS':
            out.append((p, 'flags', v & ~WAITMASK))
        elif pat is not None and p > 0 and pat[p - 1] == 's':
            out.append((p, 'mod', v))
        else:
            out.append((p, 'imm', v))
    return out


def _waits(v):
    names = []
    tok = (v >> 20) & 0xf
    if tok:
        names.append('t%d' % tok)
    names += ['w%d' % (b - 23) for b in range(24, 32) if v >> b & 1]
    if v >> 37 & 1:
        names.append('b37')
    return names


def build_db(snapshot=None):
    snap = snapshot or CAP.snapshot()
    forms = {}
    for name, prog in sorted(snap['programs'].items()):
        offs = prog['offsets']
        total = len(prog['main']) // 2
        for k, line in enumerate(prog['listing']):
            ln = line.split(';')[0].strip()
            m = re.match(r'^op(\d+)\s*(.*)$', ln)
            if not m:
                continue                    # <undecodable ..> (E21.5)
            toks = tuple(t.strip() for t in m.group(2).split(',')) if m.group(2).strip() else ()
            length = (offs[k + 1] if k + 1 < len(offs) else total) - offs[k]
            ks = tuple(kind(t) for t in toks)
            f = forms.setdefault('%d|%s' % (int(m.group(1)), ' '.join(ks)), {}).setdefault(str(length), {'captures': [], 'hw': [], 'pos': {}, 'waits': {}})
            if name not in f['captures'] and len(f['captures']) < 16:
                f['captures'].append(name)
            if prog['hw_replay'] and name not in f['hw']:
                f['hw'].append(name)
            for p, cls, v in _positions(int(m.group(1)), toks):
                s = f['pos'].setdefault(str(p), {'cls': cls, 'vals': {}})
                s['vals'].setdefault('%#x' % v, name)
                if cls == 'flags':
                    for w in _waits(ival(toks[p])):
                        f['waits'].setdefault(w, name)
    return {'version': 1, 'source': 'black box dis of the captured fragment programs of corpus 3 (frag/data/render_capture.json)', 'programs': len(snap['programs']), 'forms': forms}


def own_snapshot():
    """the listings of the own hardware-pass programs in the shape build_db reads: black-box bytes of the listing, its dis (offsets), every program marked hardware-proven"""
    from tools.agx3c.asm import blackbox as bb
    progs = {}
    for name in sorted(OWN_SETS):
        text = open(os.path.join(OWN_DIR, name + '.fs.s')).read()
        asm = bb.assemble_ex(text)
        d = bb.tool_dis(asm.data)
        progs['set%d/%s' % (OWN_SETS[name], name)] = {'listing': [x.text for x in d], 'offsets': [x.offset for x in d], 'main': asm.data.hex(), 'hw_replay': [name]}
    return {'programs': progs}


def vertex_snapshot():
    from tools.agx3c.frag import vcaptures as VC
    snap = json.loads(json.dumps(VC.snapshot()))
    for name, p in snap['programs'].items():
        p['hw_replay'] = sorted({CAP.HW_REPLAY[sc] for sc in p['scenes'] if sc in CAP.HW_REPLAY})
    return snap


def build_vertex_db():
    d = build_db(vertex_snapshot())
    d['source'] = 'black box dis of the captured vertex programs of corpus 3 (frag/data/vertex_capture.json)'
    return d


_VDB = None


def load_vertex_db():
    global _VDB
    if _VDB is None:
        _VDB = json.load(open(VDB_PATH))
    return _VDB


def classify_vertex(op, toks, length):
    """vertex tier verdict (vertex capture (hardware replay) / vertex capture / other length / other modifier / other immediate) or None when no captured vertex program has the id and operand kinds"""
    v = _classify_in(load_vertex_db(), op, toks, length)
    if v is None:
        return None
    if v.verdict == V_HW:
        return Verdict(V_VHW, v.detail, v.capture)
    if v.verdict == V_CAP:
        return Verdict(V_VCAP, v.detail, v.capture)
    return v


def build_own_db():
    d = build_db(own_snapshot())
    d['source'] = 'final listings of the eight s1 own programs that passed on hardware (RESULTS s1, sets 355..369, image fc3e4352): tests/data/own_pass/'
    return d


_DB = None
_OWN = None


def load_own_db():
    global _OWN
    if _OWN is None:
        _OWN = json.load(open(OWN_DB_PATH)) if os.path.exists(OWN_DB_PATH) else {'forms': {}}
    return _OWN


def load_db():
    global _DB
    if _DB is None:
        _DB = json.load(open(DB_PATH))
    return _DB


class Verdict(NamedTuple):
    verdict: str
    detail: str
    capture: str


def classify(op: int, toks, length: int, db=None) -> Optional[Verdict]:
    """render tier verdict of one instruction, or None when the render tier has no entry for this id and operand kinds at all.
    The strongest tier first: the form occurs in an own program that passed on hardware (V_OWN), then the captures"""
    if db is None:
        o = _classify_in(load_own_db(), op, toks, length)
        if o is not None and o.verdict == V_HW:
            return Verdict(V_OWN, o.detail.replace('form shown by', 'form shown by own program'), o.capture)
    return _classify_in(db or load_db(), op, toks, length)


def _classify_in(db, op, toks, length):
    ks = tuple(kind(t) for t in toks)
    f = db['forms'].get('%d|%s' % (op, ' '.join(ks)))
    if f is None:
        return None
    L = f.get(str(length))
    if L is None:
        return Verdict('other length', 'captured lengths %s, this %d' % (','.join(sorted(f)), length), '')
    bad = []
    for p, cls, v in _positions(op, toks):
        s = L['pos'].get(str(p))
        if s is None or ('%#x' % v) not in s['vals']:
            if cls == 'imm' and s is not None and len(s['vals']) >= 8:
                continue
            bad.append((cls, 'pos%d %#x not in {%s}' % (p, v, ','.join(sorted(s['vals'], key=lambda x: int(x, 16))[:6]) if s else '')))
        if cls == 'flags':
            miss = [w for w in _waits(ival(toks[p])) if w not in L['waits']]
            if miss:
                bad.append(('mod', 'pos%d wait / token %s not seen on this form' % (p, ','.join(miss))))
    if any(c in ('flags', 'mod') for c, _ in bad):
        return Verdict('other modifier', '; '.join(d for _, d in bad), L['captures'][0])
    if bad:
        return Verdict('other immediate', '; '.join(d for _, d in bad), L['captures'][0])
    if L['hw']:
        return Verdict(V_HW, 'form shown by %s' % ', '.join(L['hw'][:3]), L['hw'][0])
    return Verdict(V_CAP, 'form shown by %s' % ', '.join(L['captures'][:3]), L['captures'][0])


def main(argv=None):
    a = (argv or sys.argv)[1:]
    if a and a[0] == 'build':
        d = build_db()
        with open(DB_PATH, 'w') as fh:
            json.dump(d, fh, indent=0, sort_keys=True)
            fh.write('\n')
        print('%d programs, %d forms -> %s' % (d['programs'], len(d['forms']), DB_PATH))
        d = build_own_db()
        with open(OWN_DB_PATH, 'w') as fh:
            json.dump(d, fh, indent=0, sort_keys=True)
            fh.write('\n')
        print('%d own programs, %d forms -> %s' % (d['programs'], len(d['forms']), OWN_DB_PATH))
        d = build_vertex_db()
        with open(VDB_PATH, 'w') as fh:
            json.dump(d, fh, indent=0, sort_keys=True)
            fh.write('\n')
        print('%d vertex programs, %d forms -> %s' % (d['programs'], len(d['forms']), VDB_PATH))
    else:
        raise SystemExit(__doc__)


if __name__ == '__main__':
    main()
