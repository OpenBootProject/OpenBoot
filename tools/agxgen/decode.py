#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen pass model: everything decoded from one render pass of a capture, with one symbol type and one address map.

    decode_pass(scene, record=None) -> Pass       submit (userblock.py) + VDM stream and PPP records (stream.py) + descriptor objects and ESL blobs (desc.py)
    encode_pass(pass, addr_map)     -> Image      {allocation role: {offset: bytes}} + the submit command bytes + every relocation site
    Pass.to_dict() / Pass.from_dict(d)            JSON-able (blob bytes as hex)
    diff_pass(a, b)                 -> [Diff]     field-level difference of two passes; addresses are compared as symbols (role, offset)
    python3 -m tools.agxgen diff <sceneA> <sceneB> [--pass N] [--ignore FIELD]... [--no-default-ignore]     one line per differing field: object path, field, value A, value B
    (pass_id is left out by default: DEFAULT_IGNORE)

All addresses are `Sym(role, offset)` of the one runtime (packrt.py): the symbol of the submit, of the stream, of a descriptor and of a blob compare equal.
The address map is {role: base VA}; `scene_addr_map(scene)` is the capture's own.  Object paths of a diff:
    submit.header | submit.user | submit.trailer_header | submit.entry[i]
    stream | stream[i].<struct> (the blocks in stream order; a PPP block is `.pair` and `.record`)
    obj.<kind>.<how> (descriptor objects, `how` as desc.py names them with spaces as _) | blob.<how>
