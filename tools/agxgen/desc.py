#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen descriptor / array objects of a render pass and the opaque ESL blobs (agx3_desc.xml, generated into gen/agx3_desc_pack.py).

    decode_descriptors(scene, record, submit=None) -> Descriptors        (objects + blobs; addresses become Sym(role, offset))
    encode_object(obj, addr_map) -> bytes                                (the bytes of the object's extent)
    Descriptors.objects: DescObject(kind, role, offset, size, value, how)   kind = generated struct name or ScissorEntry / DepthBiasEntry / Sampler
    Descriptors.blobs:   Blob(role, offset, length, sha256, sites)          opaque ESL programs (D2 / D3 blocks), sites = relocation-form address sites
    python3 desc.py <scene dir> [...]                                       listing

Objects are found by pointer, not by pool name (macOS pool order shifts when a pass follows compute work):
  D4 scissor array / D10 depth-bias array  user.scissor_array_va / depth_bias_array_va; live entries = last non-zero entry or the entry an IPF record selects
  D5 fragment data                         user.d5_fragment_data_va; binding table at +0xb80 {texture-state array VA, sampler array VA}, blend constants
  D1 attachment descriptors                the pool allocation whose first words are {self+0x20, self+0x120} (two sets at +0 and +0x300, store set at +0x600)
  D0 descriptor pool                       the pool allocation whose floats at +0x40.. equal the user block's sample positions / 16
Regenerate the codec: python3 -m tools.agxgen genpack --all  (README.md)
"""
import collections
import hashlib
import os
import struct
import sys

try:
    from . import capture, walk, userblock, container
    from .gen import agx3_pack as P
except ImportError:                        # run as a script from tools/agxgen
    import capture, walk, userblock, container
    from gen import agx3_pack as P
try:
    from .gen import agx3_desc_pack as D
except ImportError:
    from gen import agx3_desc_pack as D

DescObject = collections.namedtuple('DescObject', 'kind role offset size value how')
Blob = collections.namedtuple('Blob', 'role offset length sha256 sites how')
Site = collections.namedtuple('Site', 'offset form va sym')
RawObj = collections.namedtuple('RawObj', 'kind role offset size data how')
Descriptors = collections.namedtuple('Descriptors', 'objects blobs')

TEX_TYPES = (0x20, 0x22, 0x23, 0x24, 0x25, 0x26)
SMAX = 64                  # entries read at most from an array pool


# ---------------------------------------------------------------- helpers
def _sym(scene, va):
    """(role, offset) of the value of an address-typed field or a found address site: capture.Scene.symbolize, the one policy"""
    return scene.symbolize(va)


def _read(scene, role, off, n):
    a = scene._byrole[role]
    return scene.read(a.gpu + off, n)


def _pool_allocs(scene):
    return [a for a in scene.allocs if a.is_pool]


def _u(b, o, fmt='<I'):
    return struct.unpack_from(fmt, b, o)[0]


def _ptr_alloc(scene, va):
    return scene.alloc_at(va) if va >= 0x10000 else None


def va_of(scene, x):
    if isinstance(x, int):
        return x
    return scene._byrole[x.role].gpu + x.offset


def _ipf_selections(scene, record, sub):
    """(scissor byte offsets, depth-bias byte offsets) selected by the IPF records (header 0x300) of the pass stream.  One definition, the one of PppIpf (agx3_cmd.xml, Q3 /
    hardware fact): word 2 = low 32 bits of (depth-bias array VA + offset) when depth_bias_valid (rec+0x4 bit 24), word 4 = the same for the scissor array when scissor_valid
    (rec+0xc bit 24); the offset is the distance from the array base the user block names"""
    sc, db = set(), set()
    u = sub.user
    try:
        w = walk.walk_record(scene, record)
    except walk.UnknownBlock as e:
        w = e.walk
    for blk, r in (w.pairs if w else []):
        if r.readable and len(r.words) >= 5 and r.words[0] == 0x300:
            for valid, word, base, dest in ((r.words[3] >> 24 & 1, r.words[4], u.scissor_array_va, sc), (r.words[1] >> 24 & 1, r.words[2], u.depth_bias_array_va, db)):
                if not valid or isinstance(base, int):
                    continue
                off = ((1 << 40) + word) - va_of(scene, base)
                if 0 <= off < (1 << 20):
                    dest.add(off)
    return sc, db


def _array(scene, base_va, stride, sel, kind, role_hint=None):
    """RawObj list of the live entries of an array that starts at base_va"""
    a = _ptr_alloc(scene, base_va)
    if a is None:
        return []
    b = scene.read(base_va, min(SMAX * stride, a.gpu + a.size - base_va)) or b''
    n = 0
    for i in range(len(b) // stride):
        if any(b[i * stride:(i + 1) * stride]):
            n = i + 1
    for o in sel:
        if o % stride == 0 and o // stride < SMAX and (o // stride + 1) * stride <= len(b):
            n = max(n, o // stride + 1)
    return [RawObj(kind, a.role, base_va - a.gpu + i * stride, stride, b[i * stride:(i + 1) * stride], 'array entry %d' % i) for i in range(n)]


def find_d1(scene):
    for a in _pool_allocs(scene):
        b = scene.read(a.gpu, 0x20)
        if b and len(b) == 0x20 and _u(b, 0, '<Q') == a.gpu + 0x20 and _u(b, 8, '<Q') == a.gpu + 0x120:
            return a


def find_d1_compact(scene):
    """the pool allocation of a pass that follows an earlier render pass (compact layout, M3d): its first words are {self+0x20, self+0x40}, the head of CompactSetA"""
    for a in _pool_allocs(scene):
        b = scene.read(a.gpu, 0x20)
        if b and len(b) == 0x20 and _u(b, 0, '<Q') == a.gpu + 0x20 and _u(b, 8, '<Q') == a.gpu + 0x40:
            return a


def _zero_fields_clean(kind, data):
    """True when every `zero_*` field of the typed decode of `data` is zero (the M1 invariant of the descriptor structs: tests/test_desc.py); bytes of an earlier pass that survive inside the extent of a
    later object break it, and such an extent is left untyped"""
    obj = _class(kind).unpack(data, lambda va: None)

    def walk(o):
        for f in type(o).fields():
            v = getattr(o, f['name'])
            vals = v if f['count'] is not None else [v]
            if f['kind'] == 'struct':
                if not all(walk(x) for x in vals):
                    return False
            elif f['name'].startswith('zero_') and not all(x == 0 for x in vals):
                return False
        return True
    return walk(obj)


def compact_objects(scene, a):
    """[RawObj] of the compact D1 layout (struct CompactSetA at +0, then, scanning forward in 0x20 steps from +0xa0: an AttachSet<n> where a plain head {+0x20, +0x120} stands, a StoreSet1 where a
    head {+0x20, 0xffffffff ...} stands, a CompactSetB where a head {+0x20, 0} stands).  Bytes outside these objects (the unwritten remainder of the earlier pass's pool) stay untyped"""
    b = scene.read(a.gpu, 0x800) or b''
    out = [RawObj('CompactSetA', a.role, 0, 0xa0, b[:0xa0], 'D1 compact set A at +0x0')]          # always typed: its head pointers are relocation sites and find_d1_compact needs them after a shift; the pad words are unk_* (stale bytes of the earlier pass in some scenes)
    pos = 0xa0
    while pos + 0x20 <= min(len(b), 0x700):
        q, r = _u(b, pos, '<Q'), _u(b, pos + 8, '<Q')
        if q == a.gpu + pos + 0x20 and r == a.gpu + pos + 0x120 and pos + 0x300 <= len(b):
            n = min(bin(_u(b, pos + 0x2f0) & 0xf).count('1'), 4)
            while n and not _is_texstate(b[pos + 0x20 + 0x20 * (n - 1):pos + 0x20 + 0x20 * n]):
                n -= 1
            if _zero_fields_clean('AttachSet%d' % n, b[pos:pos + 0x300]):
                out.append(RawObj('AttachSet%d' % n, a.role, pos, 0x300, b[pos:pos + 0x300], 'D1 set at +0x%x' % pos))
            pos += 0x300
        elif q == a.gpu + pos + 0x20 and b[pos + 8:pos + 0x20] == b'\xff' * 24 and pos + 0x40 <= len(b) and _is_texstate(b[pos + 0x20:pos + 0x40]):
            if _zero_fields_clean('StoreSet1', b[pos:pos + 0x40]):
                out.append(RawObj('StoreSet1', a.role, pos, 0x40, b[pos:pos + 0x40], 'D1 store set at +0x%x' % pos))
            pos += 0x40
        elif q == a.gpu + pos + 0x20 and r == 0 and pos + 0x60 <= len(b) and any(b[pos + 0x20:pos + 0x28]):
            if True:
                out.append(RawObj('CompactSetB', a.role, pos, 0x60, b[pos:pos + 0x60], 'D1 compact set B at +0x%x' % pos))
            pos += 0x60
        else:
            pos += 0x20
    return out


def find_d0(scene, sub):
    """(alloc, offset of the sample-position floats): +0x40, or +0x50 when the pool holds a visibility result pointer (occlusion passes)"""
    pos = [(p.x, p.y) for p in sub.user.sample_pos[:max(1, min(8, sub.user.sample_count))]]
    want = struct.pack('<%df' % (2 * len(pos)), *[v / 16.0 for p in pos for v in p])
    for po in (0x40, 0x50):
        for a in _pool_allocs(scene):
            b = scene.read(a.gpu + po, len(want))
            if b == want and any(b):
                return a, po
    return None, None


def _is_texstate(b):
    w = struct.unpack('<8I', b)
    return w[0] & 0x3f in TEX_TYPES and w[2] != 0 and w[3] != 0 and w[6] == 0 and w[7] == 0


def _is_sampler_slot(b):
    return any(b[:8]) and not any(b[8:32])


# ---------------------------------------------------------------- locate: raw objects (independent of the generated codec)
def locate(scene, record, sub=None):
    """list of RawObj of every descriptor object found for one pass"""
    sub = sub or userblock.decode_submit(scene, record)
    u = sub.user
    out = []
    sel_sc, sel_db = _ipf_selections(scene, record, sub)
    # D4 / D10
    if not isinstance(u.scissor_array_va, int):
        out += _array(scene, va_of(scene, u.scissor_array_va), 16, sel_sc, 'ScissorEntry')
    if not isinstance(u.depth_bias_array_va, int):
        out += _array(scene, va_of(scene, u.depth_bias_array_va), 12, sel_db, 'DepthBiasEntry')
    # D1
    d1 = find_d1(scene)
    ntex = 0
    if d1 is not None:
        d1b = scene.read(d1.gpu, 0x1000) or b''
        for base in (0, 0x300):
            if len(d1b) >= base + 0x300 and _u(d1b, base, '<Q') == d1.gpu + base + 0x20 and _u(d1b, base + 8, '<Q') == d1.gpu + base + 0x120:
                n = bin(_u(d1b, base + 0x2f0) & 0xf).count('1')
                n = min(n, 4)
                while n and not _is_texstate(d1b[base + 0x20 + 0x20 * (n - 1):base + 0x20 + 0x20 * n]):
                    n -= 1
                if base == 0:
                    ntex = n
                out.append(RawObj('AttachSet%d' % n, d1.role, base, 0x300, d1b[base:base + 0x300], 'D1 set at +0x%x' % base))
                # the two samplers at +0x120 / +0x140 are decoded ONCE, as AttachSet*.sampler_0 / sampler_1 (no separate Sampler objects)
        # store set
        if len(d1b) >= 0x800 and _u(d1b, 0x600, '<Q') == d1.gpu + 0x620 and d1b[0x608:0x620] == b'\xff' * 24:
            n = ntex
            while n and not any(d1b[0x620 + 0x20 * (n - 1):0x620 + 0x20 * n]):
                n -= 1
            out.append(RawObj('StoreSet%d' % n, d1.role, 0x600, 0x20 + 0x20 * n, d1b[0x600:0x620 + 0x20 * n], 'D1 store set'))
    elif find_d1_compact(scene) is not None:
        out += compact_objects(scene, find_d1_compact(scene))
    # D0
    d0, po = find_d0(scene, sub)
    if d0 is not None:
        if u.tile_program_flag == 0:        # fast clear: N 0x30-byte entries at +0x88, then 2N pointer pairs (agx3_desc.xml ClearEntry); the extent depends on N
            full = scene.read(d0.gpu, 0x200) or b''
            n = 0
            while n < 3 and len(full) >= 0x88 + 0x30 * (n + 1) and struct.unpack_from('<I', full, 0x88 + 0x30 * n + 0x2c)[0] & 0xff0000ff == 0x01000008:
                n += 1
            n = max(n, 1)
            size = {1: 0x100, 2: 0x180, 3: 0x1e0}[n]
            out.append(RawObj('D0Clear' if n == 1 else 'D0Clear%d' % n, d0.role, 0, size, full[:size], 'D0 descriptor pool'))
        else:
            b = scene.read(d0.gpu, 0x100)
            kind = 'D0Draw' if po == 0x40 else 'D0DrawVis'
            if kind == 'D0Draw' and u.sample_count == 1 and any(b[0x50:0x60]):
                kind = 'D0DrawRt'           # r3_rt_frag: addresses where 4x / 8x MSAA keep sample-position floats
            out.append(RawObj(kind, d0.role, 0, 0x100, b, 'D0 descriptor pool'))
    # D5
    ca = u.d5_fragment_data_va
    if not isinstance(ca, int):
        a5 = scene._byrole.get(ca.role)
        b = scene.read(a5.gpu, 0x1000) if a5 else None
        if b and len(b) >= 0xc00:
            tex_va = _u(b, 0xb80, '<Q'); smp_va = _u(b, 0xb88, '<Q')
            ta, sa = _ptr_alloc(scene, tex_va), _ptr_alloc(scene, smp_va)
            if ta is not None and sa is not None:
                out.append(RawObj('D5BindTable', a5.role, 0xb80, 16, b[0xb80:0xb90], 'D5 binding table'))
                nt = 0
                while nt < 8 and tex_va + 32 * (nt + 1) <= smp_va and tex_va >= a5.gpu and _is_texstate(scene.read(tex_va + 32 * nt, 32) or b'\0' * 32):
                    nt += 1
                for i in range(nt):
                    out.append(RawObj('TexStateRead', ta.role, tex_va - ta.gpu + 32 * i, 32, scene.read(tex_va + 32 * i, 32), 'D5 texture %d' % i))
                for i in range(4):
                    sl = scene.read(smp_va + 0x20 * i, 32)
                    if sl and len(sl) == 32 and _is_sampler_slot(sl):
                        out.append(RawObj('Sampler', sa.role, smp_va - sa.gpu + 0x20 * i, 8, sl[:8], 'D5 sampler %d' % i))
                    else:
                        break
            else:
                o = 0xb80
                default = b'\x00\x00\x00\x60' + struct.pack('<I', 0x75b)
                while o + 0x20 <= 0xc00 and b[o:o + 8] == default and not any(b[o + 8:o + 32]):
                    out.append(RawObj('Sampler', a5.role, o, 8, b[o:o + 8], 'D5 default sampler'))
                    o += 0x20
                if o + 0x10 <= 0xc00 and any(b[o:o + 16]) and not any(b[o + 16:o + 32]):
                    if o == 0xb80 and not any(b[o + 8:o + 16]) and _ptr_alloc(scene, _u(b, o, '<Q')) is not None:
                        out.append(RawObj('D5Pointer', a5.role, o, 8, b[o:o + 8], 'D5 pointer word'))      # r_depth_out: a pointer into D2, not four floats
                        tgt = _u(b, o, '<Q')
                        ta5 = _ptr_alloc(scene, tgt)
                        db = scene.read(tgt, 0x90)
                        if db and len(db) == 0x90:                # the block the word points at (struct DepthOutBlock)
                            out.append(RawObj('DepthOutBlock', ta5.role, tgt - ta5.gpu, 0x90, db, 'depth output block'))
                        if b[0xba0:0xba8] == default and not any(b[0xba8:0xbc0]):          # the default sampler follows at +0xba0
                            out.append(RawObj('Sampler', a5.role, 0xba0, 8, b[0xba0:0xba8], 'D5 default sampler'))
                    else:
                        out.append(RawObj('BlendConstants', a5.role, o, 16, b[o:o + 16], 'D5 blend constants'))
    return out


# ---------------------------------------------------------------- texture-state accessors
def format_code(state):
    """the format code of a TexStateRead / TexStateWrite: byte1 | (byte0 >> 6) << 8 = format_lo | format_hi << 8"""
    return state.format_lo | state.format_hi << 8


def set_format_code(state, code):
    """store a format code (10 bits) into format_lo / format_hi; returns the state"""
    if not 0 <= code < 1 << 10:
        raise ValueError('format code 0x%x does not fit in 10 bits' % code)
    state.format_lo, state.format_hi = code & 0xff, code >> 8
    return state


# ---------------------------------------------------------------- opaque ESL blobs (phase 1: no instruction bits are modelled)
JMP_POS = container.JMP_POS


def shdr_sites(b):
    """(offset, VA) of every shader-load instruction (ISA opcode 12942: byte 0 & 0x3f == 7, byte 3 == 0x0e, byte 2 in 0x40/0x48/0x50/0x58) at 2-aligned offsets"""
    out = []
    for o in range(0, len(b) - 9, 2):
        if b[o] & 0x3f == 7 and b[o + 3] == 0x0e and b[o + 2] in (0x40, 0x48, 0x50, 0x58) and b[o + 4] == 0 and b[o + 5] == 0:
            va = container.shdr_get(b, o)
            if (1 << 40) <= va < (1 << 41):
                out.append((o, va))
    return out


def jmp_sites(b):
    """(offset, VA) of every absolute jump (opcode 476, 47 scattered address bits) into the data heap"""
    out = []
    for o in range(0, len(b) - 9, 2):
        if b[o] == 0x5e and (b[o + 2] & 0x15) == 0x11 and (b[o + 3] & 0x0f) == 0x0e and not b[o + 4] & 0xe0 and b[o + 5] == 0 and (b[o + 7] & 0x38) == 0x20 and not b[o + 9] & 0x80:
            va = container.jmp_get(b, o)
            if (1 << 40) <= va < (1 << 41):
                out.append((o, va))
    return out


def find_sites(scene, data):
    """address sites of an ESL block in the documented relocation forms: [Site(offset, form, va, sym or None)] sorted by offset.
    esl pairs (structural), shdr / jmp (pattern + target inside an allocation), q64 (8-aligned word in the data heap that points into an allocation),
    sh4 (the same with VA >> 4, only in blocks without esl pairs: texture-state style words)"""
    sites = []
    taken = set()
    pairs = container.esl_pairs(data)
    for o, va in pairs:
        if va >= 1 << 41:           # structurally an ESL pair but not an address (0x40560_00000100 ...: operand data); re-encoding it would corrupt the data (shifted-address test)
            continue
        sites.append(('esl', o, va))
        taken.update(range(o, o + 16))
    for o, va in shdr_sites(data):
        if scene.sym(va) and not taken.intersection(range(o, o + 10)):
            sites.append(('shdr', o, va))
            taken.update(range(o, o + 10))
    for o, va in jmp_sites(data):
        if scene.sym(va) and not taken.intersection(range(o, o + 10)):
            sites.append(('jmp', o, va))
            taken.update(range(o, o + 10))
    for o in range(0, len(data) - 7, 8):
        if taken.intersection(range(o, o + 8)):
            continue
        v = _u(data, o, '<Q')
        if (1 << 40) <= v < (1 << 41) and scene.sym(v):
            sites.append(('q64', o, v))
            taken.update(range(o, o + 8))
        elif not pairs:
            v4 = (v & container.SH4_MASK) << 4
            if (1 << 40) <= v4 < (1 << 41) and not v4 & 0xff and scene.sym(v4):
                sites.append(('sh4', o, v4))
                taken.update(range(o, o + 8))
    out = []
    for form, o, va in sorted(sites, key=lambda x: x[1]):
        y = scene.sym(va)
        out.append(Site(o, form, va, D.Sym(y[0], y[1]) if y else None))
    return out


def program_starts(scene, record, sub):
    """{(alloc role, offset): source} of every ESL program start named by the user block, the stream launches (vdm6) and the fragment-shader PPP records"""
    out = {}

    def add(va, src):
        if isinstance(va, int) and va < 0x10000:
            return
        a = _ptr_alloc(scene, va)
        if a is not None and a.is_pool:
            out.setdefault((a.role, va - a.gpu), src)
    u = sub.user
    for nm in ('background_args_va', 'eot_a_va', 'eot_b_va', 'partial_background_va', 'partial_eot_a_va', 'partial_eot_b_va'):
        x = getattr(u, nm)
        if not isinstance(x, int):
            add(va_of(scene, x), 'user.' + nm)
    try:
        w = walk.walk_record(scene, record)
    except walk.UnknownBlock as e:
        w = e.walk
    if w:
        for b in w.blocks:
            if b.header == 0x4000002e and len(b.words) > 3:
                add((1 << 40) + ((b.words[3] & 0x0fffffff) << 6), 'stream launch @0x%x' % b.offset)
        for b, r in w.pairs:
            if r.readable and len(r.words) > 5 and r.words[0] == 0x01000000:
                add((1 << 40) + ((r.words[5] & 0x0fffffff) << 6), 'FS record @0x%x' % b.offset)
    return out


def _extents(scene, starts):
    """Blob list (no sites yet filled by the caller) from {(role, offset): how}: a block ends where the next start in the same allocation begins,
    cut after its last non-zero 16-byte unit"""
    byrole = collections.defaultdict(list)
    for (role, off) in starts:
        byrole[role].append(off)
    blobs = []
    for role, offs in sorted(byrole.items()):
        a = scene._byrole[role]
        offs = sorted(offs)
        for i, o in enumerate(offs):
            limit = offs[i + 1] if i + 1 < len(offs) else a.size
            win = scene.read(a.gpu + o, limit - o) or b''
            end = 0
            for k in range(0, len(win) - 15, 16):
                if any(win[k:k + 16]):
                    end = k + 16
            if end:
                data = win[:end]
                blobs.append(Blob(role, o, end, hashlib.sha256(data).hexdigest(), find_sites(scene, data), starts[(role, o)]))
    return blobs


def find_blobs(scene, record, sub=None):
    """opaque ESL program blocks.  Starts: (1) pointers: user block, stream launches, fragment-shader PPP records; (2) ESL pairs inside a found block that
    point into a pool allocation holding no descriptor object (a further program); (3) structure: a 0x80-aligned offset of an allocation that already holds
    a block, whose first 16 bytes are an ESL address pair (unreferenced background / end-of-tile programs of a fast clear)."""
    sub = sub or userblock.decode_submit(scene, record)
    starts = dict(program_starts(scene, record, sub))
    obj_roles = {o.role for o in locate(scene, record, sub)}
    for _ in range(4):
        grew = False
        for b in _extents(scene, starts):
            for x in b.sites:
                if x.form == 'esl' and x.sym is not None:
                    t = scene._byrole[x.sym.role]
                    key = (t.role, x.sym.offset)
                    if t.is_pool and t.role not in obj_roles and key not in starts and any(scene.read(x.va, 16) or b''):
                        starts[key] = 'esl target of %s+0x%x' % (b.role, b.offset)
                        grew = True
        if not grew:
            break
    roles = {r for r, _ in starts}
    for role in sorted(roles):
        a = scene._byrole[role]
        data = scene.read(a.gpu, min(a.size, 0x10000)) or b''
        for o in range(0, len(data) - 15, 0x80):
            if (role, o) in starts or not any(data[o:o + 16]):
                continue
            pr = container.esl_pairs(data[o:o + 16])
            if pr and pr[0][0] == 0:
                starts[(role, o)] = 'structure: ESL pair at the start of a 0x80-aligned block'
    return _extents(scene, starts)


def blob_bytes(scene, blob):
    a = scene._byrole[blob.role]
    return scene.read(a.gpu + blob.offset, blob.length)


def encode_blob(data, blob, addr_map):
    """the blob bytes with every site re-written for the address map (data = the captured / stored bytes; sites carry symbols)"""
    buf = bytearray(data)
    for s in blob.sites:
        va = addr_map[s.sym.role] + s.sym.offset if s.sym is not None else s.va
        container.PUT[{'q64': 0, 'esl': 1, 'va_lo32': 2, 'sh4': 3, 'shdr': 5, 'jmp': 6}[s.form]](buf, s.offset, va)
    return bytes(buf)


# ---------------------------------------------------------------- decode / encode of the typed objects
def _symbolizer(scene, mod):
    def sym(va):
        y = _sym(scene, va)
        return mod.Sym(y[0], y[1]) if y else None
    return sym


def _class(kind):
    if kind in ('ScissorEntry', 'DepthBiasEntry', 'Sampler'):
        return getattr(P, kind)
    return getattr(D, kind)


def decode_descriptors(scene, record, submit=None):
    sub = submit or userblock.decode_submit(scene, record)
    objs = []
    for r in locate(scene, record, sub):
        cls = _class(r.kind)
        mod = P if r.kind in ('ScissorEntry', 'DepthBiasEntry', 'Sampler') else D
        objs.append(DescObject(r.kind, r.role, r.offset, r.size, cls.unpack(r.data, _symbolizer(scene, mod)), r.how))
    return Descriptors(objs, find_blobs(scene, record, sub))


def encode_object(obj, addr_map=None):
    return obj.value.pack(addr_map)


def scene_addr_map(scene):
    return userblock.scene_addr_map(scene)


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    for d in argv:
        s = capture.Scene(d)
        try:
            for r in s.records:
                sub = userblock.decode_submit(s, r)
                for o in decode_descriptors(s, r, sub).objects:
                    print('%-16s %s+0x%x (%d bytes) %s' % (o.kind, o.role, o.offset, o.size, o.how))
                for b in find_blobs(s, r, sub):
                    print('blob %s+0x%x len 0x%x sha256 %s... %d sites' % (b.role, b.offset, b.length, b.sha256[:12], len(b.sites)))
        finally:
            s.close()


if __name__ == '__main__':
    main()
