#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen typed VDM control stream: decode a captured pass stream into block objects, encode it back, dump it readably.

    decode_stream(scene, record) -> PassStream           (addresses become Sym(role, offset) through scene.sym)
    encode_stream(pass_stream, addr_map) -> Encoded      (stream bytes, record bytes per record VA, relocation sites)
    PassStream.to_dict() / PassStream.from_dict(d)       (JSON-able)
    python3 -m tools.agxgen.stream <scene dir> [...]     (readable dump, one line per block)

A Block is a list of generated structs (agx3_cmd.xml): the first is the header, the others the payloads selected by the presence bits.
Blocks: ppp (pair, carries the decoded PPP record), barrier, vdm_state, index_list, mesh_launch, tessellate, end.
Presence-bit rules (which header bits select which payload struct) are the ones fitted in walk.py; bits never seen raise StreamError.
"""
import collections
import os
import struct
import sys

try:
    from . import walk, ppp
    from .gen import agx3_pack as P
except ImportError:                        # run as a script from tools/agxgen
    import walk, ppp
    from gen import agx3_pack as P


class StreamError(ValueError):
    pass


Relocation = collections.namedtuple('Relocation', 'container offset field form sym va parts')
Encoded = collections.namedtuple('Encoded', 'stream records relocs')

# header bit (IndexListHeader) -> payload struct, in payload word order
INDEX_PARTS = (('has_index_buffer', 'IndexBuffer'), ('has_count', 'IndexCount'), ('has_instances', 'IndexInstances'),
               ('has_start', 'IndexStart'), ('has_indirect', 'IndexIndirect'), ('has_extra', 'IndexExtra'),
               ('has_index_trailer', 'IndexTrailer'))


def _vdm_parts(h):
    """payload struct names of a VdmStateHeader, in word order"""
    if h.unk_6 or h.unk_9 or h.unk_12: raise StreamError('VDM state with never-seen bits %r' % h)
    out = []
    if h.restart_index: out.append('VdmRestartIndex')
    vs = (h.vs_b1, h.vs_b2, h.vs_b3, h.vs_b5)
    mesh = (h.mesh_b8, h.mesh_b10, h.mesh_b11)
    if all(vs) and not any(mesh):
        out.append('VdmVertexShader')
    elif all(mesh) and h.vs_b2 and h.vs_b3 and h.vs_b5 and not h.vs_b1:
        out.append('VdmMeshState')
    elif any(vs) or any(mesh):
        raise StreamError('VDM state: bit group of the vertex/mesh state only partly set: %r' % h)
    if h.tess_b4 and h.tess_b7: out.append('VdmTessellation')
    elif h.tess_b4 or h.tess_b7: raise StreamError('VDM state: tessellation bits 4/7 only partly set')
    return out


def _index_parts(h):
    if h.unk_25: raise StreamError('index list with never-seen bit 25')
    return [n for f, n in INDEX_PARTS if getattr(h, f)]


class Block(object):
    """kind + parts (generated struct objects, header first) + record (ppp blocks: the decoded PPP record object)"""
    __slots__ = ('kind', 'parts', 'record')

    def __init__(self, kind, parts, record=None):
        self.kind = kind
        self.parts = list(parts)
        self.record = record

    @property
    def header(self):
        return self.parts[0]

    def pack_ex(self, addr_map):
        out, rel, off = [], [], 0
        for p in self.parts:
            b, r = p.pack_ex(addr_map)
            out.append(b)
            rel += [(off + x.offset,) + tuple(x[1:]) for x in r]
            off += len(b)
        return b''.join(out), rel

    def to_dict(self):
        d = {'kind': self.kind, 'parts': [{'struct': type(p).__name__, 'fields': p.to_dict()} for p in self.parts]}
        if self.record is not None:
            d['record'] = {'struct': type(self.record).__name__, 'fields': self.record.to_dict()}
        return d

    @classmethod
    def from_dict(cls, d):
        parts = [P.STRUCTS[p['struct']].from_dict(p['fields']) for p in d['parts']]
        rec = None
        if 'record' in d:
            rec = P.STRUCTS[d['record']['struct']].from_dict(d['record']['fields'])
        return cls(d['kind'], parts, rec)

    def __eq__(self, o):
        return isinstance(o, Block) and self.kind == o.kind and self.parts == o.parts and self.record == o.record

    def __repr__(self):
        return 'Block(%s, %r)' % (self.kind, self.parts)


def _kind_of_header(word):
    t = word >> 29
    if t == 3 and word >> 28 & 1: return 'mesh_launch'
    return {0: 'ppp', 1: 'barrier', 2: 'vdm_state', 3: 'index_list', 5: 'tessellate', 6: 'end'}.get(t)


def decode_block(words, symbolizer=None, record=None):
    """words: the block's words (as split by walk.py). record: for ppp blocks, the PPP record object. Raises StreamError on a length mismatch."""
    data = struct.pack('<%dI' % len(words), *words)
    kind = _kind_of_header(words[0])
    sy = symbolizer
    if kind == 'ppp':
        parts = [P.PppPair.unpack(data, sy)]
    elif kind == 'barrier':
        parts = [P.Barrier.unpack(data, sy)]
    elif kind == 'end':
        parts = [P.Terminator.unpack(data, sy)]
    elif kind == 'mesh_launch':
        parts = [P.MeshLaunch.unpack(data, sy)]
    elif kind == 'tessellate':
        parts = [P.Tessellate.unpack(data, sy)]
    elif kind in ('vdm_state', 'index_list'):
        hcls = P.VdmStateHeader if kind == 'vdm_state' else P.IndexListHeader
        hdr = hcls.unpack(data[:4], sy)
        names = _vdm_parts(hdr) if kind == 'vdm_state' else _index_parts(hdr)
        parts = [hdr]
        off = 4
        for n in names:
            cls = P.STRUCTS[n]
            size = cls.SIZE
            if off + size > len(data): raise StreamError('%s block %08x: payload %s runs past the block' % (kind, words[0], n))
            parts.append(cls.unpack(data[off:off + size], sy))
            off += size
        if off != len(data):
            raise StreamError('%s block %08x: %d bytes decoded, block has %d' % (kind, words[0], off, len(data)))
    else:
        raise StreamError('block header %08x' % words[0])
    if sum(type(p).SIZE for p in parts) != len(data):
        raise StreamError('block %08x: struct sizes %d != %d bytes' % (words[0], sum(type(p).SIZE for p in parts), len(data)))
    return Block(kind, parts, record)


