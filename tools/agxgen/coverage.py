#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen coverage: byte-level classification of every non-zero byte a pass touches.

    classify_pass(scene, record) -> PassCoverage        rows per role + every classified byte range
    python3 coverage.py <scene dir> [...]               per-scene table (role, non-zero bytes, field, opaque, unknown, walked, data) and the struct names
    python3 coverage.py --corpus [--out DIR]            corpus summary: DIR/coverage.tsv and DIR/unknown-ranges.tsv (corpora: AGXGEN_CORPORA / AGXGEN_ALL_CORPORA, default 3; see scenecache.py)

Classes of a non-zero byte:
  field     inside a status P or H field of a generated struct (userblock.py: header, user block, trailer; desc.py: descriptor / array objects; agx3_cmd.xml structs)
  opaque    inside a named ESL blob (desc.find_blobs): D2 / D3 programs, phase 1 does not model their instruction bits
  walked    VDM control stream and PPP records delimited by walk.py; reported as `field` when stream.py (decode_stream) decodes the pass
  data      inside an allocation that is data only: render targets, vertex / texture buffers, the VA-0 table (pre-pass contents, not command words)
  unknown   everything else: bytes of declared-but-unknown fields (status U: unk_*, and a non-zero zero_* field), and non-zero bytes nobody claims
            (stale bytes of reused pools, driver constant pages, unmodelled sub-objects). `declared_u` counts the unknown bytes that sit in a declared U field.