The location of an object or blob (role+offset) is compared too, as the field `@`.
"""
import collections
import hashlib
import os
import struct
import sys

try:
    from . import capture, desc, scenecache, stream, userblock
    from .gen import agx3_desc_pack as D
    from .gen import agx3_pack as P
    from .packrt import Sym, _fbits
except ImportError:                        # run as a script from tools/agxgen
    import capture, desc, scenecache, stream, userblock
    from gen import agx3_desc_pack as D
    from gen import agx3_pack as P
    from packrt import Sym, _fbits

DEFAULT_IGNORE = ('pass_id',)      # fields diff_pass leaves out unless told otherwise: pass_id (user word +0x810) is U, differs in every capture and comes from the submitter

PassSite = collections.namedtuple('PassSite', 'where offset field form sym va parts')   # where: 'command' or an allocation role; offset inside that
Diff = collections.namedtuple('Diff', 'path field a b')


class PassError(ValueError):
    pass


scene_addr_map = userblock.scene_addr_map


class PassBlob(object):
    """an opaque ESL program: where it lives, its captured bytes, and the address sites inside it (desc.Site: offset, form, va, sym)"""
    def __init__(self, role, offset, data, sites, how):
        self.role, self.offset, self.data, self.sites, self.how = role, offset, bytes(data), list(sites), how

    @property
    def length(self):
        return len(self.data)

    @property
    def sha256(self):
        return hashlib.sha256(self.data).hexdigest()

    def __eq__(self, o):
        return isinstance(o, PassBlob) and self._key() == o._key()

    __hash__ = None

    def _key(self):
        return (self.role, self.offset, self.data, tuple(self.sites), self.how)

    def to_dict(self):
        return {'role': self.role, 'offset': self.offset, 'how': self.how, 'sha256': self.sha256, 'data': self.data.hex(),
                'sites': [{'offset': s.offset, 'form': s.form, 'va': s.va, 'sym': _sym_dict(s.sym)} for s in self.sites]}

    @classmethod
    def from_dict(cls, d):
        sites = [desc.Site(s['offset'], s['form'], s['va'], _dict_sym(s['sym'])) for s in d['sites']]
        b = cls(d['role'], d['offset'], bytes.fromhex(d['data']), sites, d['how'])
        if b.sha256 != d['sha256']:
            raise PassError('blob %s+0x%x: sha256 does not match its data' % (b.role, b.offset))
        return b


def _sym_dict(s):
    return None if s is None else {'sym': s.role, 'offset': s.offset}


def _dict_sym(d):
    return None if d is None else Sym(d['sym'], d.get('offset', 0))


class Pass(object):
    """name / index: which scene and record it came from (informational, not compared); submit: userblock.Submit; stream: stream.PassStream;
    objects: [desc.DescObject]; blobs: [PassBlob]"""
    def __init__(self, submit, stream_, objects, blobs, name='', index=0, rolemap=None):
        self.submit, self.stream, self.objects, self.blobs = submit, stream_, list(objects), list(blobs)
        self.name, self.index = name, index
        self.rolemap = rolemap          # canonical decode: {capture role: layout role} (layout.py); None when the roles are the capture's own

    def __eq__(self, o):
        return (isinstance(o, Pass) and self.submit == o.submit and self.stream == o.stream and self.blobs == o.blobs
                and [_okey(x) for x in self.objects] == [_okey(x) for x in o.objects])

    __hash__ = None

    def to_dict(self):
        return {'name': self.name, 'index': self.index, 'submit': self.submit.to_dict(), 'stream': self.stream.to_dict(),
                'objects': [{'kind': o.kind, 'role': o.role, 'offset': o.offset, 'size': o.size, 'how': o.how, 'value': o.value.to_dict()} for o in self.objects],
                'blobs': [b.to_dict() for b in self.blobs]}

    @classmethod
    def from_dict(cls, d):
        objs = [desc.DescObject(o['kind'], o['role'], o['offset'], o['size'], desc._class(o['kind']).from_dict(o['value']), o['how']) for o in d['objects']]
        return cls(userblock.Submit.from_dict(d['submit']), stream.PassStream.from_dict(d['stream']), objs,
                   [PassBlob.from_dict(b) for b in d['blobs']], d.get('name', ''), d.get('index', 0))


def _okey(o):
    return (o.kind, o.role, o.offset, o.size, o.how, o.value)


def decode_pass(scene, record=None, canonical=False):
    """the Pass of one capture record (default: the first); raises what the module decoders raise on a pass they do not model.
    canonical=True renames the roles (L0.., D0.. -> STREAM, STATE, ATTACH ...; layout.py), keeps the mapping in Pass.rolemap; the default keeps the capture's own role names"""
    rec = scene.records[0] if record is None else record
    sub = userblock.decode_submit(scene, rec)
    ps = stream.decode_stream(scene, rec)
    dd = desc.decode_descriptors(scene, rec, sub)
    blobs = [PassBlob(b.role, b.offset, desc.blob_bytes(scene, b), b.sites, b.how) for b in dd.blobs]
    p = Pass(sub, ps, dd.objects, blobs, scene.name, rec.index)
    if canonical:
        try:
            from . import layout
        except ImportError:
            import layout
        rm = layout.canon_roles(scene, p)
        p = layout.canonicalize(p, rm)
        p.rolemap = rm
        resolve_gaps(p, scene, rm)
        resolve_private(p, scene)
    return p


def resolve_private(p, scene, priv=None):
    """addresses (in typed address fields) that fall in a private multisample surface (data + the tag plane in the gap after it) become a symbol of the role RT_MS<k> (layout.private_surfaces);
    canonical decode only, changes p in place.  The builder emits the same symbols"""
    try:
        from . import layout
    except ImportError:
        import layout
    priv = layout.private_surfaces(scene) if priv is None else priv
    if not priv:
        return

    def int_fn(v):
        for role, va, size in priv:
            if va <= v < va + size + GAP_PAGE:
                return Sym(role, v - va)
        return v
    layout.map_struct(p.submit.header, lambda s_: s_, int_fn)
    layout.map_struct(p.submit.user, lambda s_: s_, int_fn)
    layout.map_struct(p.submit.trailer_header, lambda s_: s_, int_fn)
    for e in p.submit.entries:
        layout.map_struct(e, lambda s_: s_, int_fn)
    for b in p.stream.blocks:
        for x in b.parts:
            layout.map_struct(x, lambda s_: s_, int_fn)
        if b.record is not None:
            layout.map_struct(b.record, lambda s_: s_, int_fn)
    for o in p.objects:
        layout.map_struct(o.value, lambda s_: s_, int_fn)


