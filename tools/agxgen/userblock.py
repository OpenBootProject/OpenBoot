#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen typed submit command of one render pass: header, user block, trailer (agx3_user.xml, generated into gen/agx3_user_pack.py).

    decode_submit(scene, record) -> Submit            (addresses become Sym(role, offset) through scene.sym)
    encode_submit(submit, addr_map) -> Encoded        (command bytes {0x10000, S} + header + user block + trailer, relocation sites)
    Submit.to_dict() / Submit.from_dict(d)            (JSON-able)
    python3 userblock.py <scene dir> [...]            (named fields, zero_* skipped, addresses as ROLE+0xoff)

Regenerate the codec after editing agx3_user.xml: python3 -m tools.agxgen genpack --all
The record is the capture.Record of one pass: header 0xc0 bytes after the {0x10000, S} word, user block (0x9d0 bytes for a render pass), trailer
(16-byte header {0, count, 1, 0} and count 24-byte entries).  Only the 0x9d0 render user block is modelled (the other two sizes never occur in the corpora).
"""
import collections
import os
import struct
import sys

try:
    from . import capture
    from .gen import agx3_user_pack as G
except ImportError:                        # run as a script from tools/agxgen
    import capture
    from gen import agx3_user_pack as G

USER_SIZE = 0x9d0
HDR_SIZE = 0xc8            # {0x10000, S} + 0xc0
TRL_HDR, TRL_ENT = 16, 24

Site = collections.namedtuple('Site', 'offset field form sym va parts')     # offset in the command bytes
Encoded = collections.namedtuple('Encoded', 'data sites')


class SubmitError(ValueError):
    pass


class Submit(object):
    def __init__(self, header, user, trailer_header, entries):
        self.header, self.user, self.trailer_header, self.entries = header, user, trailer_header, list(entries)

    def __eq__(self, o):
        return isinstance(o, Submit) and (self.header, self.user, self.trailer_header, self.entries) == (o.header, o.user, o.trailer_header, o.entries)

    def __ne__(self, o):
        return not self.__eq__(o)

    __hash__ = None

    def to_dict(self):
        return dict(header=self.header.to_dict(), user=self.user.to_dict(),
                    trailer=dict(header=self.trailer_header.to_dict(), entries=[e.to_dict() for e in self.entries]))

    @classmethod
    def from_dict(cls, d):
        return cls(G.SubmitHeader.from_dict(d['header']), G.UserBlock.from_dict(d['user']), G.TrailerHeader.from_dict(d['trailer']['header']),
                   [G.TrailerEntry.from_dict(e) for e in d['trailer']['entries']])


def scene_addr_map(scene):
    """{role: base VA} of every allocation of the scene (the capture's own address map)"""
    return {a.role: a.gpu for a in scene.allocs}


def symbolizer(scene):
    def sym(va):
        y = scene.symbolize(va)                # one policy for every decoder (capture.Scene.symbolize)
        return G.Sym(y[0], y[1]) if y else None
    return sym


def split_command(record):
    """(command word pair + header, user block, trailer) as the raw byte strings of a capture.Record"""
    return struct.pack('<II', 0x10000, record.S) + record.header, record.user, record.trailer


def decode_raw(head, user, trailer, sym=None):
    if len(head) != HDR_SIZE or len(user) != USER_SIZE:
        raise SubmitError('unsupported submit command: header %d bytes, user block %d bytes' % (len(head), len(user)))
    th = G.TrailerHeader.unpack(trailer[:TRL_HDR])
    if len(trailer) != TRL_HDR + TRL_ENT * th.count:
        raise SubmitError('trailer of %d bytes does not match its count %d' % (len(trailer), th.count))
    ents = [G.TrailerEntry.unpack(trailer[TRL_HDR + TRL_ENT * i:TRL_HDR + TRL_ENT * (i + 1)], sym) for i in range(th.count)]
    return Submit(G.SubmitHeader.unpack(head), G.UserBlock.unpack(user, sym), th, ents)


def decode_submit(scene, record):
    head, user, trailer = split_command(record)
    return decode_raw(head, user, trailer, symbolizer(scene))


def encode_submit(sub, addr_map=None):
    """bytes of the command and the relocation sites (offsets inside the command bytes)"""
    sites = []
    parts = []
    off = 0
    for obj, base in [(sub.header, 0), (sub.user, HDR_SIZE), (sub.trailer_header, HDR_SIZE + USER_SIZE)] + \
                     [(e, HDR_SIZE + USER_SIZE + TRL_HDR + TRL_ENT * i) for i, e in enumerate(sub.entries)]:
        b, rel = obj.pack_ex(addr_map)
        parts.append(b)
        sites.extend(Site(base + r.offset, r.field, r.form, r.sym, r.va, r.parts) for r in rel)
    data = b''.join(parts)
    if len(data) != HDR_SIZE + USER_SIZE + TRL_HDR + TRL_ENT * len(sub.entries):
        raise SubmitError('internal size error')
    return Encoded(data, sites)


# ---------------------------------------------------------------- dump
def _fmt(f, v):
    if isinstance(v, G.Sym):
        return str(v)
    if f['kind'] == 'struct':
        return '{%s}' % ', '.join('%s=%s' % (g['name'], _fmt(g, getattr(v, g['name']))) for g in type(v).fields())
    if isinstance(v, bool):
        return str(v)
    if isinstance(v, int):
        return '0x%x' % v if v > 9 else str(v)
    return str(v)


def dump_struct(obj, title, base=0, out=None, skip_zero=True):
    out = [] if out is None else out
    for f in type(obj).fields():
        if skip_zero and f['name'].startswith('zero_'):
            continue
        v = getattr(obj, f['name'])
        s = '[%s]' % ', '.join(_fmt(f, x) for x in v) if f['count'] is not None else _fmt(f, v)
        if f['kind'] != 'struct' and (f['start'] % 8 or f['size'] % 8):      # sub-byte field: byte offset of its word and the bit range inside the word
            pos = '0x%03x:%d' % (base + f['start'] // 32 * 4, f['start'] % 32) + ('-%d' % (f['start'] % 32 + f['size'] - 1) if f['size'] > 1 else '')
        else:
            pos = '0x%03x' % (base + f['start'] // 8)
        out.append('%s+%s %-3s %-26s = %s' % (title, pos, f['status'], f['name'], s))
    return out


def dump_submit(sub):
    out = dump_struct(sub.header, 'hdr')
    out += dump_struct(sub.user, 'user')
    out += dump_struct(sub.trailer_header, 'trl')
    for i, e in enumerate(sub.entries):
        out += dump_struct(e, 'trl.rt%d' % i, 16 + 24 * i)
    return out


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if not argv:
        print(__doc__)
        return 2
    for d in argv:
        s = capture.Scene(d)
        try:
            for r in s.records:
                print('== %s pass %d (%s, S=0x%x)' % (s.name, r.index, r.kind, r.S))
                print('\n'.join(dump_submit(decode_submit(s, r))))
        finally:
            s.close()
    return 0


if __name__ == '__main__':
    sys.exit(main())
