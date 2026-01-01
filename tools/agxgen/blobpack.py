#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen blobpack: the program pack, an offline file with every opaque item the builder copies from the blob store for one scene class (format: BLOBPACK.md, version 1).

A pack is the COMPOSED bundle of one build (compose.py already chose the donors): the items the builder took (VA 0 template, program heap, USC prefix and code records, ETAB records, constants-pool driver
tables, scene block, vertex / fragment ESL blocks, background / end-of-tile ESL blocks and their code), each in its canonical address frame with role, offset, size, relocation sites (offset, form, target
role, target / record reference) and holes; the pipeline words (vertex launch words, fragment-record words); the program-property words; the donor's inline-data size.  Nothing else is read from the blob store:
`build_rpl` builds a set THROUGH a pack (build.build(bundle=...)), and `place` is the reference placement of one item (what the C reader does).

    python3 -m tools.agxgen blobpack write <scene.json> <out.pack> [--shaders DIR]    pack of the scene's class, key written from the scene
    python3 -m tools.agxgen blobpack show <file.pack>
    python3 -m tools.agxgen blobpack check <file.pack> <scene.json> [--shaders DIR]   build through the pack and compare with the blob-store build, byte for byte
    python3 -m tools.agxgen blobpack build <file.pack> <scene.json> <out.rpl> [--shaders DIR]