GAP_PAGE = 0x8000


def resolve_gaps(p, scene, rolemap=None):
    """blob sites whose target is no allocation but lies within one gap page (32 KiB) after a pool (an ESL pointer without memory, e.g. the vertex-shader ESL of an instanced draw) become a
    symbol relative to that pool (offset beyond its end): the same form the builder emits, so built and captured passes compare.  Canonical decode only; changes p in place"""
    rolemap = rolemap or {}
    allocs = sorted(scene.allocs, key=lambda a: a.gpu)
    for b in p.blobs:
        out = []
        for s in b.sites:
            if s.sym is None and s.va is not None and s.va:
                below = [a for a in allocs if a.gpu + a.size <= s.va < a.gpu + a.size + GAP_PAGE and not any(c.gpu <= s.va < c.gpu + c.size for c in allocs)]
                if below:
                    a = max(below, key=lambda a: a.gpu)
                    s = type(s)(s.offset, s.form, None, Sym(rolemap.get(a.role, a.role), s.va - a.gpu))
            out.append(s)
        b.sites = out


# ---------------------------------------------------------------- encode
class Image(object):
    """allocs: {role: {offset: bytes}} (one entry per encoded object; pieces may overlap where objects overlap, with equal bytes), command: the
    submit command bytes ({0x10000, S} word pair, header, user block, trailer), sites: [PassSite] of every address field that held a symbol"""
    def __init__(self, allocs, command, sites):
        self.allocs, self.command, self.sites = allocs, command, sites

    def read(self, role, offset, n):
        """n bytes at offset of an allocation, assembled from the pieces; KeyError when a byte is not covered"""
        out = bytearray(n)
        have = bytearray(n)
        for off, data in self.allocs.get(role, {}).items():
            lo, hi = max(off, offset), min(off + len(data), offset + n)
            if lo < hi:
                out[lo - offset:hi - offset] = data[lo - off:hi - off]
                have[lo - offset:hi - offset] = b'\1' * (hi - lo)
        if not all(have):
            raise KeyError('%s+0x%x: %d of %d bytes not covered' % (role, offset, n - sum(have), n))
        return bytes(out)

    def pieces(self):
        """[(role, offset, bytes)] sorted"""
        return sorted((r, o, d) for r, m in self.allocs.items() for o, d in m.items())


def _loc(addr, what):
    if not isinstance(addr, Sym):
        raise PassError('%s is the plain address 0x%x, not a symbol: cannot place it in an allocation' % (what, addr))
    return addr.role, addr.offset


