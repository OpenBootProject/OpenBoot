#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Shifted-address round trip (the blind spot of the first review, finding 23): encode a decoded pass with a DIFFERENT address map and decode the result again.

    shifted_map(scene)                      -> {role: new base VA}: every role moved by its own distinct offset (64 KiB steps keep every address form's alignment);
                                               the USC heap role (VA 2^40) and the VA-0 role stay where they are
    SynthScene(scene, image, amap)          a scene-like object whose memory is the capture with the encoded Image laid over it at the new map (decoders read it unchanged)
    roundtrip(scene, record, pass_)         -> (image, redecoded pass, amap): encode_pass with the shifted map, decode_pass of the synthetic scene
    expected_site_fields(pass_)             Counter of the dotted field path of every address-valued field that holds a symbol (blob sites: 'site'), the set a correct
                                            encode must report as relocation sites
    survivors(scene, image, amap)           capture VAs (8-byte words into a moved allocation) that are still in the encoded bytes

Used by tests/test_shifted.py.
"""
import bisect
import collections
import struct

try:
    from . import capture, decode, packrt, userblock, varying
except ImportError:
    import capture, decode, packrt, userblock, varying

STEP = 0x10000
HEAP = 1 << 40
BIG_DATA = 0x40000000       # data-heap roles move up by 1 GiB + k * 64 KiB, so a new range never lies inside an old one (a surviving capture VA can then not be mistaken for a new address)
BIG_LOW = 0x10000000        # low-heap roles move up by 256 MiB + k * 64 KiB (stay below 2^32)


def shifted_map(scene):
    """{role: new base}: roles sorted by VA move up by BIG + 1, 2, 3 ... times 64 KiB (distinct, growing, so the order is kept and ranges never overlap, and no new range
    meets an old one), except VA 0 and the USC heap (VA 2^40) which stay"""
    amap = {}
    k = 0
    for a in sorted(scene.allocs, key=lambda a: a.gpu):
        if a.gpu in (0, HEAP):
            amap[a.role] = a.gpu
            continue
        k += 1
        amap[a.role] = a.gpu + (BIG_DATA if a.gpu >= (1 << 32) else BIG_LOW) + STEP * k
    return amap


class SynthScene(object):
    """what the decoders need of a capture.Scene, over the memory of `orig` with the pieces of `image` at the addresses of `amap`"""
    def __init__(self, orig, image, amap):
        self.orig, self.image, self.amap = orig, image, amap
        self.name, self.path, self.corpus = orig.name, orig.path, orig.corpus
        self.allocs = [capture.Alloc(amap[a.role], a.size, a.call, a.cpu, a.is_pool, a.role) for a in orig.allocs]
        self._byrole = {a.role: a for a in self.allocs}
        self._old = {a.role: a for a in orig.allocs}
        self._order = sorted(self.allocs, key=lambda a: a.gpu)
        self._starts = [a.gpu for a in self._order]
        self._pieces = collections.defaultdict(list)
        for role, off, data in image.pieces():
            self._pieces[role].append((off, data))
        cmd = image.command
        S = struct.unpack_from('<I', cmd, 4)[0]
        usz = userblock.USER_SIZE
        trailer = cmd[userblock.HDR_SIZE + usz:S]
        self.records = [capture.Record(0, 'render', 0, S, cmd[8:userblock.HDR_SIZE], cmd[userblock.HDR_SIZE:userblock.HDR_SIZE + usz], trailer, capture._rts(trailer))]

    def alloc_at(self, va):
        i = bisect.bisect_right(self._starts, va) - 1
        if i >= 0:
            a = self._order[i]
            if va < a.gpu + a.size:
                return a

    def read(self, va, n):
        a = self.alloc_at(va)
        if a is None:
            return None
        off = va - a.gpu
        n = min(n, a.size - off)
        old = self._old[a.role]
        b = bytearray(self.orig.read(old.gpu + off, n) or b'')
        if len(b) < n:
            b.extend(bytes(n - len(b)))
        for po, data in self._pieces.get(a.role, ()):
            lo, hi = max(po, off), min(po + len(data), off + n)
            if lo < hi:
                b[lo - off:hi - off] = data[lo - po:hi - po]
        return bytes(b)

    def sym(self, va):
        a = self.alloc_at(va)
        return (a.role, va - a.gpu) if a else None

    def symbolize(self, va):
        return None if va == 0 else self.sym(va)

    def sym_str(self, va):
        y = self.sym(va)
        return '%s+%x' % y if y else None

    def close(self):
        pass


def roundtrip(scene, record, p, amap=None):
    amap = amap or shifted_map(scene)
    img = decode.encode_pass(p, amap)
    synth = SynthScene(scene, img, amap)
    p2 = decode.decode_pass(synth, synth.records[0])
    decode.resolve_gaps(p2, synth)
    return img, p2, amap


SITE_BYTES = {'q64': 8, 'esl': 16, 'sh4': 8, 'shdr': 10, 'jmp': 10}


def masked(p):
    """the Pass with the bytes of every blob address site zeroed: the blob bytes of a shifted pass differ at the sites by construction, so the comparison of a shifted
    decode with the original masks them (the sites themselves, as (offset, form, symbol), are still compared)"""
    blobs = []
    for b in p.blobs:
        data = bytearray(b.data)
        for s in b.sites:
            data[s.offset:s.offset + SITE_BYTES[s.form]] = bytes(SITE_BYTES[s.form])
        blobs.append(decode.PassBlob(b.role, b.offset, bytes(data), b.sites, b.how))
    blobs.sort(key=lambda b: (b.role, b.offset))                 # the decoder lists the blobs by pool name: the capture's names and the layout's names order two pools differently (M3e: ESL_VF / ESL_F)
    return decode.Pass(p.submit, p.stream, p.objects, blobs, p.name, p.index)


def _paths(obj, prefix, out):
    """dotted path (as packrt.Reloc.field) of every address field of obj that holds a Sym"""
    cls = type(obj)
    for f in cls.fields():
        v = getattr(obj, f['name'])
        for i in range(f['count'] or 1):
            x = v[i] if f['count'] else v
            label = '%s[%d]' % (f['name'], i) if f['count'] else f['name']
            if f['kind'] == 'struct':
                _paths(x, prefix + label + '.', out)
            elif f['kind'] == 'address' and isinstance(x, packrt.Sym):
                out[prefix + label] += 1


def expected_site_fields(p):
    """Counter of field paths of the address fields holding symbols in a decoded Pass; records referenced twice by identical pairs count once, as encode_stream does"""
    out = collections.Counter()
    for _ctx, o in [('h', p.submit.header), ('u', p.submit.user), ('t', p.submit.trailer_header)] + [('e', e) for e in p.submit.entries]:
        _paths(o, '', out)
    seen = set()
    for b in p.stream.blocks:
        for q in b.parts:
            _paths(q, '', out)
        if b.kind == 'ppp':
            key = (b.header.record.role, b.header.record.offset) if isinstance(b.header.record, packrt.Sym) else b.header.record
            if key not in seen:
                seen.add(key)
                _paths(b.record, '', out)
    for o in p.objects:
        _paths(o.value, '', out)
    for b in p.blobs:
        out['site'] += len(b.sites)
    return out


def survivors(scene, img, amap):
    """[(where, offset, value)]: 8-byte words (8-aligned) of the encoded bytes that point into the OLD range of a moved allocation >= 2^32 (not the USC heap)"""
    moved = [(a.gpu, a.gpu + a.size) for a in scene.allocs if amap[a.role] != a.gpu and a.gpu >= (1 << 32)]
    out = []

    def scan(where, data):
        for o in range(0, len(data) - 7, 8):
            v = struct.unpack_from('<Q', data, o)[0]
            if v >= (1 << 32) and any(lo <= v < hi for lo, hi in moved):
                out.append((where, o, v))
    scan('command', img.command)
    for role, off, data in img.pieces():
        scan('%s+0x%x' % (role, off), data)
    return out


# ---------------------------------------------------------------- built passes (M2)
class _ZeroMemory(object):
    """stands for the capture under a SynthScene of a BUILT pass: every byte of every allocation is zero until the encoded image is laid over it"""
    def __init__(self, built, amap):
        try:
            from . import layout as L
        except ImportError:
            import layout as L
        self.name, self.path, self.corpus = built.plan.desc.name, '', None
        pools = (L.STREAM, L.DRAWREC, L.STATE, L.CTXSW, L.DESC, L.ATTACH, L.ESL_V, L.ESL_VF, L.ESL_F, L.SCISSOR, L.BIND, L.DEPTHBIAS)
        self.allocs = [capture.Alloc(amap[r], built.layout.sizes[r], 0, 0, r in pools or r.startswith('SCRATCH'), r) for r in built.layout.roles()]

    def read(self, va, n):
        return bytes(n)


def built_roundtrip(built, amap=None):
    """encode a built pass (objects and regions) with a shifted address map and decode it again: (Image, redecoded Pass, shifted map).
    The roles are the layout vocabulary, so the decoded pass is comparable with built.pass_ (masked(): blob bytes differ at the sites by construction)"""
    try:
        from . import pack
    except ImportError:
        import pack
    base = built.addr_map()
    mem = _ZeroMemory(built, base)
    amap = amap or shifted_map(mem)
    pi = pack.pool_image(built, amap)
    allocs = {r: {0: bytes(b)} for r, b in pi.pools.items()}
    img = decode.Image(allocs, pi.command, pi.sites)
    synth = SynthScene(mem, img, amap)
    p2 = decode.decode_pass(synth, synth.records[0])
    decode.resolve_gaps(p2, synth)
    decode.resolve_private(p2, synth, [(r, amap[r], built.layout.sizes[r]) for r in built.layout.roles() if r.startswith('RT_MS')])
    return img, p2, amap
