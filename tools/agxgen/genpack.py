#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""genpack: pack/unpack code generator for GPU command words (genxml-style).

Reads an XML field description (see GENPACK.md) and writes a Python module
and a C99 header.  Python 3 standard library only.

    python3 tools/agxgen/genpack.py            # regenerate gen/agx3_pack.{py,h}
    python3 tools/agxgen/genpack.py --check    # validate the XML only
"""
import argparse
import keyword
import os
import re
import sys
import types
import xml.etree.ElementTree as ET

try:                                   # registers the runtime as top-level `packrt`, which the self-check of generated code imports
    from . import packrt  # noqa: F401
except ImportError:
    import packrt  # noqa: F401


class GenError(Exception):
    """Field-description error (message names file, struct, field)."""


HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_XML = os.path.join(HERE, 'agx3_cmd.xml')

SCALAR_KINDS = ('uint', 'int', 'bool', 'hex', 'float', 'ufixed', 'sfixed')
# named address forms: size (None = free), shift, bias, trunc
ADDR_FORMS = {
    'va64': (64, 0, 0, False),
    'va_lo32': (32, 0, 0, True),
    'va_hi8': (8, 32, 0, True),
    'va_sh4': (None, 4, 0, False),
    'va_vdm6': (None, 6, 1 << 40, False),
}
STATUSES = ('P', 'H', 'U')
IDENT = re.compile(r'^[A-Za-z_][A-Za-z0-9_]*$')
MODRE = re.compile(r'^(log2|minus\((\d+)\)|shl\((\d+)\))$')

RESERVED = {'relocs', 'gap_bits', 'fields', 'pack', 'pack_ex', 'unpack', 'to_dict',
            'from_dict', 'NAME', 'SIZE', 'ALLOW_GAPS', 'GAP_MASK'}
FIELD_ATTRS = {'name', 'start', 'size', 'type', 'default', 'status', 'evidence', 'nullable',
               'modifier', 'count', 'stride', 'frac', 'shift', 'bias', 'trunc'}


def snake(name):
    return re.sub(r'(?<=[a-z0-9])(?=[A-Z])|(?<=[A-Z])(?=[A-Z][a-z])', '_',
                  name).lower()


class Model:
    def __init__(self, path):
        self.path = path
        self.enums = {}     # name -> {'values': [(name, value)]}
        self.structs = {}   # name -> dict(name, size, allow_gaps, fields, gap_mask)
        self.imports = []   # [(file name as written, Model)] of the <import> elements
        self.fragments = {}     # name -> [field / address elements] of the <fragment> elements, expanded by <include fragment=.../>
        self.ext_enums = {}     # name -> enum dict of the directly imported files (usable as field types)
        self.ext_structs = {}   # name -> struct dict of the directly imported files

    def enum(self, name):
        return self.enums.get(name) or self.ext_enums.get(name)

    def struct(self, name):
        return self.structs.get(name) or self.ext_structs.get(name)

    def used_imports(self):
        """{type name: import index} of the imported types that a field of this model refers to"""
        out = {}
        for s in self.structs.values():
            for d in s['fields']:
                n = d['enum'] if d['kind'] == 'enum' else d['struct'] if d['kind'] == 'struct' else None
                if n and n not in self.enums and n not in self.structs:
                    for i, (_f, im) in enumerate(self.imports):
                        if n in im.enums or n in im.structs:
                            out[n] = i
        return out


# --------------------------------------------------------------------- parse

def _parse_int(text, ctx, what):
    try:
        return int(text.strip(), 0)
    except (ValueError, AttributeError):
        raise GenError('%s: bad %s %r' % (ctx, what, text))


def _parse_start(text, ctx):
    if ':' in text:
        w, b = text.split(':', 1)
        w = _parse_int(w, ctx, 'start word')
        b = _parse_int(b, ctx, 'start bit')
        if not 0 <= b < 32:
            raise GenError('%s: start bit %d outside 0..31 in W:B form' % (ctx, b))
        return w * 32 + b
    return _parse_int(text, ctx, 'start')


def _attrs(el, allowed, ctx):
    bad = sorted(set(el.attrib) - set(allowed))
    if bad:
        raise GenError('%s: unknown attribute(s) %s' % (ctx, ', '.join(bad)))


def _bool_attr(text, ctx, what):
    if text in ('true', '1'):
        return True
    if text in ('false', '0'):
        return False
    raise GenError('%s: %s must be true or false, got %r' % (ctx, what, text))


def load(path, _chain=()):
    """Parse and validate an XML file; returns a Model."""
    try:
        root = ET.parse(path).getroot()
    except (ET.ParseError, OSError) as e:
        raise GenError('%s: %s' % (path, e))
    m = Model(path)
    struct_els = []
    names = set()
    chain = _chain + (os.path.abspath(path),)
    for el in root:
        if el.tag != 'import':
            continue
        _attrs(el, {'file'}, '%s: import' % path)
        fn = el.get('file')
        if not fn:
            raise GenError('%s: <import> needs file="..."' % path)
        full = os.path.join(os.path.dirname(os.path.abspath(path)), fn)
        if os.path.abspath(full) in chain:
            raise GenError('%s: import cycle: %s' % (path, ' -> '.join(chain + (os.path.abspath(full),))))
        if any(f == fn for f, _ in m.imports):
            raise GenError('%s: %s imported twice' % (path, fn))
        im = load(full, chain)
        m.imports.append((fn, im))
        for kind, mine, theirs in (('enum', m.ext_enums, im.enums), ('struct', m.ext_structs, im.structs)):
            for n, v in theirs.items():
                other = m.ext_enums.get(n) or m.ext_structs.get(n)
                if other is not None and other is not v:
                    raise GenError('%s: type name %s is defined by two imported files' % (path, n))
                mine[n] = v
    for el in root:
        if el.tag == 'import':
            continue
        if el.tag == 'fragment':
            _attrs(el, {'name'}, '%s: fragment' % path)
            fname = el.get('name')
            if not fname or not IDENT.match(fname):
                raise GenError('%s: bad fragment name %r' % (path, fname))
            if fname in m.fragments:
                raise GenError('%s: duplicate fragment %s' % (path, fname))
            kids = list(el)
            for k in kids:
                if k.tag not in ('field', 'address'):
                    raise GenError('%s: fragment %s: unexpected element <%s> (only field and address; fragments do not nest)' % (path, fname, k.tag))
            m.fragments[fname] = kids
            continue
        if el.tag == 'enum':
            _attrs(el, {'name'}, '%s: enum' % path)
            name = el.get('name')
            ctx = '%s: enum %s' % (path, name)
            if not name or not IDENT.match(name):
                raise GenError('%s: bad enum name' % ctx)
            if name in names:
                raise GenError('%s: duplicate type name' % ctx)
            names.add(name)
            vals, seen_n, seen_v, vstat = [], set(), {}, {}
            for v in el:
                if v.tag != 'value':
                    raise GenError('%s: unexpected element <%s>' % (ctx, v.tag))
                _attrs(v, {'name', 'value', 'status'}, ctx + ': value')
                vn = v.get('name')
                if not vn or not IDENT.match(vn):
                    raise GenError('%s: bad value name %r' % (ctx, vn))
                if vn in seen_n:
                    raise GenError('%s: duplicate value name %s' % (ctx, vn))
                vv = _parse_int(v.get('value'), '%s: value %s' % (ctx, vn), 'value')
                if vv < 0:
                    raise GenError('%s: value %s is negative' % (ctx, vn))
                if vv in seen_v:
                    raise GenError('%s: value %d named twice (%s, %s)'
                                   % (ctx, vv, seen_v[vv], vn))
                vst = v.get('status')
                if vst is not None and vst not in STATUSES:
                    raise GenError('%s: value %s: bad status %r (want P, H or U)' % (ctx, vn, vst))
                if vst is not None:
                    vstat[vn] = vst
                seen_n.add(vn)
                seen_v[vv] = vn
                vals.append((vn, vv))
            m.enums[name] = {'values': vals, 'status': vstat}
        elif el.tag == 'struct':
            _attrs(el, {'name', 'size', 'allow_gaps'}, '%s: struct' % path)
            name = el.get('name')
            ctx = '%s: struct %s' % (path, name)
            if not name or not IDENT.match(name):
                raise GenError('%s: bad struct name' % ctx)
            if name in names:
                raise GenError('%s: duplicate type name' % ctx)
            names.add(name)
            size = _parse_int(el.get('size'), ctx, 'size')
            if size <= 0 or size % 4:
                raise GenError('%s: size %d must be a positive multiple of 4 bytes'
                               % (ctx, size))
            gaps = _bool_attr(el.get('allow_gaps', 'false'), ctx, 'allow_gaps')
            m.structs[name] = {'name': name, 'size': size, 'allow_gaps': gaps,
                               'fields': [], 'gap_mask': 0}
            struct_els.append(el)
        else:
            raise GenError('%s: unexpected element <%s>' % (path, el.tag))
    for n in list(m.enums) + list(m.structs):
        if m.ext_enums.get(n) or m.ext_structs.get(n):
            raise GenError('%s: type %s is also defined by an imported file' % (path, n))
    snakes = {}
    for n in list(m.enums) + list(m.structs) + list(m.ext_enums) + list(m.ext_structs):
        s = snake(n)
        if s in snakes:
            raise GenError('%s: type names %s and %s collide as C name %s'
                           % (path, snakes[s], n, s))
        snakes[s] = n
    for el in struct_els:
        _parse_struct(m, el)
    _toposort(m)
    for s in m.structs.values():
        _check_struct(m, s)
    _check_enum_c_names(m)
    return m


def _check_enum_c_names(m):
    for en, e in m.enums.items():
        seen = {}
        for vn, _ in e['values']:
            sv = snake(vn)
            if sv in seen:
                raise GenError('%s: enum %s: value names %s and %s collide as C name'
                               % (m.path, en, seen[sv], vn))
            seen[sv] = vn


def _parse_struct(m, el):
    s = m.structs[el.get('name')]
    sctx = '%s: struct %s' % (m.path, s['name'])
    fields = []
    for fe in _expand_includes(m, el, sctx):
        if fe.tag == 'field':
            fields.append(_parse_field(m, fe, sctx, s))
        elif fe.tag == 'address':
            fields.append(('addr', fe))
        else:
            raise GenError('%s: unexpected element <%s>' % (sctx, fe.tag))
    byname = {}
    for f in fields:
        if isinstance(f, dict):
            if f['name'] in byname:
                raise GenError('%s: field %s: duplicate field name' % (sctx, f['name']))
            byname[f['name']] = f
    out = []
    consumed = set()
    names = set(byname)
    for f in fields:
        if isinstance(f, dict):
            if f['name'] in consumed:
                continue
            out.append(f)
            continue
        ae = f[1]
        _attrs(ae, {'name', 'hi', 'lo', 'shift', 'bias', 'status', 'evidence', 'nullable', 'trunc',
                    'default'}, sctx + ': address')
        name = ae.get('name')
        ctx = '%s: field %s' % (sctx, name)
        if not name or not IDENT.match(name) or name in RESERVED or name.startswith('_'):
            raise GenError('%s: bad or reserved address name %r' % (sctx, name))
        if name in names:
            raise GenError('%s: duplicate field name' % ctx)
        names.add(name)
        pieces = []
        for k in ('lo', 'hi'):
            pn = ae.get(k)
            p = byname.get(pn)
            if p is None:
                raise GenError('%s: %s=%r is not a field of this struct' % (ctx, k, pn))
            if p['kind'] != 'uint' or p['count'] is not None or p['mod']:
                raise GenError('%s: piece %s must be a plain uint field' % (ctx, pn))
            if pn in consumed:
                raise GenError('%s: field %s used in two addresses' % (ctx, pn))
            consumed.add(pn)
            pieces.append(p)
        lo, hi = pieces
        if lo is hi:
            raise GenError('%s: hi and lo name the same field' % ctx)
        status = ae.get('status')
        if status is None:
            raise GenError('%s: missing attribute status (P proven, H inference, U unknown)' % ctx)
        if status not in STATUSES:
            raise GenError('%s: bad status %r' % (ctx, status))
        d = _blank(name)
        d.update(kind='address', type='address', form='split', status=status,
                 evidence=_evidence(ae, ctx), nullable=_bool_attr(ae.get('nullable', 'false'), ctx, 'nullable'),
                 start=lo['start'], size=lo['size'] + hi['size'],
                 parts=[(lo['start'], lo['size']), (hi['start'], hi['size'])],
                 shift=_parse_int(ae.get('shift', '0'), ctx, 'shift'),
                 bias=_parse_int(ae.get('bias', '0'), ctx, 'bias'),
                 trunc=_bool_attr(ae.get('trunc', 'false'), ctx, 'trunc'))
        if d['size'] > 64:
            raise GenError('%s: split address wider than 64 bits' % ctx)
        _addr_default(d, ae, ctx)
        out.append(d)
    order = []
    for f in fields:
        if isinstance(f, dict):
            if f['name'] not in consumed:
                order.append(f)
        else:
            order.append(next(d for d in out if d['name'] == f[1].get('name')))
    s['fields'] = order


def _expand_includes(m, el, sctx):
    """the children of a struct element with every <include fragment="X"/> replaced by the fields of fragment X (same bit positions: a
    fragment is a block of fields shared by several structs, e.g. the common tail of the per-render-target-count variants)"""
    for fe in el:
        if fe.tag != 'include':
            yield fe
            continue
        _attrs(fe, {'fragment'}, sctx + ': include')
        fn = fe.get('fragment')
        if fn not in m.fragments:
            raise GenError('%s: include of unknown fragment %r' % (sctx, fn))
        for k in m.fragments[fn]:
            yield k


def _evidence(el, ctx):
    """the optional evidence="..." text of a field (fact number, DB property, scene pair); '' when absent"""
    ev = el.get('evidence')
    if ev is not None and not ev.strip():
        raise GenError('%s: evidence is empty' % ctx)
    return ev.strip() if ev else ''


def _blank(name):
    return dict(name=name, start=0, size=0, type='', kind='', status='P', evidence='', nullable=False,
                default=None, count=None, stride=None, mod=None, enum=None,
                struct=None, frac=None, form=None, shift=0, bias=0,
                trunc=False, parts=None)


def _addr_default(d, el, ctx):
    t = el.get('default')
    d['default'] = None if t is None else _parse_int(t, ctx, 'default')


def _parse_field(m, fe, sctx, s):
    _attrs(fe, FIELD_ATTRS, sctx + ': field')
    name = fe.get('name')
    ctx = '%s: field %s' % (sctx, name)
    if not name or not IDENT.match(name) or name in RESERVED or name.startswith('_'):
        raise GenError('%s: bad or reserved field name %r' % (sctx, name))
    for req in ('start', 'type'):
        if fe.get(req) is None:
            raise GenError('%s: missing attribute %s' % (ctx, req))
    d = _blank(name)
    t = fe.get('type')
    d['type'] = t
    d['start'] = _parse_start(fe.get('start'), ctx)
    status = fe.get('status')
    if status is None:
        raise GenError('%s: missing attribute status (P proven, H inference, U unknown)' % ctx)
    if status not in STATUSES:
        raise GenError('%s: bad status %r (want P, H or U)' % (ctx, status))
    d['status'] = status
    d['evidence'] = _evidence(fe, ctx)
    d['nullable'] = _bool_attr(fe.get('nullable', 'false'), ctx, 'nullable')
    if d['nullable'] and t not in ADDR_FORMS and t != 'address':
        raise GenError('%s: nullable only applies to address types' % ctx)
    if t in SCALAR_KINDS:
        d['kind'] = t
    elif t in ADDR_FORMS or t == 'address':
        d['kind'] = 'address'
    elif m.enum(t):
        d['kind'] = 'enum'
        d['enum'] = t
    elif m.struct(t):
        d['kind'] = 'struct'
        d['struct'] = t
    else:
        raise GenError('%s: unknown type %r' % (ctx, t))
    kind = d['kind']
    size_t = fe.get('size')
    if kind == 'struct':
        want = m.struct(t)['size'] * 8
        if size_t is not None and _parse_int(size_t, ctx, 'size') != want:
            raise GenError('%s: size %s != size of struct %s (%d bits)'
                           % (ctx, size_t, t, want))
        d['size'] = want
        if d['start'] % 32:
            raise GenError('%s: nested struct must start on a 32-bit boundary' % ctx)
    elif size_t is None:
        if kind == 'address' and t in ADDR_FORMS and ADDR_FORMS[t][0]:
            d['size'] = ADDR_FORMS[t][0]
        elif kind == 'bool':
            d['size'] = 1
        elif kind == 'float':
            d['size'] = 32
        else:
            raise GenError('%s: missing attribute size' % ctx)
    else:
        d['size'] = _parse_int(size_t, ctx, 'size')
    if d['size'] < 1:
        raise GenError('%s: size must be positive' % ctx)
    if kind != 'struct' and d['size'] > 64:
        raise GenError('%s: size %d exceeds 64 bits' % (ctx, d['size']))
    if kind == 'bool' and d['size'] != 1:
        raise GenError('%s: bool must be 1 bit wide' % ctx)
    if kind == 'float' and d['size'] != 32:
        raise GenError('%s: float must be 32 bits wide' % ctx)
    if kind in ('ufixed', 'sfixed'):
        if fe.get('frac') is None:
            raise GenError('%s: fixed point needs frac="N"' % ctx)
        d['frac'] = _parse_int(fe.get('frac'), ctx, 'frac')
        if not 0 <= d['frac'] < 64:
            raise GenError('%s: frac out of range' % ctx)
        if d['size'] > 53:
            raise GenError('%s: fixed point fields are limited to 53 bits' % ctx)
    elif fe.get('frac') is not None:
        raise GenError('%s: frac only applies to ufixed/sfixed' % ctx)
    if kind == 'address':
        if t in ADDR_FORMS:
            _, sh, bias, trunc = ADDR_FORMS[t]
            if any(fe.get(a) is not None for a in ('shift', 'bias', 'trunc')):
                raise GenError('%s: shift/bias/trunc cannot override named form %s'
                               % (ctx, t))
            d.update(form=t, shift=sh, bias=bias, trunc=trunc)
            if ADDR_FORMS[t][0] and d['size'] != ADDR_FORMS[t][0]:
                raise GenError('%s: form %s is %d bits wide' % (ctx, t, ADDR_FORMS[t][0]))
        else:
            d.update(form='address',
                     shift=_parse_int(fe.get('shift', '0'), ctx, 'shift'),
                     bias=_parse_int(fe.get('bias', '0'), ctx, 'bias'),
                     trunc=_bool_attr(fe.get('trunc', 'false'), ctx, 'trunc'))
        d['parts'] = [(d['start'], d['size'])]
        if not 0 <= d['shift'] < 64:
            raise GenError('%s: shift out of range' % ctx)
    elif any(fe.get(a) is not None for a in ('shift', 'bias', 'trunc')):
        raise GenError('%s: shift/bias/trunc only apply to address types' % ctx)
    mod = fe.get('modifier')
    if mod is not None:
        mm = MODRE.match(mod)
        if not mm:
            raise GenError('%s: bad modifier %r (log2, minus(N), shl(N))' % (ctx, mod))
        if kind not in ('uint', 'hex', 'int'):
            raise GenError('%s: modifier only applies to uint/hex/int' % ctx)
        if mod == 'log2':
            d['mod'] = ('log2', 0)
        elif mod.startswith('minus'):
            d['mod'] = ('minus', int(mm.group(2)))
        else:
            d['mod'] = ('shl', int(mm.group(3)))
            if d['mod'][1] > 63:
                raise GenError('%s: shl amount too large' % ctx)
    if fe.get('count') is not None:
        d['count'] = _parse_int(fe.get('count'), ctx, 'count')
        if d['count'] < 1:
            raise GenError('%s: count must be >= 1' % ctx)
        d['stride'] = (_parse_int(fe.get('stride'), ctx, 'stride')
                       if fe.get('stride') is not None else d['size'])
        if d['stride'] < d['size']:
            raise GenError('%s: stride smaller than element size' % ctx)
        if kind == 'struct' and d['stride'] % 32:
            raise GenError('%s: nested struct stride must be a multiple of 32 bits' % ctx)
    elif fe.get('stride') is not None:
        raise GenError('%s: stride without count' % ctx)
    dt = fe.get('default')
    if dt is not None:
        d['default'] = _parse_default(m, d, dt, ctx)
    return d


def _parse_default(m, d, text, ctx):
    k = d['kind']
    text = text.strip()
    if k == 'struct':
        raise GenError('%s: nested struct fields cannot have a default' % ctx)
    if k in ('uint', 'hex', 'int', 'address'):
        return _parse_int(text, ctx, 'default')
    if k == 'bool':
        return _bool_attr(text, ctx, 'default')
    if k in ('float', 'ufixed', 'sfixed'):
        try:
            v = float(text)
        except ValueError:
            raise GenError('%s: bad default %r' % (ctx, text))
        if v != v or v in (float('inf'), float('-inf')):
            raise GenError('%s: non-finite default not supported' % ctx)
        return v
    if k == 'enum':
        if text in dict(m.enum(d['enum'])['values']):
            return text
        return _parse_int(text, ctx, 'default')
    raise GenError('%s: internal: default for kind %s' % (ctx, k))


def _toposort(m):
    order, state = [], {}

    def visit(n, chain):
        if state.get(n) == 2:
            return
        if state.get(n) == 1:
            raise GenError('%s: recursive struct nesting: %s'
                           % (m.path, ' -> '.join(chain + [n])))
        state[n] = 1
        for d in m.structs[n]['fields']:
            if d['kind'] == 'struct' and d['struct'] in m.structs:
                visit(d['struct'], chain + [n])
        state[n] = 2
        order.append(n)
    for n in m.structs:
        visit(n, [])
    m.structs = {n: m.structs[n] for n in order}


def _spans(d):
    """(start, size, label) of every bit range a field occupies."""
    out = []
    n = d['count'] or 1
    for i in range(n):
        label = d['name'] if d['count'] is None else '%s[%d]' % (d['name'], i)
        delta = i * (d['stride'] or 0)
        for (ps, pz) in (d['parts'] or [(d['start'], d['size'])]):
            out.append((ps + delta, pz, label))
    return out


def _check_struct(m, s):
    sctx = '%s: struct %s' % (m.path, s['name'])
    total = s['size'] * 8
    used = 0
    owners = []
    for d in s['fields']:
        ctx = '%s: field %s' % (sctx, d['name'])
        if d['kind'] == 'enum':
            lim = 1 << d['size']
            for vn, vv in m.enum(d['enum'])['values']:
                if vv >= lim:
                    raise GenError('%s: enum %s value %s=%d does not fit in %d bits'
                                   % (ctx, d['enum'], vn, vv, d['size']))
        if d['count'] is not None and d['form'] == 'split':
            raise GenError('%s: split address cannot be an array' % ctx)
        if d['kind'] == 'address' and d['form'] == 'split' and d['count'] is None:
            pass
        for (st, sz, label) in _spans(d):
            if st < 0 or st + sz > total:
                raise GenError('%s: %s occupies bits %d..%d, beyond struct size %d bytes'
                               % (ctx, label, st, st + sz - 1, s['size']))
            mask = ((1 << sz) - 1) << st
            if used & mask:
                for om, ol in owners:
                    if om & mask:
                        raise GenError('%s: %s (bits %d..%d) overlaps %s'
                                       % (ctx, label, st, st + sz - 1, ol))
            used |= mask
            owners.append((mask, '%s' % label))
    full = (1 << total) - 1
    gap = full & ~used
    s['gap_mask'] = gap
    if gap and not s['allow_gaps']:
        ranges, b = [], 0
        while b < total:
            if gap >> b & 1:
                e = b
                while e + 1 < total and gap >> (e + 1) & 1:
                    e += 1
                ranges.append('%d..%d' % (b, e) if e > b else str(b))
                b = e + 1
            else:
                b += 1
        raise GenError('%s: bits not covered by any field: %s (declare them as unk_* '
                       'fields with status="U", or set allow_gaps="true")'
                       % (sctx, ', '.join(ranges)))


# ------------------------------------------------------------ python output

PY_HEADER = '''
try:
    from .. import packrt as _rt        # package import: tools.agxgen.gen.<module>
except ImportError:
    import packrt as _rt                # tools/agxgen on sys.path
GapError, UnresolvedSymbol, Sym, RawFloat, Reloc = _rt.GapError, _rt.UnresolvedSymbol, _rt.Sym, _rt.RawFloat, _rt.Reloc
_Struct = _rt.Struct
'''


def module_name(xml_path):
    """name of the generated Python module / C header (without extension) of an XML file: agx3_cmd.xml -> agx3_pack, agx3_<x>.xml -> agx3_<x>_pack"""
    stem = os.path.splitext(os.path.basename(xml_path))[0]
    return 'agx3_pack' if stem == 'agx3_cmd' else stem + '_pack'


def gen_python(m):
    out = ['# Generated by genpack.py from %s. DO NOT EDIT.' % os.path.basename(m.path),
           '# pylint: skip-file', PY_HEADER.strip('\n')]
    used = m.used_imports()
    for i, (fn, im) in enumerate(m.imports):
        out.append('try:')
        out.append('    from . import %s as _i%d      # sibling generated module (agx3 import of %s)' % (module_name(im.path), i, fn))
        out.append('except ImportError:')
        out.append('    import %s as _i%d' % (module_name(im.path), i))
    out.append('')
    for n, i in sorted(used.items(), key=lambda x: (x[1], x[0])):
        out.append('%s = _i%d.%s' % (n, i, n))
    if used:
        out.append('')
    out.append('SOURCE = %r' % os.path.basename(m.path))
    out.append('ENUMS = {')
    for en, e in m.enums.items():
        out.append('    %r: {%s},' % (en, ', '.join('%r: %d' % nv for nv in e['values'])))
    out.append('}')
    out.append('ENUM_STATUS = {      # status of the enum values given one in the XML (H or U); values without a status are seen in the corpus')
    for en, e in m.enums.items():
        if e['status']:
            out.append('    %r: %r,' % (en, dict(e['status'])))
    out.append('}')
    out.append('')
    for en, e in m.enums.items():
        out.append('')
        out.append('class %s(object):' % en)
        out.append('    """enum %s"""' % en)
        for vn, vv in e['values']:
            out.append('    %s = %d' % (vn + '_' if keyword.iskeyword(vn) else vn, vv))
        if not e['values']:
            out.append('    pass')
    for sn, s in m.structs.items():
        out.append('')
        out.append('')
        out.append('class %s(_Struct):' % sn)
        out.append('    NAME = %r' % sn)
        out.append('    SIZE = %d' % s['size'])
        out.append('    ALLOW_GAPS = %r' % s['allow_gaps'])
        out.append('    GAP_MASK = 0x%x' % s['gap_mask'])
        out.append('    __slots__ = (%s)' % ''.join('%r, ' % d['name'] for d in s['fields']))
        out.append('    _FIELDS = (')
        for d in s['fields']:
            out.append('        %r,' % (d,))
        out.append('    )')
    out.append('')
    out.append('')
    out.append('STRUCTS = {')
    for sn in m.structs:
        out.append('    %r: %s,' % (sn, sn))
    out.append('}')
    if m.imports:
        out.append('ALL_STRUCTS = dict(%s)' % ', '.join(['**_i%d.ALL_STRUCTS' % i for i in range(len(m.imports))] + ['**STRUCTS']))
        out.append('ALL_ENUMS = dict(%s)' % ', '.join(['**_i%d.ALL_ENUMS' % i for i in range(len(m.imports))] + ['**ENUMS']))
        out.append('_rt.bind(STRUCTS, ALL_STRUCTS, ALL_ENUMS)')
    else:
        out.append('ALL_STRUCTS, ALL_ENUMS = STRUCTS, ENUMS')
        out.append('_rt.bind(STRUCTS, STRUCTS, ENUMS)')
    out.append('')
    out.append('')
    out.append('def unknown_fields():')
    out.append('    """Every field with status U or H, for coverage reports."""')
    out.append('    res = []')
    out.append('    for sname, cls in STRUCTS.items():')
    out.append('        for f in cls._FIELDS:')
    out.append("            if f['status'] in ('U', 'H'):")
    out.append("                res.append({'struct': sname, 'field': f['name'], 'start': f['start'],")
    out.append("                            'size': f['size'], 'type': f['type'], 'status': f['status'],")
    out.append("                            'count': f['count']})")
    out.append('    return res')
    out.append('')
    return '\n'.join(out)


# ------------------------------------------------------------------ C output

def _cname(prefix, n):
    return '%s%s' % (prefix, snake(n))


def _ctype(d):
    k = d['kind']
    if k in ('uint', 'hex'):
        return 'uint64_t' if d['size'] > 32 or d['mod'] else 'uint32_t'
    if k == 'int':
        return 'int64_t' if d['size'] > 32 or d['mod'] else 'int32_t'
    if k == 'bool':
        return 'bool'
    if k == 'float':
        return 'float'
    if k in ('ufixed', 'sfixed'):
        return 'double'
    if k == 'enum':
        return 'enum agx3_%s' % snake(d['enum'])
    if k == 'address':
        return 'uint64_t'
    return 'struct agx3_%s' % snake(d['struct'])


def _c_enc(d, mem):
    k, size = d['kind'], d['size']
    if k in ('uint', 'hex', 'int'):
        cast = '(uint64_t)(int64_t)' if k == 'int' else '(uint64_t)'
        m = d['mod']
        if not m:
            return '%s(%s)' % (cast, mem)
        if m[0] == 'log2':
            return 'agx3__log2((uint64_t)%s)' % mem
        if m[0] == 'minus':
            return '%s((int64_t)%s - %d)' % ('(uint64_t)', mem, m[1])
        return '((uint64_t)%s >> %d)' % (mem, m[1])
    if k == 'bool':
        return '(%s ? 1u : 0u)' % mem
    if k == 'float':
        return '(uint64_t)agx3__f2u(%s)' % mem
    if k == 'enum':
        return '(uint64_t)%s' % mem
    if k == 'ufixed':
        return '(uint64_t)(%s * (double)(UINT64_C(1) << %d) + 0.5)' % (mem, d['frac'])
    if k == 'sfixed':
        v = '(%s * (double)(UINT64_C(1) << %d))' % (mem, d['frac'])
        return '(uint64_t)(int64_t)(%s < 0 ? %s - 0.5 : %s + 0.5)' % (v, v, v)
    if k == 'address':
        return '((%s - UINT64_C(0x%x)) >> %d)' % (mem, d['bias'], d['shift'])
    raise AssertionError(k)


def _c_dec(d, raw):
    k, size = d['kind'], d['size']
    if k in ('uint', 'hex', 'int'):
        x = 'agx3__sext(%s, %d)' % (raw, size) if k == 'int' else raw
        m = d['mod']
        if m:
            if m[0] == 'log2':
                x = '(UINT64_C(1) << %s)' % x
            elif m[0] == 'minus':
                x = '(%s + %d)' % (x, m[1])
            else:
                x = '(%s << %d)' % (x, m[1])
        return x
    if k == 'bool':
        return '(%s != 0)' % raw
    if k == 'float':
        return 'agx3__u2f((uint32_t)%s)' % raw
    if k == 'enum':
        return '(%s)%s' % (_ctype(d), raw)
    if k == 'ufixed':
        return '((double)%s / (double)(UINT64_C(1) << %d))' % (raw, d['frac'])
    if k == 'sfixed':
        return '((double)agx3__sext(%s, %d) / (double)(UINT64_C(1) << %d))' % (raw, size, d['frac'])
    if k == 'address':
        return '((%s << %d) + UINT64_C(0x%x))' % (raw, d['shift'], d['bias'])
    raise AssertionError(k)


def _guard(path):
    """include guard: AGX3_PACK_H for the default agx3_cmd.xml, AGX3_<STEM>_PACK_H for any other XML (several generated headers can be included together)"""
    stem = os.path.splitext(os.path.basename(path))[0]
    if stem in ('agx3_cmd', ''):
        return 'AGX3_PACK_H'
    stem = re.sub(r'[^A-Za-z0-9]', '_', stem).upper()
    if stem.startswith('AGX3_'): stem = stem[5:]
    return 'AGX3_%s_PACK_H' % stem


def gen_c(m):
    guard = _guard(m.path)
    L = ['/* Generated by genpack.py from %s. DO NOT EDIT. */' % os.path.basename(m.path),
         '#ifndef %s' % guard, '#define %s' % guard, '',
         '#include "agx3_packrt.h"'] + ['#include "%s.h"' % module_name(im.path) for _f, im in m.imports] + ['']
    for en, e in m.enums.items():
        L.append('enum agx3_%s {' % snake(en))
        for vn, vv in e['values']:
            L.append('   AGX3_%s_%s = %d,' % (snake(en).upper(), snake(vn).upper(), vv))
        L.append('};')
        L.append('')
    for sn, s in m.structs.items():
        sc = snake(sn)
        L.append('#define AGX3_%s_LENGTH %d' % (sc.upper(), s['size']))
        L.append('struct agx3_%s {' % sc)
        for d in s['fields']:
            arr = '[%d]' % d['count'] if d['count'] is not None else ''
            L.append('   %s %s%s;' % (_ctype(d), d['name'], arr))
        L.append('};')
        L.append('')
        # pack
        L.append('static inline void')
        L.append('agx3_%s_pack(uint32_t *out, const struct agx3_%s *in)' % (sc, sc))
        L.append('{')
        L.append('   memset(out, 0, AGX3_%s_LENGTH);' % sc.upper())
        for d in s['fields']:
            ind = '   '
            arr = d['count'] is not None
            if arr:
                L.append('   for (unsigned i = 0; i < %d; i++) {' % d['count'])
                ind = '      '
            mem = 'in->%s%s' % (d['name'], '[i]' if arr else '')

            def at(bit):
                return '%d + i * %d' % (bit, d['stride']) if arr else '%d' % bit
            if d['kind'] == 'struct':
                L.append('%sagx3_%s_pack(out + (%s) / 32, &%s);'
                         % (ind, snake(d['struct']), at(d['start']), mem))
            else:
                parts = d['parts'] or [(d['start'], d['size'])]
                if len(parts) == 1:
                    L.append('%sagx3__put(out, %s, %d, %s);'
                             % (ind, at(parts[0][0]), parts[0][1], _c_enc(d, mem)))
                else:
                    L.append('%s{' % ind)
                    L.append('%s   uint64_t raw = %s;' % (ind, _c_enc(d, mem)))
                    for (ps, pz) in parts:
                        L.append('%s   agx3__put(out, %s, %d, raw);' % (ind, at(ps), pz))
                        L.append('%s   raw >>= %d;' % (ind, pz))
                    L.append('%s}' % ind)
            if arr:
                L.append('   }')
        L.append('}')
        L.append('')
        # unpack
        L.append('static inline void')
        L.append('agx3_%s_unpack(struct agx3_%s *out, const uint32_t *in)' % (sc, sc))
        L.append('{')
        L.append('   uint64_t raw;')
        L.append('   (void)raw;')
        for d in s['fields']:
            ind = '   '
            arr = d['count'] is not None
            if arr:
                L.append('   for (unsigned i = 0; i < %d; i++) {' % d['count'])
                ind = '      '
            mem = 'out->%s%s' % (d['name'], '[i]' if arr else '')

            def at(bit):
                return '%d + i * %d' % (bit, d['stride']) if arr else '%d' % bit
            if d['kind'] == 'struct':
                L.append('%sagx3_%s_unpack(&%s, in + (%s) / 32);'
                         % (ind, snake(d['struct']), mem, at(d['start'])))
            else:
                parts = d['parts'] or [(d['start'], d['size'])]
                L.append('%sraw = 0;' % ind)
                got = 0
                for (ps, pz) in parts:
                    L.append('%sraw |= agx3__get(in, %s, %d)%s;'
                             % (ind, at(ps), pz, ' << %d' % got if got else ''))
                    got += pz
                L.append('%s%s = %s;' % (ind, mem, _c_dec(d, 'raw')))
            if arr:
                L.append('   }')
        L.append('}')
        L.append('')
    L.append('#endif /* %s */' % guard)
    L.append('')
    return '\n'.join(L)


# ------------------------------------------------------------------ driver

def _exec_python(m, installed):
    """exec the generated Python of model m (its imports first, freshly generated and registered under their module names in sys.modules,
    so the check does not depend on committed gen/ files); returns the module namespace"""
    for _fn, im in m.imports:
        name = module_name(im.path)
        if name not in installed:
            installed[name] = _exec_python(im, installed)
    ns = {'__name__': module_name(m.path) + '_check', '__package__': None}
    saved = {n: sys.modules.get(n) for n in installed}
    for n, v in installed.items():
        sys.modules[n] = types.SimpleNamespace(**v)
    try:
        exec(compile(gen_python(m), '<genpack %s>' % os.path.basename(m.path), 'exec'), ns)
    finally:
        for n, v in saved.items():
            if v is None:
                sys.modules.pop(n, None)
            else:
                sys.modules[n] = v
    return ns


def build(path):
    """Load, generate, and self-validate (defaults must pack). Returns
    (model, python_source, c_source)."""
    m = load(path)
    py = gen_python(m)
    ns = _exec_python(m, {})
    for sn in m.structs:
        try:
            ns[sn]().pack()
        except (ValueError, KeyError) as e:
            raise GenError('%s: struct %s: defaults do not pack: %s' % (path, sn, e))
    return m, py, gen_c(m)


def stats(m):
    """[(struct name, bits, P, H, U, zero, gap)] in file order, for the structs the file defines.  Bits of nested structs (also imported ones) count
    under the nested struct's own field statuses; U is status U apart from zero_* fields, which are counted in `zero` (all their bits are zero in
    every captured object); gap = bits no field covers (allow_gaps structs).  P + H + U + zero + gap == bits."""
    memo = {}

    def count(name):
        if name not in memo:
            st = m.struct(name)
            c = {'P': 0, 'H': 0, 'U': 0, 'zero': 0}
            for d in st['fields']:
                n = d['count'] or 1
                if d['kind'] == 'struct':
                    for k, v in count(d['struct']).items():
                        c[k] += v * n
                elif d['name'].startswith('zero_') and d['status'] == 'U':
                    c['zero'] += d['size'] * n
                else:
                    c[d['status']] += d['size'] * n
            memo[name] = c
        return memo[name]
    out = []
    for name, st in m.structs.items():
        c = count(name)
        bits = st['size'] * 8
        out.append((name, bits, c['P'], c['H'], c['U'], c['zero'], bits - c['P'] - c['H'] - c['U'] - c['zero']))
    return out


def format_stats(m):
    rows = stats(m)
    w = max([len(r[0]) for r in rows] + [5])
    lines = ['%-*s %7s %7s %7s %7s %7s %7s' % (w, 'struct', 'bits', 'P', 'H', 'U', 'zero', 'gap')]
    for r in rows:
        lines.append('%-*s %7d %7d %7d %7d %7d %7d' % ((w,) + r))
    lines.append('%-*s %7d %7d %7d %7d %7d %7d' % ((w, 'total') + tuple(sum(r[i] for r in rows) for i in range(1, 7))))
    return lines


ALL_XML = ('agx3_cmd.xml', 'agx3_user.xml', 'agx3_desc.xml')       # the files of this tool, regenerated by --all


def _write(path, text):
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    with open(path, 'w') as f:
        f.write(text)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('xml', nargs='?', default=DEFAULT_XML)
    ap.add_argument('--py', default=None, help='output Python module (default: gen/<module name of the XML>.py)')
    ap.add_argument('--h', default=None, help='output C header (default: gen/<module name of the XML>.h)')
    ap.add_argument('--check', action='store_true', help='validate the XML only')
    ap.add_argument('--stats', action='store_true', help='print bits per struct and in total by status: P, H, U (unk_*), zero (zero_*), gap')
    ap.add_argument('--all', action='store_true', help='regenerate the files of all of %s' % ', '.join(ALL_XML))
    a = ap.parse_args(argv)
    if a.all:
        if a.py or a.h or a.check or a.stats or a.xml != DEFAULT_XML:
            ap.error('--all takes no other arguments')
        rc = 0
        for fn in ALL_XML:
            rc |= main([os.path.join(HERE, fn)])
        return rc
    try:
        m, py, c = build(a.xml)
    except GenError as e:
        print('genpack: error: %s' % e, file=sys.stderr)
        return 1
    if a.stats:
        print('\n'.join(format_stats(m)))
        return 0
    if a.check:
        nf = sum(len(s['fields']) for s in m.structs.values())
        print('%s: OK (%d enums, %d structs, %d fields)'
              % (a.xml, len(m.enums), len(m.structs), nf))
        return 0
    stem = os.path.join(HERE, 'gen', module_name(a.xml))
    a.py, a.h = a.py or stem + '.py', a.h or stem + '.h'
    _write(a.py, py)
    _write(a.h, c)
    print('wrote %s and %s' % (a.py, a.h))
    return 0


if __name__ == '__main__':
    sys.exit(main())