def encode_pass(p, addr_map):
    allocs = {}
    sites = []

    def put(role, off, data, what):
        m = allocs.setdefault(role, {})
        if off in m and m[off] != data:
            raise PassError('%s: two different encodings at %s+0x%x' % (what, role, off))
        m[off] = data

    enc = userblock.encode_submit(p.submit, addr_map)
    sites += [PassSite('command', s.offset, s.field, s.form, s.sym, s.va, s.parts) for s in enc.sites]
    senc = stream.encode_stream(p.stream, addr_map)
    srole, soff = _loc(p.stream.stream, 'the stream')
    put(srole, soff, senc.stream, 'stream')
    rec_loc = {}
    for b in p.stream.pairs():
        role, off = _loc(b.header.record, 'a PPP record')
        va = addr_map[role] + off
        rec_loc[va] = (role, off)
        put(role, off, senc.records[va], 'PPP record')
    for r in senc.relocs:
        role, off = (srole, soff) if r.container == ('stream',) else rec_loc[r.container[1]]
        sites.append(PassSite(role, off + r.offset, r.field, r.form, r.sym, r.va, r.parts))
    for o in p.objects:
        data, rel = o.value.pack_ex(addr_map)
        put(o.role, o.offset, data, o.kind)
        sites += [PassSite(o.role, o.offset + r.offset, r.field, r.form, r.sym, r.va, r.parts) for r in rel]
    for b in p.blobs:
        put(b.role, b.offset, desc.encode_blob(b.data, b, addr_map), 'blob')
        for s in b.sites:
            va = addr_map[s.sym.role] + s.sym.offset if s.sym is not None else s.va
            sites.append(PassSite(b.role, b.offset + s.offset, 'site', s.form, s.sym, va, None))
    img = Image(allocs, enc.data, sites)
    for role, m in allocs.items():                      # overlapping pieces (a Sampler inside an attachment set) must agree
        items = sorted(m.items())
        for i, (o1, d1) in enumerate(items):
            for o2, d2 in items[i + 1:]:
                if o2 >= o1 + len(d1):
                    break
                n = min(o1 + len(d1), o2 + len(d2)) - o2
                if d1[o2 - o1:o2 - o1 + n] != d2[:n]:
                    raise PassError('%s: objects at +0x%x and +0x%x overlap with different bytes' % (role, o1, o2))
    return img


# ---------------------------------------------------------------- diff
def _fval(f, v):
    """comparison key of one field value: floats bitwise (NaN payloads, -0.0), enums by value, symbols as (role, offset)"""
    k = f['kind']
    if k == 'float':
        try:
            return ('f32', _fbits(v))
        except ValueError:
            return ('f64', repr(v))
    if k == 'enum' and isinstance(v, str):
        return ('enum', P.ENUMS.get(f['enum'], {}).get(v, D.ENUMS.get(f['enum'], {}).get(v, v)))
    return v


def fmt_value(v):
    if isinstance(v, Sym):
        return str(v)
    if isinstance(v, bool):
        return 'T' if v else 'F'
    if isinstance(v, int):
        return '0x%x' % v if v > 9 else str(v)
    if isinstance(v, float):
        return '%g' % v
    if isinstance(v, bytes):
        return v.hex()
    if v is None:
        return '-'
    return str(v)


def _diff_struct(path, a, b, out, prefix=''):
    if type(a) is not type(b):
        out.append(Diff(path, prefix + '<struct>' if prefix else '<struct>', type(a).__name__, type(b).__name__))
        return
    for f in type(a).fields():
        x, y = getattr(a, f['name']), getattr(b, f['name'])
        n = f['count']
        for i in range(n or 1):
            xi, yi = (x[i], y[i]) if n else (x, y)
            name = '%s%s%s' % (prefix, f['name'], '[%d]' % i if n else '')
            if f['kind'] == 'struct':
                _diff_struct(path, xi, yi, out, name + '.')
            elif _fval(f, xi) != _fval(f, yi):
                out.append(Diff(path, name, fmt_value(xi), fmt_value(yi)))


def _diff_block(path, a, b, out):
    if a.kind != b.kind:
        out.append(Diff(path, 'kind', a.kind, b.kind))
        return
    if len(a.parts) != len(b.parts) or [type(p) for p in a.parts] != [type(p) for p in b.parts]:
        out.append(Diff(path, 'parts', ','.join(type(p).__name__ for p in a.parts), ','.join(type(p).__name__ for p in b.parts)))
        return
    for p, q in zip(a.parts, b.parts):
        _diff_struct('%s.%s' % (path, 'pair' if a.kind == 'ppp' else type(p).__name__), p, q, out)
    if (a.record is None) != (b.record is None) or (a.record is not None and type(a.record) is not type(b.record)):
        out.append(Diff(path + '.record', '<struct>', type(a.record).__name__, type(b.record).__name__))
    elif a.record is not None:
        _diff_struct('%s.record(%s)' % (path, type(a.record).__name__), a.record, b.record, out)