Closure of reached allocations = tools/agxgen/inventory.py (user-block words, PPP pairs, trailer) plus, transitively through pool allocations only, the
ESL pairs, q64 words and shader-launch words (0x4000002e vdm6) found in non-zero pages of the reached pool allocations (that adds D0 / D1 / D2 / D5).
Roles are the capture's pool roles, renamed to the object's usual name where the pass proves it (D0 pool with the sample floats, D1 with the self pointers,
D2 launch programs, D3 end-of-tile programs, D4 / D5 / D10 by their user-block pointers) because macOS pool order shifts when a pass follows compute work.
"""
import collections
import os
import re
import struct
import sys

try:
    from . import capture, walk, userblock, desc, container, scenecache
    from .gen import agx3_user_pack as G
    from .gen import agx3_pack as P
except ImportError:                        # run as a script from tools/agxgen
    import capture, walk, userblock, desc, container, scenecache
    from gen import agx3_user_pack as G
    from gen import agx3_pack as P
try:
    try:
        from . import stream as stream_mod
    except ImportError:
        import stream as stream_mod
except Exception:                          # stream.py may be absent or mid-edit (owned by another stream)
    stream_mod = None

OUT = 'inventory'
FIELD, OPAQUE, WALKED, DECL_U, DATA = 1, 2, 3, 4, 5      # claim codes, lower wins when claims overlap
CLASSES = ('field', 'opaque', 'unknown', 'walked', 'data')
Range = collections.namedtuple('Range', 'role start end cls label declared_u')
Row = collections.namedtuple('Row', 'role nonzero field opaque unknown walked data declared_u structs')


class PassCoverage(object):
    def __init__(self, scene, rows, ranges):
        self.scene, self.rows, self.ranges = scene, rows, ranges

    def total(self):
        t = collections.Counter()
        for r in self.rows:
            for k in ('nonzero', 'field', 'opaque', 'unknown', 'walked', 'data', 'declared_u'):
                t[k] += getattr(r, k)
        return t

    def unknown_ranges(self):
        return [r for r in self.ranges if r.cls == 'unknown']


# ---------------------------------------------------------------- field walker: struct instance -> byte claims
def _field_claims(obj, base, out, label):
    """append (byte start, byte end, FIELD or DECL_U, struct name) for every field of obj placed at byte offset base"""
    cls = type(obj)
    for f in cls.fields():
        val = getattr(obj, f['name'])
        n = f['count'] or 1
        for i in range(n):
            delta = i * (f['stride'] or 0)
            if f['kind'] == 'struct':
                sub = val[i] if f['count'] is not None else val
                _field_claims(sub, base + (f['start'] + delta) // 8, out, label)
                continue
            known = f['status'] in ('P', 'H') and not f['name'].startswith('zero_')
            for ps, pz in (f['parts'] or [(f['start'], f['size'])]):
                s = base + (ps + delta) // 8
                e = base + (ps + delta + pz + 7) // 8
                out.append((s, e, FIELD if known else DECL_U, cls.NAME))


def _runs(data):
    return [(m.start(), m.end()) for m in re.finditer(rb'[^\x00]+', data)]


class _Alloc(object):
    """claims of one allocation: per-byte priority code (0 = unclaimed) and a label per claimed interval"""

    def __init__(self, a, data):
        self.a, self.data = a, data
        self.code = bytearray(len(data))
        self.labels = []

    def claim(self, s, e, code, label, force=False):
        s, e = max(0, s), min(len(self.data), e)
        if s >= e:
            return
        c = self.code
        for i in range(s, e):
            if c[i] == 0 or code < c[i] or force:
                c[i] = code
        self.labels.append((s, e, code, label))


def _label_at(al, i):
    """label of the last claim that covers byte i with the class that won"""
    for s, e, code, label in reversed(al.labels):
        if s <= i < e and al.code[i] == code:
            return label
    return ''


# ---------------------------------------------------------------- closure of reached allocations
def _pool_targets(scene, a, data):
    """allocations that the non-zero pages of pool allocation a point at (ESL pairs, q64 words in the data heap, vdm6 launch words)"""
    out = set()
    for ps in range(0, len(data), 0x1000):
        page = data[ps:ps + 0x1000]
        if not any(page):
            continue
        ext = data[ps:ps + 0x1010]
        for o, va in container.esl_pairs(ext):
            if o < 0x1000:
                t = scene.alloc_at(va) if va >= 0x10000 else None
                if t is not None:
                    out.add(t.role)
        for o in range(0, len(page) - 7, 8):
            v = struct.unpack_from('<Q', page, o)[0]
            if (1 << 40) <= v < (1 << 41):
                t = scene.alloc_at(v)
                if t is not None:
                    out.add(t.role)
        for o in range(0, len(page) - 15, 4):
            if struct.unpack_from('<I', page, o)[0] == 0x4000002e:
                v = container.vdm6_get(ext, o + 8)
                t = scene.alloc_at(v)
                if t is not None:
                    out.add(t.role)
    return out


def reached_roles(scene, record, w):
    """roles of the allocations reached by the pass (see the module text)"""
    out = {}

    def add(va):
        if va < 0x10000 or va >= (1 << 41):
            return
        t = scene.alloc_at(va)
        if t is not None:
            out[t.role] = t
    u = record.user
    for o in range(0, len(u) - 7, 8):
        add(struct.unpack_from('<Q', u, o)[0])
    if w is not None:
        for blk, r in w.pairs:
            add(r.va)
    for va, sid, bpp, fmt in record.rts:
        add(va)
    todo = [t for t in out.values() if t.is_pool]
    seen = set()
    while todo:
        a = todo.pop()
        if a.role in seen:
            continue
        seen.add(a.role)
        data = scene.read(a.gpu, a.size) or b''
        for role in _pool_targets(scene, a, data):
            t = scene._byrole[role]
            if t.is_pool and role not in out:
                out[role] = t
                todo.append(t)
    return out


def logical_roles(scene, record, sub, objs, blobs, w):
    """{captured role: usual name} for the allocations the pass identifies (the others keep their captured role)"""
    m = {}
    u = sub.user

    def put(role, name):
        if role not in m and name not in m.values():
            m[role] = name
    put(scene.sym(struct.unpack_from('<Q', record.user, 0)[0])[0], 'L0') if scene.sym(struct.unpack_from('<Q', record.user, 0)[0]) else None
    for o in objs:
        if o.kind.startswith('D0'):
            put(o.role, 'D0')
        elif o.kind.startswith(('AttachSet', 'StoreSet')):
            put(o.role, 'D1')
        elif o.kind == 'D5BindTable':
            put(o.role, 'D5')
    for nm, name in (('scissor_array_va', 'D4'), ('depth_bias_array_va', 'D10'), ('d5_fragment_data_va', 'D5'), ('eot_a_va', 'D3')):
        x = getattr(u, nm)
        if not isinstance(x, int):
            put(x.role, name)
    for b in blobs:
        if b.role not in m:
            pass
    if w is not None:
        for blk in w.blocks:
            if blk.header == 0x4000002e and len(blk.words) > 3:
                y = scene.sym((1 << 40) + ((blk.words[3] & 0x0fffffff) << 6))
                if y:
                    put(y[0], 'D2')
    return m


# ---------------------------------------------------------------- classification of one pass
def classify_pass(scene, record, use_stream=True):
    sub = userblock.decode_submit(scene, record)
    try:
        w = walk.walk_record(scene, record)
    except walk.UnknownBlock as e:
        w = e.walk
    dd = desc.decode_descriptors(scene, record, sub)
    reached = reached_roles(scene, record, w)
    for o in dd.objects:                       # pools holding a decoded object are reached (D0 through its biased base address is not a direct pointer target)
        reached.setdefault(o.role, scene._byrole[o.role])
    for b in dd.blobs:
        reached.setdefault(b.role, scene._byrole[b.role])
    names = logical_roles(scene, record, sub, dd.objects, dd.blobs, w)
    rows, ranges = [], []

    # command header / user block / trailer: every bit is a declared field
    head, user, trailer = userblock.split_command(record)
    for role, raw, parts in (('hdr', head, [(sub.header, 0)]), ('user', user, [(sub.user, 0)]),
                             ('trailer', trailer, [(sub.trailer_header, 0)] + [(e, 16 + 24 * i) for i, e in enumerate(sub.entries)])):
        al = _Alloc(None, raw)
        for obj, base in parts:
            cl = []
            _field_claims(obj, base, cl, type(obj).NAME)
            for s, e, code, nm in cl:
                al.claim(s, e, code, nm)
        rows.append(_row(role, al, ranges))

    # stream + PPP records
    stream_ok = False
    if use_stream and stream_mod is not None and w is not None and w.terminated:
        try:
            stream_mod.decode_stream(scene, record)
            stream_ok = True
        except Exception:
            stream_ok = False
    spans = collections.defaultdict(list)
    if w is not None:
        spans[scene.sym(w.stream_va)[0] if scene.sym(w.stream_va) else None].append((w.stream_va, w.length_words * 4, 'stream'))
        for blk, r in w.pairs:
            if r.readable and r.sym:
                spans[r.sym[0]].append((r.va, r.size * 4, 'ppp record'))

    allocs = {}
    for role, a in sorted(reached.items()):
        data = scene.read(a.gpu, a.size) or b''
        al = _Alloc(a, data)
        allocs[role] = al
        if not a.is_pool:
            al.claim(0, len(data), DATA, 'data')
            continue
        for va, n, lab in spans.get(role, []):
            al.claim(va - a.gpu, va - a.gpu + n, FIELD if stream_ok else WALKED, lab if stream_ok else 'walked ' + lab)
    for o in dd.objects:
        al = allocs.get(o.role)
        if al is None:
            continue
        cl = []
        _field_claims(o.value, o.offset, cl, o.kind)
        for s, e, code, nm in cl:
            al.claim(s, e, code, nm, force=o.kind == 'Sampler')     # a Sampler also lies in sampler_N hex fields of its set: its own U bits win
    for b in dd.blobs:
        al = allocs.get(b.role)
        if al is not None:
            al.claim(b.offset, b.offset + b.length, OPAQUE, 'ESL blob')
    for role, al in sorted(allocs.items()):
        rows.append(_row(names.get(role, role) if al.a.is_pool else role, al, ranges, captured=role))
    return PassCoverage(scene, rows, ranges)


def _row(role, al, ranges, captured=None):
    c = collections.Counter()
    structs = collections.Counter()
    for s, e in _runs(al.data):
        i = s
        while i < e:
            code = al.code[i]
            j = i
            while j < e and al.code[j] == code:
                j += 1
            n = j - i
            cls = {0: 'unknown', FIELD: 'field', OPAQUE: 'opaque', WALKED: 'walked', DECL_U: 'unknown', DATA: 'data'}[code]
            c['nonzero'] += n
            c[cls] += n
            if code == DECL_U:
                c['declared_u'] += n
            label = _label_at(al, i) if code else ''
            if code == FIELD and label:
                structs[label] += n
            ranges.append(Range(role, i, j, cls, label, code == DECL_U))
            i = j
    return Row(role, c['nonzero'], c['field'], c['opaque'], c['unknown'], c['walked'], c['data'], c['declared_u'],
               ','.join('%s:%d' % kv for kv in sorted(structs.items())))


# ---------------------------------------------------------------- reports
def scene_table(cov):
    out = ['%-10s %8s %8s %8s %8s %8s %8s  %s' % ('role', 'nonzero', 'field', 'opaque', 'unknown', 'walked', 'data', 'structs (field bytes)')]
    for r in cov.rows:
        out.append('%-10s %8d %8d %8d %8d %8d %8d  %s' % (r.role, r.nonzero, r.field, r.opaque, r.unknown, r.walked, r.data, r.structs))
    t = cov.total()
    out.append('%-10s %8d %8d %8d %8d %8d %8d' % ('total', t['nonzero'], t['field'], t['opaque'], t['unknown'], t['walked'], t['data']))
    return out


def corpus_report(out_dir, log=None):
    rows = []
    unk = collections.defaultdict(lambda: collections.defaultdict(list))     # role -> offset -> scene indexes
    examples = {}
    names = []
    multi = len(scenecache.corpora()) > 1                  # scene names repeat across corpora (re-captures): prefix them with the corpus id
    for cid, s in scenecache.iter_scenes():
        for rec in s.records:
            try:
                cov = classify_pass(s, rec)
            except Exception as e:
                if log:
                    log('%s: %r' % (s.name, e))
                continue
            si = len(names)
            key = ('c%s:%s' % (cid, s.name)) if multi else s.name
            names.append(key)
            for r in cov.rows:
                rows.append((key, r))
            for rg in cov.unknown_ranges():
                al_off = rg.start
                for o in range(rg.start, rg.end):
                    unk[rg.role][o].append(si)
                examples[(rg.role, si, rg.start)] = rg
            if si == 0 or log is None:
                pass
    os.makedirs(out_dir, exist_ok=True)
    with open(os.path.join(out_dir, 'coverage.tsv'), 'w') as f:
        f.write('scene\trole\tnonzero_bytes\tfield\topaque\tunknown\twalked\tdata\tdeclared_u\n')
        for sn, r in rows:
            f.write('%s\t%s\t%d\t%d\t%d\t%d\t%d\t%d\t%d\n' % (sn, r.role, r.nonzero, r.field, r.opaque, r.unknown, r.walked, r.data, r.declared_u))
    ranges_out = _global_ranges(unk, names)
    with open(os.path.join(out_dir, 'unknown-ranges.tsv'), 'w') as f:
        f.write('role\toffset_range\tscenes\texample_scenes\texample_bytes\n')
        for role, s, e, nsc, ex, hexb in ranges_out:
            f.write('%s\t0x%x-0x%x\t%d\t%s\t%s\n' % (role, s, e, nsc, ','.join(ex), hexb))
    return rows, ranges_out


def _global_ranges(unk, names, gap=16):
    """merge the unknown byte offsets of all scenes into runs (offsets at most `gap` bytes apart join: 16 in pools, 3 in the command words) and count the scenes in each run"""
    out = []
    byrole_bytes = {}
    for role, offs in unk.items():
        keys = sorted(offs)
        runs = []
        for o in keys:
            if runs and o - runs[-1][1] <= (3 if role in ('hdr', 'user', 'trailer') else gap):
                runs[-1][1] = o + 1
            else:
                runs.append([o, o + 1])
        for s, e in runs:
            sc = collections.OrderedDict()
            for o in keys:
                if s <= o < e:
                    for si in offs[o]:
                        sc[si] = 1
                elif o >= e:
                    break
            ex = [names[i] for i in list(sc)[:3]]
            out.append((role, s, e, len(sc), ex, list(sc)[0]))
    return out


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    out_dir = OUT
    if '--out' in argv:
        i = argv.index('--out')
        out_dir = argv[i + 1]
        del argv[i:i + 2]
    if '--corpus' in argv:
        rows, rng = corpus_report_with_bytes(out_dir)
        t = collections.Counter()
        for sn, r in rows:
            for k in ('nonzero', 'field', 'opaque', 'unknown', 'walked', 'data', 'declared_u'):
                t[k] += getattr(r, k)
        print('scenes %d  non-zero bytes %d: field %d, opaque %d, unknown %d (declared U %d), walked %d, data %d' % (
            len({sn for sn, r in rows}), t['nonzero'], t['field'], t['opaque'], t['unknown'], t['declared_u'], t['walked'], t['data']))
        print('wrote %s/coverage.tsv, %s/unknown-ranges.tsv (%d unknown ranges)' % (out_dir, out_dir, len(rng)))
        return 0
    if not argv:
        print(__doc__)
        return 2
    for d in argv:
        s = capture.Scene(d)
        try:
            for r in s.records:
                print('== %s pass %d' % (s.name, r.index))
                print('\n'.join(scene_table(classify_pass(s, r))))
        finally:
            s.close()
    return 0


def corpus_report_with_bytes(out_dir):
    """corpus_report plus example bytes of every unknown range (from the first scene that has it)"""
    rows, ranges = corpus_report(out_dir, log=lambda m: print('skipped', m, file=sys.stderr))
    multi = len(scenecache.corpora()) > 1
    scenes = {(('c%s:%s' % (cid, s.name)) if multi else s.name): s for cid, s in scenecache.iter_scenes()}
    # example bytes: re-read the range in its first example scene
    fixed = []
    for role, s, e, nsc, ex, first in ranges:
        hexb = ''
        sc = scenes.get(ex[0]) if ex else None
        if sc is not None:
            hexb = _bytes_of(sc, role, s, min(e, s + 24))
        fixed.append((role, s, e, nsc, ex, hexb))
    with open(os.path.join(out_dir, 'unknown-ranges.tsv'), 'w') as f:
        f.write('role\toffset_range\tscenes\texample_scenes\texample_bytes\n')
        for role, s, e, nsc, ex, hexb in sorted(fixed, key=lambda x: (-x[3], x[0], x[1])):
            f.write('%s\t0x%x-0x%x\t%d\t%s\t%s\n' % (role, s, e, nsc, ','.join(ex), hexb))
    return rows, fixed


_ROLE_CACHE = {}


def _bytes_of(scene, role, s, e):
    """hex of bytes [s, e) of the object a (possibly logical) role names in the scene"""
    key = scene.path
    if key not in _ROLE_CACHE:
        rec = scene.records[0]
        sub = userblock.decode_submit(scene, rec)
        try:
            w = walk.walk_record(scene, rec)
        except walk.UnknownBlock as ex:
            w = ex.walk
        dd = desc.decode_descriptors(scene, rec, sub)
        m = logical_roles(scene, rec, sub, dd.objects, dd.blobs, w)
        _ROLE_CACHE[key] = {v: k for k, v in m.items()}
    if role in ('hdr', 'user', 'trailer'):
        rec = scene.records[0]
        head, user, trailer = userblock.split_command(rec)
        raw = {'hdr': head, 'user': user, 'trailer': trailer}[role]
        return raw[s:e].hex()
    cap = _ROLE_CACHE[key].get(role, role)
    a = scene._byrole.get(cap)
    if a is None:
        return ''
    b = scene.read(a.gpu + s, e - s) or b''
    return b.hex()


if __name__ == '__main__':
    sys.exit(main())