Python 3 standard library only (the readers of other languages need the format document only).
"""
import hashlib
import json
import os
import struct
import sys
import zlib

try:
    from . import blobstore, build as B, bscene, container as C, progprops, scenedesc
except ImportError:                                   # run as a script from tools/agxgen
    import blobstore, build as B, bscene, container as C, progprops, scenedesc

MAGIC = b'AGXBPACK'
VERSION = 1
HEADER_SIZE = 0x50
NONE = 0xFFFFFFFF
SEC_STR, SEC_ITEM, SEC_SITE, SEC_HOLE, SEC_PAY, SEC_ROLE, SEC_PIPE, SEC_PROP = 1, 2, 3, 4, 5, 6, 7, 8
SECTIONS = (SEC_STR, SEC_ITEM, SEC_SITE, SEC_HOLE, SEC_PAY, SEC_ROLE, SEC_PIPE, SEC_PROP)
ITEM_SIZE, SITE_SIZE, HOLE_SIZE, ROLE_SIZE, PIPE_SIZE, PROP_SIZE = 64, 32, 16, 24, 96, 24
FORMS = ('q64', 'esl', 'sh4', 'shdr', 'jmp')                  # site form numbers 0..4: the relocation forms of container.py (CONTAINER.md)
F_TARGET, F_PARAM, F_RECORD = 1, 2, 4                         # site flags
STORE_HOLE_KINDS = ('va0.varying_word', 'unknown')            # hole kinds that are the blob store's holes (the others are ranges the builder writes in an item that has none)
ITEM_FAMILIES = ('heap', 'prefix_usc', 'prefix_etab', 'code', 'const', 'esl', 'va0', 'ctable')


class PackError(ValueError):
    pass


# ------------------------------------------------------------------------------------------------ key
def pack_key(sd, table, donor, inline_end):
    """the key text of the pack of a build scene: what selects the items (class of the pass and the compiled programs).  Canonical JSON: sorted keys, no blanks"""
    p = sd['pipeline']
    t = sd['target']
    ve, fe = table[p['vs']], table[p['fs']]
    h = lambda rel: hashlib.sha256(table.read(rel)).hexdigest()[:16] if rel else 'captured'           # no record file: the donor's own record
    key = {'format': 'agxgen-blobpack-key', 'version': 1, 'donor': donor, 'inline_end': inline_end, 'vs_record': h(ve['record']), 'fs_record': h(fe['record']),
           'targets': [{'format': c['format'], 'load': c['load'], 'store': c['store']} for c in t['color']], 'samples': 1,
           'depth': None if t['depth'] is None else {'format': t['depth']['format'], 'load': t['depth']['load'], 'store': t['depth']['store']},
           'texture': sd['texture'] is not None, 'indexed': any(d['kind'] == 'indexed' for d in sd['draws']), 'launches': 1}
    return json.dumps(key, sort_keys=True, separators=(',', ':'))


# ------------------------------------------------------------------------------------------------ writer
class _Strings(object):
    def __init__(self):
        self.blob = bytearray(b'\0')
        self.at = {'': 0}

    def add(self, s):
        if s is None:
            return NONE
        if s not in self.at:
            self.at[s] = len(self.blob)
            self.blob += s.encode('utf-8') + b'\0'
        return self.at[s]


def collect(built, key, inline_end):
    """(items, roles, pipelines, props) of a Built: exactly the bundle items the builder took (Built.used_items)"""
    bun = built.bundle
    locs = list(built.used_items)
    items = [bun.items[l] for l in locs]
    return items, bun.roles, bun.pipelines, built.props_values


def pack_bytes(built, key, inline_end, donor_name):
    """the pack file of a Built: header (donor name = first string, inline size, key), the CRC32 of everything after the CRC field (header +0x14)"""
    items, roles, pipes, props = collect(built, key, inline_end)
    strs = _Strings()
    donor_off = strs.add(donor_name)
    data = bytearray(write_with(strs, built, items, roles, pipes, props, key, inline_end, donor_off))
    struct.pack_into('<I', data, 0x14, zlib.crc32(bytes(data[0x18:])))
    return bytes(data)


def write_with(strs, built, items, roles, pipes, props, key, inline_end, donor_off):
    bun = built.bundle
    locs = [it.local for it in items]
    pay = bytearray()
    item_recs, site_recs, hole_recs = [], [], []
    for it in items:
        while len(pay) % 16:
            pay.append(0)
        poff = len(pay)
        pay += it.payload
        first_site, first_hole = len(site_recs), len(hole_recs)
        tg = bun.site_targets.get(it.local, {})
        for s in it.sites:
            fixed = blobstore._fixed(s)
            target = s.target if fixed else tg.get(s.offset)
            flags = (F_TARGET if target is not None else 0) | (0 if fixed else F_PARAM) | (F_RECORD if s.item is not None else 0)
            site_recs.append(struct.pack('<8I', s.offset, FORMS.index(s.kind), strs.add(s.role), flags, 0 if target is None else target, strs.add(s.item), 0 if s.item_off is None else s.item_off, 0))
        fills = [(o, n, 'va0.varying_word' if it.family == 'va0' else 'unknown') for (o, n) in it.holes] + list(built.fills.get(it.local, []))
        for (o, n, kind) in sorted(fills):
            hole_recs.append(struct.pack('<4I', o, n, strs.add(kind), 0))
        item_recs.append(struct.pack('<15I', strs.add(it.local), strs.add(it.name), strs.add(it.family), strs.add(it.kind), strs.add(it.tag), strs.add(it.role), strs.add(it.why or ''),
                                     it.offset, it.length, poff, first_site, len(it.sites), first_hole, len(hole_recs) - first_hole, zlib.crc32(it.payload)) + b'\0' * 4)
    role_recs = [struct.pack('<IIQQ', strs.add(r), 0, v['gpu'], v['size']) for r, v in sorted(roles.items())]
    pipe_recs = []
    for k, p in enumerate(pipes):
        vl, fr = p['vertex_launch'], p.get('fragment_record')
        if fr is not None and len(fr['words']) != 7:
            raise PackError('pipeline %d: the fragment record has %d words' % (k, len(fr['words'])))
        nm = lambda key_: strs.add(p.get(key_) if p.get(key_) in locs else None)
        flags = (1 if fr is not None else 0) | (2 if fr is not None and fr['has_cf_bindings'] else 0)
        words = [k, flags, vl['block_offset'], vl['flag_word'], vl['word2'], vl['outputs_word'], vl['tail_word']]
        words += ([fr['block_offset']] + list(fr['words']) + [fr['cf_binding_count'], fr['cf_binding_va_low']]) if fr is not None else [0] * 10
        words += [nm('vs_esl'), nm('fs_esl'), nm('vs_code'), nm('fs_code'), nm('cf_table'), nm('vs_const')]
        assert len(words) == 23, len(words)
        pipe_recs.append(struct.pack('<24I', *(words + [0])))
    prop_recs = []
    for g in sorted(props):
        for f in sorted(props[g]):
            prop_recs.append(struct.pack('<IIIIQ', strs.add(g), strs.add(built.props_used[g]), strs.add(f), 0, props[g][f]))
    secs = {SEC_STR: (bytes(strs.blob), len(strs.blob)), SEC_ITEM: (b''.join(item_recs), len(item_recs)), SEC_SITE: (b''.join(site_recs), len(site_recs)), SEC_HOLE: (b''.join(hole_recs), len(hole_recs)),
            SEC_PAY: (bytes(pay), len(items)), SEC_ROLE: (b''.join(role_recs), len(role_recs)), SEC_PIPE: (b''.join(pipe_recs), len(pipe_recs)), SEC_PROP: (b''.join(prop_recs), len(prop_recs))}
    keyb = key.encode('utf-8')
    table_off = HEADER_SIZE
    key_off = table_off + 16 * len(SECTIONS)
    off = key_off + len(keyb)
    layout = {}
    for sid in SECTIONS:
        off = (off + 15) & ~15
        layout[sid] = off
        off += len(secs[sid][0])
    size = (off + 15) & ~15
    buf = bytearray(size)
    for i, sid in enumerate(SECTIONS):
        buf[layout[sid]:layout[sid] + len(secs[sid][0])] = secs[sid][0]
        struct.pack_into('<4I', buf, table_off + 16 * i, sid, layout[sid], len(secs[sid][0]), secs[sid][1])
    buf[key_off:key_off + len(keyb)] = keyb
    struct.pack_into('<8s10I', buf, 0, MAGIC, VERSION, HEADER_SIZE, size, 0, len(SECTIONS), table_off, key_off, len(keyb), inline_end, donor_off)
    return bytes(buf)


# ------------------------------------------------------------------------------------------------ reader
class PackProps(object):
    """progprops.Props look-alike: the words of the pack (one key per group)"""
    def __init__(self, groups):
        self.groups = groups                               # {group: (keyname, {field: value})}

    def get(self, group, names):
        k = progprops.keyname(names)
        if group not in self.groups or self.groups[group][0] != k:
            raise progprops.NeedsProp('%s: the pack holds no program property for key %s' % (group, k))
        return dict(self.groups[group][1])


class Pack(object):
    def __init__(self, data):
        if len(data) < HEADER_SIZE or data[:8] != MAGIC:
            raise PackError('not an AGXBPACK file')
        (self.version, hsize, size, crc, nsec, tab_off, key_off, key_len, self.inline_end, donor_off) = struct.unpack_from('<10I', data, 8)
        if self.version != VERSION or hsize != HEADER_SIZE:
            raise PackError('pack version %d header %#x: this reader reads version %d' % (self.version, hsize, VERSION))
        if size != len(data) or crc != zlib.crc32(data[0x18:]):
            raise PackError('pack size / CRC mismatch')
        self.data = data
        self.key = data[key_off:key_off + key_len].decode('utf-8')
        self.sec = {}
        for i in range(nsec):
            sid, off, sz, cnt = struct.unpack_from('<4I', data, tab_off + 16 * i)
            self.sec[sid] = (off, sz, cnt)
        for sid in SECTIONS:
            if sid not in self.sec:
                raise PackError('section %d missing' % sid)
        so, ss, _ = self.sec[SEC_STR]
        self._str = data[so:so + ss]
        self.donor_name = self.s(donor_off)
        self.items, self.sites, self.holes, self.roles, self.pipes, self.props = [], [], [], {}, [], {}
        io, _, ic = self.sec[SEC_ITEM]
        po, _, _ = self.sec[SEC_PAY]
        for i in range(ic):
            r = struct.unpack_from('<15I', data, io + ITEM_SIZE * i)
            it = dict(local=self.s(r[0]), name=self.s(r[1]), family=self.s(r[2]), kind=self.s(r[3]), tag=self.s(r[4]), role=self.s(r[5]), why=self.s(r[6]), offset=r[7], length=r[8], poff=r[9],
                      first_site=r[10], n_sites=r[11], first_hole=r[12], n_holes=r[13], crc=r[14])
            it['payload'] = data[po + it['poff']:po + it['poff'] + it['length']]
            if zlib.crc32(it['payload']) != it['crc']:
                raise PackError('item %s: payload CRC mismatch' % it['local'])
            self.items.append(it)
        so_, _, sc = self.sec[SEC_SITE]
        for i in range(sc):
            o, form, role, flags, target, ref, ref_off, _ = struct.unpack_from('<8I', data, so_ + SITE_SIZE * i)
            self.sites.append(dict(offset=o, kind=FORMS[form], role=self.s(role), flags=flags, target=target, ref=self.s(ref), ref_off=ref_off))
        ho, _, hc = self.sec[SEC_HOLE]
        for i in range(hc):
            o, n, kind, _ = struct.unpack_from('<4I', data, ho + HOLE_SIZE * i)
            self.holes.append(dict(offset=o, length=n, kind=self.s(kind)))
        ro, _, rc = self.sec[SEC_ROLE]
        for i in range(rc):
            name, _, gpu, sz = struct.unpack_from('<IIQQ', data, ro + ROLE_SIZE * i)
            self.roles[self.s(name)] = {'gpu': gpu, 'size': sz}
        po_, _, pc = self.sec[SEC_PIPE]
        for i in range(pc):
            w = struct.unpack_from('<24I', data, po_ + PIPE_SIZE * i)
            has_fr, has_cf = bool(w[1] & 1), bool(w[1] & 2)
            p = {'index': w[0], 'vertex_launch': {'block_offset': w[2], 'flag_word': w[3], 'word2': w[4], 'outputs_word': w[5], 'tail_word': w[6]}}
            if has_fr:
                p['fragment_record'] = {'block_offset': w[7], 'words': list(w[8:15]), 'cf_binding_count': w[15], 'cf_binding_va_low': w[16], 'has_cf_bindings': has_cf}
            else:
                p['fragment_record'] = None
            for k, key_ in enumerate(('vs_esl', 'fs_esl', 'vs_code', 'fs_code', 'cf_table', 'vs_const')):
                v = self.s(w[17 + k])
                if v is not None:
                    p[key_] = v
            self.pipes.append(p)
        qo, _, qc = self.sec[SEC_PROP]
        for i in range(qc):
            g, k, f, _, v = struct.unpack_from('<IIIIQ', data, qo + PROP_SIZE * i)
            gn = self.s(g)
            self.props.setdefault(gn, (self.s(k), {}))[1][self.s(f)] = v

    def s(self, off):
        if off == NONE:
            return None
        e = self._str.index(b'\0', off)
        return self._str[off:e].decode('utf-8')

    def item_sites(self, it):
        return self.sites[it['first_site']:it['first_site'] + it['n_sites']]

    def item_holes(self, it):
        return self.holes[it['first_hole']:it['first_hole'] + it['n_holes']]

    def bundle(self):
        """a blobstore.Bundle with exactly what the builder reads (items with sites / holes, site targets, roles, pipelines)"""
        bun = blobstore.Bundle(self.donor_name)
        bun.donor_name, bun.inline_end = self.donor_name, self.inline_end
        bun.roles = {r: dict(v) for r, v in self.roles.items()}
        bun.addr_map = {r: v['gpu'] for r, v in self.roles.items()}
        bun.pipelines = [dict(p) for p in self.pipes]
        for p in bun.pipelines:
            p['items'] = [p[k] for k in ('vs_code', 'fs_code', 'cf_table', 'vs_const', 'fs_esl', 'vs_esl') if k in p]
        for it in self.items:
            sites, tg = [], {}
            for s in self.item_sites(it):
                has_t = bool(s['flags'] & F_TARGET)
                param = bool(s['flags'] & F_PARAM)
                rec = bool(s['flags'] & F_RECORD)
                sites.append(blobstore.Site(s['offset'], s['kind'], s['role'], s['target'] if has_t else None, s['ref'] if rec else None, s['ref_off'] if rec else None))
                if param and has_t:
                    tg[s['offset']] = s['target']
            o = blobstore.Item(it['local'], it['kind'], it['tag'], it['role'], it['offset'], it['payload'], sites, [(h['offset'], h['length']) for h in self.item_holes(it) if h['kind'] in STORE_HOLE_KINDS], why=it['why'], family=it['family'])
            if o.name != it['name']:
                raise PackError('item %s: identity %s differs from the stored name %s (payload / sites / holes changed)' % (it['local'], o.name, it['name']))
            bun.items[it['local']] = o
            if tg:
                bun.site_targets[it['local']] = tg
        return bun

    def prop_table(self):
        return PackProps({g: (k, dict(v)) for g, (k, v) in self.props.items()})


# ------------------------------------------------------------------------------------------------ the reference placement (what the C reader does)
def place(pack, item, role_va, record_va, param_targets=None):
    """the bytes of pack item `item` (a dict of Pack.items) with every relocation site re-encoded for an address layout: role_va {role: base VA}, record_va {store item name: VA of that record}
    (sites with a record reference), param_targets {site offset: target offset in the site's role} for the parameter sites (the layout's choice).  Holes stay zero: the builder fills them."""
    buf = bytearray(item['payload'])
    for s in pack.item_sites(item):
        if s['flags'] & F_RECORD:
            va = record_va[s['ref']] + s['ref_off']
        elif s['flags'] & F_PARAM:
            t = (param_targets or {}).get(s['offset'], s['target'] if s['flags'] & F_TARGET else None)
            if t is None:
                raise PackError('item %s: parameter site at +%#x has no target' % (item['local'], s['offset']))
            va = role_va[s['role']] + t
        else:
            va = role_va[s['role']] + s['target']
        C.PUT[blobstore.FORM_KIND[s['kind']]](buf, s['offset'], va)
    return bytes(buf)


# ------------------------------------------------------------------------------------------------ build through a pack
def _desc_and_table(sd, table):
    desc = bscene.to_desc(sd, table.entries)
    return scenedesc.from_dict(desc), desc


def build_through(sd, table, pack):
    """Built of a build scene whose items come from `pack` only (no blob store, no donor lookup)"""
    D, desc = _desc_and_table(sd, table)
    bundle = pack.bundle()
    return B.build(D, None, props=pack.prop_table(), bundle=bundle)


def build_rpl(sd, table, path):
    try:
        from . import pack as P
    except ImportError:
        import pack as P
    with open(path, 'rb') as f:
        pk = Pack(f.read())
    built = build_through(sd, table, pk)
    return P.make_container(built, sd['name']).container.to_bytes()


def write_for_scene(sd, table, path, store=None):
    """build the scene through the blob store, then write the pack of its class (key from the scene)"""
    r = bscene.build(sd, table, store=store)
    built = r.built
    ie = built.donor_inline_end
    key = pack_key(sd, table, table[sd['pipeline']['vs']]['donor'], ie)
    data = pack_bytes(built, key, ie, built.donor)
    with open(path, 'wb') as f:
        f.write(data)
    return data, r


def main(argv=None):
    import argparse
    ap = argparse.ArgumentParser(prog='blobpack')
    ap.add_argument('cmd', choices=['write', 'show', 'check', 'build'])
    ap.add_argument('args', nargs='+')
    ap.add_argument('--shaders', default=None)
    a = ap.parse_args(argv)

    def load(sc):
        with open(sc) as f:
            sd = json.load(f)
        return sd, bscene.ShaderTable.load(a.shaders or os.path.dirname(os.path.abspath(sc)))
    if a.cmd == 'write':
        sd, table = load(a.args[0])
        data, r = write_for_scene(sd, table, a.args[1])
        print('%s: %d bytes, key %s' % (a.args[1], len(data), Pack(data).key))
    elif a.cmd == 'show':
        with open(a.args[0], 'rb') as f:
            pk = Pack(f.read())
        print('key', pk.key)
        print('donor %s  inline_end %#x  items %d  sites %d  pipelines %d' % (pk.donor_name, pk.inline_end, len(pk.items), len(pk.sites), len(pk.pipes)))
        for it in pk.items:
            print('  %-34s %-12s %-8s %-14s +%#08x %7d bytes  %d sites %d holes' % (it['local'], it['family'], it['kind'], it['role'], it['offset'], it['length'], it['n_sites'], it['n_holes']))
    elif a.cmd == 'check':
        sd, table = load(a.args[1])
        with open(a.args[0], 'rb') as f:
            pk = Pack(f.read())
        a_rpl = build_rpl(sd, table, a.args[0])
        import tempfile
        b_rpl = bscene.build(sd, table, tempfile.mkdtemp(prefix='agxgen-pack-')).pk.container.to_bytes()
        print('through the pack: %d bytes; blob store: %d bytes; %s' % (len(a_rpl), len(b_rpl), 'IDENTICAL' if a_rpl == b_rpl else 'DIFFERENT'))
        return 0 if a_rpl == b_rpl else 1
    else:
        sd, table = load(a.args[1])
        rpl = build_rpl(sd, table, a.args[0])
        with open(a.args[2], 'wb') as f:
            f.write(rpl)
        print('%s: %d bytes' % (a.args[2], len(rpl)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
