# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""packrt: the runtime shared by every generated pack module (gen/agx3_*_pack.py).

Hand-written.  The generated modules (genpack.py) contain only tables and one class per struct / enum; everything else lives here, so a
Sym, RawFloat, Reloc or GapError of one generated module is the same class as in every other one:

    Sym(role, offset)       symbolic address (base VA of an address-map role plus an offset)
    RawFloat(bits)          float32 pattern that does not survive a Python float (signalling NaN)
    Reloc                   relocation site of a packed address field
    GapError, UnresolvedSymbol
    Struct                  base class of the generated struct classes (pack / unpack / to_dict / ...)
    bind(...)               called by each generated module to give its classes their type tables

Importable as `tools.agxgen.packrt` (package) and as top-level `packrt` (tools/agxgen on sys.path).  Both names are the same module object:
the module registers itself under both names, so mixing the two import styles in one process does not duplicate the classes.
"""
import sys
import struct as _st
from collections import namedtuple as _nt

_M64 = (1 << 64) - 1


class GapError(ValueError):
    """A bit not covered by any field is non-zero (struct has allow_gaps)."""


class UnresolvedSymbol(KeyError):
    pass


class Sym(object):
    """Symbolic address: base VA of address-map role plus an offset."""
    __slots__ = ('role', 'offset')

    def __init__(self, role, offset=0):
        self.role = role
        self.offset = offset

    def __eq__(self, o):
        return isinstance(o, Sym) and (self.role, self.offset) == (o.role, o.offset)

    def __ne__(self, o):
        return not self.__eq__(o)

    def __hash__(self):
        return hash((self.role, self.offset))

    def __repr__(self):
        return 'Sym(%r, %d)' % (self.role, self.offset)

    def __str__(self):
        return '%s+0x%x' % (self.role, self.offset)


class RawFloat(object):
    """float32 bit pattern that does not survive a round trip through a
    Python float (signalling NaN payloads and the like)."""
    __slots__ = ('bits',)

    def __init__(self, bits):
        self.bits = bits

    def __eq__(self, o):
        return isinstance(o, RawFloat) and self.bits == o.bits

    def __ne__(self, o):
        return not self.__eq__(o)

    def __hash__(self):
        return hash(('RawFloat', self.bits))

    def __repr__(self):
        return 'RawFloat(0x%08x)' % self.bits


# offset: byte offset in the outermost struct of the (first part of the) field;
# field: dotted path; form: address form; sym: Sym; va: resolved VA;
# parts: tuple of (absolute bit start, bit size), low piece first
Reloc = _nt('Reloc', 'offset field form sym va parts')


def _fbits(x):
    if isinstance(x, RawFloat):
        return x.bits
    try:
        return int.from_bytes(_st.pack('<f', x), 'little')
    except OverflowError:
        raise ValueError('float %r out of float32 range' % (x,))


def _bits_float(bits):
    raw = bits.to_bytes(4, 'little')
    f = _st.unpack('<f', raw)[0]
    if _st.pack('<f', f) == raw:
        return f
    return RawFloat(bits)


def _sext(v, size):
    return v - (1 << size) if v >> (size - 1) else v


def enc_scalar(f, x, enums):
    kind, size = f['kind'], f['size']
    if kind in ('uint', 'hex', 'int'):
        if isinstance(x, bool) or not isinstance(x, int):
            raise ValueError('expected int, got %r' % (x,))
        m = f['mod']
        if m:
            if m[0] == 'log2':
                if x <= 0 or x & (x - 1):
                    raise ValueError('%d is not a power of two' % x)
                x = x.bit_length() - 1
            elif m[0] == 'minus':
                x -= m[1]
            else:
                if x & ((1 << m[1]) - 1):
                    raise ValueError('%d is not a multiple of %d' % (x, 1 << m[1]))
                x >>= m[1]
        if kind == 'int':
            if not -(1 << (size - 1)) <= x < (1 << (size - 1)):
                raise ValueError('%d does not fit in %d signed bits' % (x, size))
            return x & ((1 << size) - 1)
        if not 0 <= x < (1 << size):
            raise ValueError('%d does not fit in %d bits' % (x, size))
        return x
    if kind == 'bool':
        if x is True or x is False or x in (0, 1):
            return int(x)
        raise ValueError('expected bool, got %r' % (x,))
    if kind == 'float':
        if isinstance(x, int) and not isinstance(x, bool):
            x = float(x)
        if not isinstance(x, (float, RawFloat)):
            raise ValueError('expected float, got %r' % (x,))
        return _fbits(x)
    if kind == 'enum':
        if isinstance(x, str):
            vals = enums[f['enum']]
            if x not in vals:
                raise ValueError('%r is not a value of enum %s' % (x, f['enum']))
            return vals[x]
        if isinstance(x, int) and not isinstance(x, bool):
            if not 0 <= x < (1 << size):
                raise ValueError('%d does not fit in %d bits' % (x, size))
            return x
        raise ValueError('expected enum name or int, got %r' % (x,))
    # fixed point
    try:
        raw = round(x * (1 << f['frac']))
    except (TypeError, ValueError, OverflowError):
        raise ValueError('bad fixed-point value %r' % (x,))
    if kind == 'ufixed':
        if not 0 <= raw < (1 << size):
            raise ValueError('%r does not fit ufixed %d.%d' % (x, size, f['frac']))
        return raw
    if not -(1 << (size - 1)) <= raw < (1 << (size - 1)):
        raise ValueError('%r does not fit sfixed %d.%d' % (x, size, f['frac']))
    return raw & ((1 << size) - 1)


def dec_scalar(f, raw, enum_rev):
    kind, size = f['kind'], f['size']
    if kind in ('uint', 'hex', 'int'):
        x = _sext(raw, size) if kind == 'int' else raw
        m = f['mod']
        if m:
            if m[0] == 'log2':
                x = 1 << x
            elif m[0] == 'minus':
                x += m[1]
            else:
                x <<= m[1]
        return x
    if kind == 'bool':
        return bool(raw)
    if kind == 'float':
        return _bits_float(raw)
    if kind == 'enum':
        return enum_rev[f['enum']].get(raw, raw)
    if kind == 'ufixed':
        return raw / (1 << f['frac'])
    return _sext(raw, size) / (1 << f['frac'])


def _default(f, ctx):
    if f['kind'] == 'struct':
        cls = ctx._STRUCTS[f['struct']]
        if f['count'] is None:
            return cls()
        return [cls() for _ in range(f['count'])]
    if f['kind'] == 'address':
        d = f['default'] if f['default'] is not None else f['bias']
    elif f['default'] is not None:
        d = f['default']
    else:
        d = dec_scalar(f, 0, ctx._ENUM_REV)
    if f['count'] is None:
        return d
    return [d] * f['count']


def _norm1(f, x, ctx):
    k = f['kind']
    if k == 'struct':
        return (type(x), x._key())
    if k == 'float':
        try:
            return _fbits(x)
        except ValueError:
            return ('f64', repr(x))
    if k == 'enum':
        if isinstance(x, str):
            return ctx._ENUMS[f['enum']].get(x, x)
        return x
    if k == 'bool':
        return bool(x)
    if k in ('ufixed', 'sfixed'):
        return float(x)
    return x


def _fmt1(f, x):
    k = f['kind']
    if k == 'hex' and isinstance(x, int):
        return '0x%x' % x
    if k == 'address':
        return str(x) if isinstance(x, Sym) else '0x%x' % x
    if k == 'enum' and isinstance(x, int):
        return '%d?' % x
    if k == 'enum':
        return x
    return repr(x)


def _dict1(f, x):
    k = f['kind']
    if k == 'struct':
        return x.to_dict()
    if k == 'address' and isinstance(x, Sym):
        return {'sym': x.role, 'offset': x.offset}
    if k == 'float':
        if isinstance(x, float) and x - x == 0:
            return x
        return {'f32_bits': '0x%08x' % _fbits(x)}
    return x


def _undict1(f, x, ctx):
    k = f['kind']
    if k == 'struct':
        return ctx._STRUCTS[f['struct']].from_dict(x)
    if k == 'address' and isinstance(x, dict):
        return Sym(x['sym'], x.get('offset', 0))
    if k == 'float' and isinstance(x, dict):
        return RawFloat(int(x['f32_bits'], 0))
    if k == 'float' and not isinstance(x, float):
        return float(x)
    return x


class Struct(object):
    __slots__ = ('relocs', 'gap_bits')
    _STRUCTS = {}
    _ENUMS = {}
    _ENUM_REV = {}
    NAME = ''
    SIZE = 0
    ALLOW_GAPS = False
    GAP_MASK = 0
    _FIELDS = ()

    def __init__(self, **kw):
        names = set(f['name'] for f in self._FIELDS)
        for k in kw:
            if k not in names:
                raise TypeError('%s has no field %r' % (self.NAME, k))
        for f in self._FIELDS:
            n = f['name']
            setattr(self, n, kw[n] if n in kw else _default(f, self))
        self.relocs = []
        self.gap_bits = 0

    @classmethod
    def fields(cls):
        """Metadata: list of dicts with name, start, size, type, status
        (plus kind, count, stride, parts, ...)."""
        return [dict(f) for f in cls._FIELDS]

    # ------------------------------------------------------------ pack
    def _items(self, f):
        val = getattr(self, f['name'])
        if f['count'] is None:
            return [(0, val, f['name'])]
        if len(val) != f['count']:
            raise ValueError('%s.%s: expected %d elements, got %d'
                             % (self.NAME, f['name'], f['count'], len(val)))
        return [(i * f['stride'], val[i], '%s[%d]' % (f['name'], i))
                for i in range(f['count'])]

    def _pack_int(self, addr_map, relocs, base, path):
        v = 0
        for f in self._FIELDS:
            for delta, x, label in self._items(f):
                fp = path + label
                kind = f['kind']
                if kind == 'struct':
                    sc = self._STRUCTS[f['struct']]
                    if not isinstance(x, sc):
                        raise ValueError('%s.%s: expected %s' % (self.NAME, fp, f['struct']))
                    v |= x._pack_int(addr_map, relocs, base + f['start'] + delta,
                                     fp + '.') << (f['start'] + delta)
                    continue
                try:
                    if kind == 'address':
                        raw = enc_addr(f, x, addr_map, relocs, base, delta, fp)
                    else:
                        raw = enc_scalar(f, x, self._ENUMS)
                except ValueError as e:
                    raise ValueError('%s.%s: %s' % (self.NAME, fp, e))
                for (ps, pz) in (f['parts'] or [(f['start'], f['size'])]):
                    v |= (raw & ((1 << pz) - 1)) << (ps + delta)
                    raw >>= pz
        return v

    def pack_ex(self, addr_map=None):
        """Returns (bytes, relocs); relocs lists every address field that held
        a Sym (byte offset, field path, form, sym, resolved VA, bit parts)."""
        relocs = []
        v = self._pack_int(addr_map, relocs, 0, '')
        self.relocs = relocs
        return v.to_bytes(self.SIZE, 'little'), relocs

    def pack(self, addr_map=None):
        """Packed bytes; self.relocs is set to the relocation sites."""
        return self.pack_ex(addr_map)[0]

    # ---------------------------------------------------------- unpack
    @classmethod
    def unpack(cls, data, symbolizer=None, strict=True):
        data = bytes(data)
        if len(data) != cls.SIZE:
            raise ValueError('%s: expected %d bytes, got %d' % (cls.NAME, cls.SIZE, len(data)))
        return cls._unpack_int(int.from_bytes(data, 'little'), symbolizer, strict, 0)

    @classmethod
    def _unpack_int(cls, v, symbolizer, strict, base):
        gap = v & cls.GAP_MASK
        if gap and strict:
            raise GapError('%s: non-zero bits in undeclared gap: 0x%x' % (cls.NAME, gap))
        obj = cls.__new__(cls)
        obj.relocs = []
        obj.gap_bits = gap
        for f in cls._FIELDS:
            vals = []
            for i in range(f['count'] or 1):
                delta = i * (f['stride'] or 0)
                if f['kind'] == 'struct':
                    sc = cls._STRUCTS[f['struct']]
                    sub = (v >> (f['start'] + delta)) & ((1 << f['size']) - 1)
                    vals.append(sc._unpack_int(sub, symbolizer, strict, 0))
                    continue
                raw, got = 0, 0
                for (ps, pz) in (f['parts'] or [(f['start'], f['size'])]):
                    raw |= ((v >> (ps + delta)) & ((1 << pz) - 1)) << got
                    got += pz
                if f['kind'] == 'address':
                    x = ((raw << f['shift']) + f['bias']) & _M64
                    if symbolizer is not None and not (f.get('nullable') and raw == 0):     # nullable: raw 0 means "none", never a symbol
                        s = symbolizer(x)
                        if s is not None:
                            x = s
                    vals.append(x)
                else:
                    vals.append(dec_scalar(f, raw, cls._ENUM_REV))
            setattr(obj, f['name'], vals if f['count'] is not None else vals[0])
        return obj

    # --------------------------------------------------- compare / show
    def _key(self):
        out = []
        for f in self._FIELDS:
            val = getattr(self, f['name'])
            if f['count'] is None:
                out.append(_norm1(f, val, self))
            else:
                out.append(tuple(_norm1(f, x, self) for x in val))
        return tuple(out)

    def __eq__(self, o):
        return type(self) is type(o) and self._key() == o._key()

    def __ne__(self, o):
        return not self.__eq__(o)

    __hash__ = None

    def __repr__(self):
        parts = []
        for f in self._FIELDS:
            val = getattr(self, f['name'])
            if f['count'] is None:
                s = _fmt1(f, val)
            else:
                s = '[' + ', '.join(_fmt1(f, x) for x in val) + ']'
            parts.append('%s=%s' % (f['name'], s))
        return '%s(%s)' % (self.NAME, ', '.join(parts))

    def to_dict(self):
        """JSON-able dict: enums as names, symbols as {sym, offset}."""
        d = {}
        for f in self._FIELDS:
            val = getattr(self, f['name'])
            if f['count'] is None:
                d[f['name']] = _dict1(f, val)
            else:
                d[f['name']] = [_dict1(f, x) for x in val]
        return d

    @classmethod
    def from_dict(cls, d):
        names = set(f['name'] for f in cls._FIELDS)
        bad = sorted(set(d) - names)
        if bad:
            raise ValueError('%s: unknown field(s) %s' % (cls.NAME, ', '.join(bad)))
        kw = {}
        for f in cls._FIELDS:
            if f['name'] in d:
                x = d[f['name']]
                if f['count'] is None:
                    kw[f['name']] = _undict1(f, x, cls)
                else:
                    kw[f['name']] = [_undict1(f, e, cls) for e in x]
        return cls(**kw)


def enc_addr(f, x, addr_map, relocs, base, delta, path):
    sym = None
    if isinstance(x, Sym):
        if addr_map is None:
            raise ValueError('symbol %s needs an address map' % (x,))
        if x.role not in addr_map:
            raise UnresolvedSymbol('no base address for role %r (symbol %s)' % (x.role, x))
        va = addr_map[x.role] + x.offset
        sym = x
    elif isinstance(x, int) and not isinstance(x, bool):
        va = x
    else:
        raise ValueError('expected int VA or Sym, got %r' % (x,))
    if not 0 <= va <= _M64:
        raise ValueError('VA 0x%x outside 64 bits' % va)
    sh, size = f['shift'], f['size']
    raw = va - f['bias']
    if f['trunc']:
        raw = ((raw & _M64) >> sh) & ((1 << size) - 1)
    else:
        if raw < 0:
            raise ValueError('VA 0x%x below bias 0x%x' % (va, f['bias']))
        if raw & ((1 << sh) - 1):
            raise ValueError('VA 0x%x not aligned to %d bytes' % (va, 1 << sh))
        raw >>= sh
        if raw >> size:
            raise ValueError('VA 0x%x does not fit in %d bits' % (va, size))
    if sym is not None:
        parts = tuple((base + ps + delta, pz)
                      for (ps, pz) in (f['parts'] or [(f['start'], f['size'])]))
        relocs.append(Reloc(parts[0][0] // 8, path, f['form'], sym, va, parts))
    return raw


def bind(local, all_structs, all_enums):
    """give the generated struct classes `local` ({name: class}) their type tables: all_structs / all_enums include the types imported from other generated modules"""
    rev = {k: {v: n for n, v in d.items()} for k, d in all_enums.items()}
    for cls in local.values():
        cls._STRUCTS = all_structs
        cls._ENUMS = all_enums
        cls._ENUM_REV = rev


# one module object under both import names (package and top level), see the module docstring
_self = sys.modules[__name__]
_canon = sys.modules.setdefault('packrt', _self)
if _canon is not _self:
    sys.modules[__name__] = _canon
