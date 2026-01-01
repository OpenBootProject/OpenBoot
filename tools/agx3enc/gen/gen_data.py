#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Generate the data tables of agx3enc (src/agx3enc_data.c, include/agx3enc_forms.h) from the bit-layout TSV(s) of the probing delivery.

    python3 tools/agx3enc/gen/gen_data.py OUT_DIR TSV [TSV ...] [--names NAMES.tsv]

Build-time only (Python 3 stdlib + the table parser tools/agx3c/enc/table.py of the generator tree). The produced C is plain data: no Apple code, no captured
instruction bytes. Two TSVs with the same id: the first one wins.
"""
import os
import re
import sys
import collections

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..'))
from tools.agx3c.enc import table as T   # noqa: E402

KINDC = {'full': 0, 'half': 1}
IMM, REG, UEXPR, TABLE, GROUP = 0, 1, 2, 3, 4


def kcode(k):
    if k in KINDC:
        return KINDC[k]
    assert k.startswith('multi'), k
    return int(k[5:])


class Pool:
    def __init__(self):
        self.pos = bytearray()
        self.cache = {}

    def mask(self, m):
        bits = [i for i in range(m.bit_length()) if (m >> i) & 1]
        key = tuple(bits)
        if key in self.cache:
            return self.cache[key]
        assert len(bits) < 256 and (not bits or bits[-1] < 256)
        off = len(self.pos)
        self.pos += bytes(bits)
        self.cache[key] = (off, len(bits))
        return off, len(bits)


def main():
    args = sys.argv[1:]
    out = args[0]
    names_tsv = None
    fitfiles = []
    tsvs = []
    i = 1
    while i < len(args):
        if args[i] == '--fit':
            fitfiles.append(args[i + 1])
            i += 2
        elif args[i] == '--names':
            names_tsv = args[i + 1]
            i += 2
        else:
            tsvs.append(args[i])
            i += 1
    ids = {}
    mnemonic = {}
    for p in tsvs:
        t = T.Table(p)
        for op, vs in t.ids.items():
            if op not in ids:
                ids[op] = vs
        for op, m in t.mnemonic.items():
            mnemonic.setdefault(op, m)
    if fitfiles:
        import types
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import fit_corpus
        shim = types.SimpleNamespace(ids=ids)
        for _round in range(3):
            if not fit_corpus.apply(shim, fitfiles):
                break
    idnames = {}
    if names_tsv:
        for ln in open(names_tsv):
            a = ln.rstrip('\n').split('\t')
            if len(a) >= 2 and a[0].isdigit():
                idnames[int(a[0])] = a[1]
    pool = Pool()
    names = {}                     # enumerated register name -> index

    def nameidx(n):
        if n not in names:
            names[n] = len(names)
        return names[n]

    fields, maps, tabents = [], [], []
    variants, forms = [], []
    nbits, ngrps, nvals, nregs, nnames, nunis, needs = [], [], [], [], [], [], []
    keys = []
    typed = []                      # (id, fi, pattern, [(role, kind)])
    for op in sorted(ids):
        vs = ids[op]
        byform = collections.OrderedDict()
        for v in vs:
            byform.setdefault(v.fi, []).append(v)
        for fi, fvs in byform.items():
            v0 = fvs[0]
            nops = v0.nops
            form_need0 = len(needs)
            for opi in range(nops):
                nd = v0.needs.get(opi)
                e = dict(kind=0, sext=0, n1=0, e1=0, n2=0, e2=0)
                if nd is not None and nd.kind == 'imm':
                    e['kind'] = 1
                    e['sext'] = nd.sext
                    e['e1'] = len(nbits)
                    for j, ln in sorted(nd.bits.items()):
                        nbits.append((j, 0xFF if ln is None else ln))
                    e['n1'] = len(nbits) - e['e1']
                    e['e2'] = len(ngrps)
                    for gm, tab in nd.groups:
                        v0i = len(nvals)
                        for val, ln in tab.items():
                            nvals.append((val, 0xFF if ln is None else ln))
                        ngrps.append((gm, len(nvals) - v0i, v0i))
                    e['n2'] = len(ngrps) - e['e2']
                elif nd is not None and nd.kind == 'reg':
                    e['kind'] = 2
                    e['e1'] = len(nregs)
                    # (kind,u)->len; compress to ranges per (kind,len)
                    bykl = collections.defaultdict(list)
                    for (k, u), ln in nd.regs.items():
                        bykl[(kcode(k), 0xFF if ln is None else ln)].append(u)
                    for (kc, ln), us in sorted(bykl.items()):
                        us.sort()
                        a = b = us[0]
                        for u in us[1:] + [None]:
                            if u is not None and u == b + 1:
                                b = u
                                continue
                            nregs.append((kc, a, b, ln))
                            if u is not None:
                                a = b = u
                    e['n1'] = len(nregs) - e['e1']
                elif nd is not None and nd.kind == 'name':
                    e['kind'] = 3
                    e['e1'] = len(nnames)
                    for n, ln in sorted(nd.names.items()):
                        nnames.append((nameidx(n), 0xFF if ln is None else ln))
                    e['n1'] = len(nnames) - e['e1']
                elif nd is not None and nd.kind == 'uni':
                    e['kind'] = 4
                    e['e1'] = len(nunis)
                    bysl = collections.defaultdict(list)
                    for (s, n), ln in nd.uni.items():
                        bysl[(s, 0xFF if ln is None else ln)].append(n)
                    for (s, ln), ns in sorted(bysl.items()):
                        ns.sort()
                        a = b = ns[0]
                        for n in ns[1:] + [None]:
                            if n is not None and n == b + 1:
                                b = n
                                continue
                            nunis.append((s, a, b, ln))
                            if n is not None:
                                a = b = n
                    e['n1'] = len(nunis) - e['e1']
                needs.append(e)
            var0 = len(variants)
            fidx = len(forms)
            roles = []
            for opi in range(nops):
                fl = [f for f in v0.fields if f.opi == opi]
                r = (fl[0].role.split('.')[0] if fl and hasattr(fl[0], 'role') else 'g') if fl else 'x'
                if fl and isinstance(fl[0], T.Group):
                    r = 'flags'
                roles.append(r)
            for v in fvs:
                f0 = len(fields)
                for f in v.fields:
                    if isinstance(f, T.Group):
                        t0 = len(tabents)
                        for k, m in f.tab.items():
                            off, n = pool.mask(m)
                            tabents.append((k, off, n))
                        fields.append(dict(opi=f.opi, kind=GROUP, kinds=[], hbits=0, m0=0, nm=0, t0=t0, nt=len(f.tab), gmask=f.gmask, vmask=0))
                    elif f.kind == 'table':
                        t0 = len(tabents)
                        for n, m in f.tab.items():
                            off, nn = pool.mask(m)
                            tabents.append((nameidx(n), off, nn))
                        fields.append(dict(opi=f.opi, kind=TABLE, kinds=[], hbits=0, m0=0, nm=0, t0=t0, nt=len(f.tab), gmask=0, vmask=0))
                    else:
                        m0 = len(maps)
                        for j, mk in sorted(f.map.items()):
                            off, n = pool.mask(mk)
                            maps.append((j, off, n))
                        kind = {'imm': IMM, 'reg': REG, 'uexpr': UEXPR}[f.kind]
                        fields.append(dict(opi=f.opi, kind=kind, kinds=[kcode(k) for k in f.kinds], hbits=f.hbits, m0=m0, nm=len(f.map), t0=0, nt=0,
                                           gmask=0, vmask=f.mask if f.kind == 'imm' else 0))
                k0 = len(keys)
                for k in v.keys:
                    keys.append(k)
                variants.append(dict(id=op, index=v.index, length=v.length, fi=fi, L0=v.L0, nops=nops, base=v.base, opmask=v.opmask, opval=v.opval,
                                     f0=f0, nf=len(fields) - f0, k0=k0, nk=len(v.keys), form=fidx))
            forms.append(dict(id=op, fi=fi, nops=nops, var0=var0, nvar=len(fvs), need0=form_need0, pattern=v0.pattern, roles=roles))
            typed.append((op, fi, v0.pattern, roles))
    # ---- emit C
    os.makedirs(out, exist_ok=True)
    maxlen = max(v['length'] for v in variants)
    w = []
    A = w.append
    A('/* GENERATED by tools/agx3enc/gen/gen_data.py from %s. Do not edit. Plain data, no captured bytes. */' % ' '.join(os.path.basename(p) for p in tsvs))
    A('#include "agx3enc_tab.h"\n')
    A('const uint8_t agx3_pos[%d] = {' % max(1, len(pool.pos)))
    A(','.join(str(b) for b in pool.pos) or '0')
    A('};')
    A('const uint32_t agx3_n_pos = %d;' % len(pool.pos))

    def arr(name, typ, rows, fmt):
        A('const %s %s[%d] = {' % (typ, name, max(1, len(rows))))
        A(',\n'.join(fmt(r) for r in rows) if rows else '{0}')
        A('};')
        A('const uint32_t %s_n = %d;' % (name, len(rows)))
    arr('agx3_maps', 'agx3_map', maps, lambda r: '{%d,%d,%d}' % (r[0], r[2], r[1]))
    arr('agx3_tabents', 'agx3_tabent', tabents, lambda r: '{%dULL,%d,%d}' % (r[0], r[1], r[2]))
    arr('agx3_fields', 'agx3_field', fields,
        lambda r: '{%d,%d,%d,%d,{%s},%d,%d,%d,%d,%dULL,%dULL}' % (r['opi'], r['kind'], len(r['kinds']), r['hbits'], ','.join(str(k) for k in (r['kinds'] + [0] * 6)[:6]),
                                                                r['nm'], r['m0'], r['nt'], r['t0'], r['gmask'], r['vmask']))

    def hexbytes(x, n=maxlen):
        return '{' + ','.join(str(b) for b in x.to_bytes(n, 'little')) + '}'
    arr('agx3_variants', 'agx3_variant', variants,
        lambda r: '{%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%s,%s,%s}' % (r['id'], r['index'], r['length'], r['fi'], r['L0'], r['nops'], r['f0'], r['nf'], r['k0'], r['nk'], r['form'],
                                                              hexbytes(r['base']), hexbytes(r['opmask']), hexbytes(r['opval'])))
    kflat = []
    for k in keys:
        kflat.append(k)
    arr('agx3_keys', 'agx3_key', kflat, lambda r: '{{%s}}' % ','.join(str(x) for x in (list(r) + [0] * 12)[:12]))
    arr('agx3_nbits', 'agx3_nbit', nbits, lambda r: '{%d,%d}' % r)
    arr('agx3_ngrps', 'agx3_ngrp', ngrps, lambda r: '{%dULL,%d,%d}' % (r[0], r[1], r[2]))
    arr('agx3_nvals', 'agx3_nval', nvals, lambda r: '{%dULL,%d}' % r)
    arr('agx3_nregs', 'agx3_nreg', nregs, lambda r: '{%d,%d,%d,%d}' % r)
    arr('agx3_nnames', 'agx3_nname', nnames, lambda r: '{%d,%d}' % r)
    arr('agx3_nunis', 'agx3_nuni', nunis, lambda r: '{%d,%d,%d,%d}' % r)
    arr('agx3_needs', 'agx3_need', needs, lambda r: '{%d,%d,%d,%d,%d,%d}' % (r['kind'], r['sext'], r['n1'], r['e1'], r['n2'], r['e2']))
    arr('agx3_forms', 'agx3_form', forms, lambda r: '{%d,%d,%d,%d,%d,%d,"%s"}' % (r['id'], r['fi'], r['nops'], r['var0'], r['nvar'], r['need0'], r['pattern']))
    nm = sorted(names, key=lambda n: names[n])
    A('const char *const agx3_regnames[%d] = {' % max(1, len(nm)))
    A(','.join('"%s"' % n for n in nm) or '0')
    A('};')
    A('const uint32_t agx3_regnames_n = %d;' % len(nm))
    idl = sorted({f['id'] for f in forms})
    A('const agx3_idname agx3_idnames[%d] = {' % max(1, len(idl)))
    A(',\n'.join('{%d,"%s"}' % (i, idnames.get(i, mnemonic.get(i, '')) or '') for i in idl))
    A('};')
    A('const uint32_t agx3_idnames_n = %d;' % len(idl))
    open(os.path.join(out, 'agx3enc_data.c'), 'w').write('\n'.join(w) + '\n')
    open(os.path.join(out, 'agx3enc_limits.h'), 'w').write('#define AGX3_MAXLEN %d\n#define AGX3_MAXOPS %d\n' % (maxlen, max(f['nops'] for f in forms)))

    # ---- typed per-form structs
    h = ['/* GENERATED by tools/agx3enc/gen/gen_data.py. One typed struct per instruction form (id x operand-kind pattern); agx3_form_to_insn() converts to the generic form. */',
         '#ifndef AGX3ENC_FORMS_H', '#define AGX3ENC_FORMS_H', '#include "agx3enc.h"', '']
    conv = []
    seen = set()
    for op, fi, pat, roles in typed:
        nmname = re.sub(r'[^A-Za-z0-9_]', '_', idnames.get(op, '') or '')
        tn = 'agx3_f%d_%d' % (op, fi)
        if tn in seen:
            continue
        seen.add(tn)
        members = []
        for i, c in enumerate(pat):
            r = roles[i].lower().replace('rd_flag', 'rdflag').replace('ra_flag', 'raflag')
            r = re.sub(r'[^a-z0-9_]', '_', r)
            ty = {'R': 'agx3_reg', 'I': 'uint64_t', 'U': 'agx3_uni'}[c]
            members.append('%s %s%d;' % (ty, r, i))
        h.append('/* op%d%s, form %d: %s */' % (op, (' ' + nmname) if nmname else '', fi, pat))
        h.append('typedef struct { %s } %s;' % (' '.join(members), tn))
        body = []
        for i, c in enumerate(pat):
            r = re.sub(r'[^a-z0-9_]', '_', roles[i].lower().replace('rd_flag', 'rdflag').replace('ra_flag', 'raflag'))
            body.append({'R': 'i->op[%d] = agx3_op_reg(x->%s%d);', 'I': 'i->op[%d] = agx3_op_imm(x->%s%d);', 'U': 'i->op[%d] = agx3_op_uni(x->%s%d);'}[c] % (i, r, i))
        h.append('static inline void %s_to_insn(const %s *x, agx3_insn *i) { i->id = %d; i->nops = %d; %s }' % (tn, tn, op, len(pat), ' '.join(body)))
    h.append('')
    h.append('#endif')
    open(os.path.join(out, 'agx3enc_forms.h'), 'w').write('\n'.join(h) + '\n')
    print('ids', len(ids), 'variants', len(variants), 'fields', len(fields), 'maps', len(maps), 'tabents', len(tabents), 'pool', len(pool.pos), 'maxlen', maxlen, 'forms', len(forms))


if __name__ == '__main__':
    main()