def _by_how(objs):
    d = collections.OrderedDict()
    for o in objs:
        k = ('%s %s' % (o.kind, o.how)) if o.how.startswith('array entry') else o.how
        d[k] = o
    return d


def _loc_str(o):
    return '%s+0x%x' % (o.role, o.offset)


class _CanonMap(dict):
    """address map that gives every role its own 64 KiB-aligned slot (below the 2^44 sh4 limit, USC at 2^40, VA0 at 0): blob bytes compared in it do not depend on where a pass put its pools"""
    def __missing__(self, role):
        import zlib
        v = 0 if role == 'VA0' else (1 << 40) if role == 'USC_HEAP' else 0x40000000000 + (zlib.crc32(role.encode()) % 1024) * 0x10000000
        self[role] = v
        return v


def normalized_blob_sha(b):
    """sha256 of the blob bytes re-encoded in the canonical address map (the sites carry the symbols, so the bytes are placement independent)"""
    return hashlib.sha256(desc.encode_blob(b.data, b, _CanonMap())).hexdigest()


def diff_pass(a, b, ignore=None, normalize_blobs=False):
    """[Diff(path, field, a, b)] in a stable order; empty when the passes are equal (name and record index are not compared).
    normalize_blobs: compare blob bytes after re-encoding their sites in one canonical address map (built and captured passes sit at different addresses)
    ignore: field names left out wherever they occur (the last component of the field path); None = DEFAULT_IGNORE ('pass_id', which differs in every capture),
    () = compare everything"""
    ignore = DEFAULT_IGNORE if ignore is None else tuple(ignore)
    out = _diff_pass(a, b, normalize_blobs)
    if ignore:
        out = [d for d in out if d.field.split('.')[-1].split('[')[0] not in ignore]
    return out


def _diff_pass(a, b, normalize_blobs=False):
    out = []
    for nm, x, y in [('header', a.submit.header, b.submit.header), ('user', a.submit.user, b.submit.user),
                     ('trailer_header', a.submit.trailer_header, b.submit.trailer_header)]:
        _diff_struct('submit.' + nm, x, y, out)
    ea, eb = a.submit.entries, b.submit.entries
    if len(ea) != len(eb):
        out.append(Diff('submit', 'trailer entries', str(len(ea)), str(len(eb))))
    for i in range(min(len(ea), len(eb))):
        _diff_struct('submit.entry[%d]' % i, ea[i], eb[i], out)
    if a.stream.stream != b.stream.stream:
        out.append(Diff('stream', '@', fmt_value(a.stream.stream), fmt_value(b.stream.stream)))
    ba, bb = a.stream.blocks, b.stream.blocks
    if len(ba) != len(bb):
        out.append(Diff('stream', 'blocks', str(len(ba)), str(len(bb))))
    for i in range(min(len(ba), len(bb))):
        _diff_block('stream[%d]' % i, ba[i], bb[i], out)
    oa, ob = _by_how(a.objects), _by_how(b.objects)
    for k in oa:
        path = 'obj.%s.%s' % (oa[k].kind, k.replace(' ', '_'))
        if k not in ob:
            out.append(Diff(path, '<object>', _loc_str(oa[k]), '-'))
            continue
        x, y = oa[k], ob[k]
        if x.kind != y.kind:
            out.append(Diff('obj.' + k.replace(' ', '_'), '<kind>', x.kind, y.kind))
            continue
        if (x.role, x.offset) != (y.role, y.offset):
            out.append(Diff(path, '@', _loc_str(x), _loc_str(y)))
        _diff_struct(path, x.value, y.value, out)
    for k in ob:
        if k not in oa:
            out.append(Diff('obj.%s.%s' % (ob[k].kind, k.replace(' ', '_')), '<object>', '-', _loc_str(ob[k])))
    la = collections.OrderedDict((x.how, x) for x in a.blobs)
    lb = collections.OrderedDict((x.how, x) for x in b.blobs)
    for k, x in la.items():
        path = 'blob.' + k.replace(' ', '_')
        y = lb.get(k)
        if y is None:
            out.append(Diff(path, '<blob>', '%s+0x%x' % (x.role, x.offset), '-'))
            continue
        if (x.role, x.offset) != (y.role, y.offset):
            out.append(Diff(path, '@', '%s+0x%x' % (x.role, x.offset), '%s+0x%x' % (y.role, y.offset)))
        if x.length != y.length:
            out.append(Diff(path, 'length', '0x%x' % x.length, '0x%x' % y.length))
        sx, sy_ = (normalized_blob_sha(x), normalized_blob_sha(y)) if normalize_blobs else (x.sha256, y.sha256)
        if sx != sy_:
            out.append(Diff(path, 'sha256', sx[:12], sy_[:12]))
        sa = [(s.offset, s.form, s.sym if s.sym is not None else s.va) for s in x.sites]
        sb = [(s.offset, s.form, s.sym if s.sym is not None else s.va) for s in y.sites]
        if sa != sb:
            out.append(Diff(path, 'sites', str(len(sa)), str(len(sb))))
    for k, y in lb.items():
        if k not in la:
            out.append(Diff('blob.' + k.replace(' ', '_'), '<blob>', '-', '%s+0x%x' % (y.role, y.offset)))
    return out