class PassStream(object):
    """stream: where the stream lives (Sym or VA); blocks: list of Block"""

    def __init__(self, stream, blocks):
        self.stream = stream
        self.blocks = list(blocks)

    def to_dict(self):
        s = self.stream
        return {'stream': {'sym': s.role, 'offset': s.offset} if isinstance(s, P.Sym) else s,
                'blocks': [b.to_dict() for b in self.blocks]}

    @classmethod
    def from_dict(cls, d):
        s = d['stream']
        if isinstance(s, dict): s = P.Sym(s['sym'], s['offset'])
        return cls(s, [Block.from_dict(b) for b in d['blocks']])

    def __eq__(self, o):
        return isinstance(o, PassStream) and self.stream == o.stream and self.blocks == o.blocks

    def pairs(self):
        return [b for b in self.blocks if b.kind == 'ppp']


def make_symbolizer(scene):
    def sy(va):
        y = scene.symbolize(va)
        return P.Sym(y[0], y[1]) if y else None
    return sy


def decode_stream(scene, record):
    """walk the pass record's stream (walk.py delimits the blocks) and decode every block and every PPP record"""
    w = walk.walk_record(scene, record)
    sy = make_symbolizer(scene)
    blocks = []
    pairs = iter(w.pairs)
    for blk in w.blocks:
        rec = None
        if blk.type == 0:
            _b, r = next(pairs)
            if not r.readable: raise StreamError('PPP record %x not readable' % r.va)
            rec = ppp.decode_record(struct.pack('<%dI' % len(r.words), *r.words), sy)
        blocks.append(decode_block(blk.words, sy, rec))
    return PassStream(sy(w.stream_va) or w.stream_va, blocks)


def _resolve(addr, addr_map):
    if isinstance(addr, P.Sym):
        try:
            return addr_map[addr.role] + addr.offset
        except KeyError:
            raise P.UnresolvedSymbol(addr.role)
    return addr