def format_diff(diffs):
    """one line per differing field: path, field, value A -> value B"""
    if not diffs:
        return []
    w1 = max(len(d.path) for d in diffs)
    w2 = max(len(d.field) for d in diffs)
    return ['%-*s  %-*s  %s -> %s' % (w1, d.path, w2, d.field, d.a, d.b) for d in diffs]


# ---------------------------------------------------------------- CLI
def resolve_scene(arg):
    """a scene directory, or a bare scene name looked up in the selected corpora, then in the others (3, 2, 1)"""
    if os.path.isdir(arg):
        return arg
    ids = scenecache.selection()
    for cid in ids + [c for c in ('3', '2', '1') if c not in ids]:
        d = os.path.join(scenecache.ROOTS[cid], arg)
        if os.path.isdir(d):
            return d
    raise PassError('no scene directory or scene name %r' % arg)


def _load_pass(arg, index):
    s = scenecache.load(resolve_scene(arg))
    if not s.records:
        raise PassError('%s: the capture has no render record' % arg)
    if not 0 <= index < len(s.records):
        raise PassError('%s: no pass %d (it has %d)' % (arg, index, len(s.records)))
    return decode_pass(s, s.records[index])


def diff_main(argv=None):
    import argparse
    ap = argparse.ArgumentParser(prog='diff', description='field-level diff of two decoded passes; exit status 1 when they differ')
    ap.add_argument('scene_a', help='scene directory or scene name')
    ap.add_argument('scene_b')
    ap.add_argument('--pass', dest='index', type=int, default=0, help='record index in each capture (default 0)')
    ap.add_argument('--ignore', action='append', default=[], metavar='FIELD', help='leave out a field wherever it occurs, in addition to the default list (%s); repeatable' % ', '.join(DEFAULT_IGNORE))
    ap.add_argument('--no-default-ignore', action='store_true', help='compare the fields of the default ignore list too')
    a = ap.parse_args(sys.argv[1:] if argv is None else argv)
    try:
        pa, pb = _load_pass(a.scene_a, a.index), _load_pass(a.scene_b, a.index)
    except PassError as e:
        print('diff: %s' % e, file=sys.stderr)
        return 2
    try:
        lines = format_diff(diff_pass(pa, pb, a.ignore if a.no_default_ignore else tuple(DEFAULT_IGNORE) + tuple(a.ignore)))
    finally:
        scenecache.close_all()
    if lines:
        print('\n'.join(lines))
    return 1 if lines else 0


if __name__ == '__main__':
    sys.exit(diff_main())