def encode_stream(ps, addr_map):
    """-> Encoded(stream bytes, {record VA: record bytes}, [Relocation]). Record VAs come from the pairs' record addresses."""
    chunks, relocs, records = [], [], {}
    off = 0
    for b in ps.blocks:
        data, rel = b.pack_ex(addr_map)
        for r in rel:
            relocs.append(Relocation(('stream',), off + r[0], r[1], r[2], r[3], r[4], r[5]))
        chunks.append(data)
        off += len(data)
        if b.kind == 'ppp':
            pair = b.parts[0]
            va = _resolve(pair.record, addr_map)
            rdata, rrel = ppp.encode_record(b.record, addr_map)
            if len(rdata) != pair.size_words * 4:
                raise StreamError('PPP pair says %d words, record %s has %d' % (pair.size_words, type(b.record).__name__, len(rdata) // 4))
            if va in records and records[va] != rdata:
                raise StreamError('two different records encode to VA %x' % va)
            if va not in records:
                for r in rrel:
                    relocs.append(Relocation(('record', va), r.offset, r.field, r.form, r.sym, r.va, r.parts))
            records[va] = rdata
    return Encoded(b''.join(chunks), records, relocs)


# ---------------------------------------------------------------- readable dump

def _fmt_val(v):
    if isinstance(v, dict) and 'sym' in v: return '%s+0x%x' % (v['sym'], v['offset'])
    if isinstance(v, dict) and 'f32_bits' in v: return 'f32(%s)' % v['f32_bits']
    if isinstance(v, bool): return 'T' if v else 'F'
    if isinstance(v, int): return '0x%x' % v if v > 9 else str(v)
    if isinstance(v, float): return '%g' % v
    if isinstance(v, list): return '[%s]' % ','.join(_fmt_val(x) for x in v)
    return str(v)


def _flat(d, prefix=''):
    for k, v in d.items():
        if isinstance(v, dict) and 'sym' not in v and 'f32_bits' not in v:
            for x in _flat(v, prefix + k + '.'): yield x
        elif isinstance(v, list) and v and isinstance(v[0], dict) and 'sym' not in v[0] and 'f32_bits' not in v[0]:
            for i, e in enumerate(v):
                for x in _flat(e, '%s%s[%d].' % (prefix, k, i)): yield x
        else:
            yield prefix + k, v


def fields_text(obj, hide=('block_type', 'header'), only_true=False):
    """name=value pairs of a struct object; unknown (unk_*) fields only when non-zero; block_type and header words are hidden;
    only_true: a presence-bit header prints only the bits that are set"""
    out = []
    for k, v in _flat(obj.to_dict()):
        last = k.split('.')[-1]
        if last in hide: continue
        if last.startswith('unk_') and (v == 0 or v is False or (isinstance(v, list) and not any(v))): continue
        if only_true and v is False: continue
        out.append(k if only_true and v is True else '%s=%s' % (k, _fmt_val(v)))
    return ' '.join(out)


def format_stream(ps, name=''):
    lines = ['pass stream %s%s: %d blocks' % (name + ' ' if name else '', _fmt_val_sym(ps.stream), len(ps.blocks))]
    off = 0
    for b in ps.blocks:
        n = sum(type(p).SIZE for p in b.parts) // 4
        h = b.header
        if b.kind == 'ppp':
            rec = b.record
            lines.append('%04x %-10s %2dw -> %s %s' % (off, 'ppp', n, _fmt_val_sym(h.record), type(rec).__name__))
            lines.append('       %s' % (fields_text(rec) or '(all fields default)'))
        else:
            lines.append('%04x %-10s %2dw %s' % (off, b.kind, n, fields_text(h, only_true=True)))
            for p in b.parts[1:]:
                lines.append('       %s: %s' % (type(p).__name__, fields_text(p)))
        off += n * 4
    return '\n'.join(lines)


def _fmt_val_sym(a):
    return '%s+0x%x' % (a.role, a.offset) if isinstance(a, P.Sym) else '0x%x' % a if isinstance(a, int) else str(a)


def main(argv):
    try:
        from . import capture
    except ImportError:
        import capture
    if not argv:
        print(__doc__)
        return 2
    for path in argv:
        s = capture.Scene(path)
        try:
            for r in s.records:
                ps = decode_stream(s, r)
                print(format_stream(ps, '%s pass %d' % (s.name, r.index)))
        finally:
            s.close()
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
