#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen packaging (M2): a built pass as an AGXRPL01 replay set (.rpl .crc .exp .txt, CONTAINER.md) for the monitor's `render 11 <id>`.

    pool_image(built, addr_map=None) -> PoolImage          the bytes of every pool: typed objects (decode.encode_pass), regions (heap records, tables, vertex data), sites from the encoder
    make_container(built, name, addr_map=None) -> Packed   segments, relocation sites (straight from the encoder, no search by value), user block
    make_expected(built, post, addr_map=None) -> Expected  the .exp: render target, its pre-pass tag-plane fill as byte runs, the post-pass bytes
    write_set(built, out_dir, name, post, notes=()) -> paths
    python3 -m tools.agxgen build <scene.json> --out DIR --name gen_x [options]      (see main())

Segments follow the proven containers: every pool of the pass (zero-fill ones included), the render target (kind 2, no body: the monitor writes its pre-pass image from the .exp),
USC heap and pipeline heap as kind 3 (whole allocation, no ESL scan), VA0 table at VA 0, constants heap / ETAB.  A pool larger than 0x10000 is mapped to 0x10000 or its touched
end (gen_replay zcap rule).  DRVPOOL58 (never reached) is not mapped.

Relocation kinds from the encoder's address forms: va64 -> q64; split of a PPP pair (record) -> u32; split of a texture base / tag -> sh4; va_lo32 -> u32; va_vdm6 -> vdm6 (site = field - 4);
esl / shdr / jmp / q64 / sh4 (ESL blob sites) as they are.  NOT representable: the 32-bit heap-relative words of the per-draw record (depth-bias / scissor entry: `address` form) and the
sites in the submit header and trailer (the monitor builds those): they are listed in Packed.skipped, and the container is only correct at them when the pools keep their VAs.
"""
import argparse
import collections
import copy
import hashlib
import os
import re
import struct
import sys

try:
    from . import blobstore, build as B, container as C, decode, desc, fbc, layout as L, progprops, scenecache, scenedesc, userblock
except ImportError:                        # run as a script from tools/agxgen
    import blobstore, container as C, decode, desc, fbc, progprops, scenecache, scenedesc, userblock
    import build as B
    import layout as L

ZCAP = 0x10000
PagePool = collections.namedtuple('PagePool', 'role va size data written')
Packed = collections.namedtuple('Packed', 'container pools skipped addr_map segroles')


class PackError(ValueError):
    pass


class PoolImage(object):
    """pools: {role: bytearray(size)}, written: {role: bytearray(size) of 0/1}, sites: [decode.PassSite] (pool sites and command sites), command: bytes"""
    def __init__(self, pools, written, sites, command):
        self.pools, self.written, self.sites, self.command = pools, written, sites, command

    def span(self, role):
        w = self.written[role]
        nz = [i for i, x in enumerate(w) if x]
        return (nz[0], nz[-1] + 1) if nz else None


def pool_image(built, addr_map=None):
    am = addr_map or built.addr_map()
    img = decode.encode_pass(built.pass_, am)
    sizes = built.layout.sizes
    pools, written = {}, {}
    sites = list(img.sites)

    def put(role, off, data, what):
        if role not in pools:
            pools[role] = bytearray(sizes[role])
            written[role] = bytearray(sizes[role])
        if off + len(data) > len(pools[role]):
            raise PackError('%s: %s at +0x%x (0x%x bytes) leaves its pool of 0x%x bytes' % (role, what, off, len(data), len(pools[role])))
        for i, b in enumerate(data):
            j = off + i
            if written[role][j] and pools[role][j] != b:
                raise PackError('%s+0x%x: %s overwrites a different byte' % (role, j, what))
        pools[role][off:off + len(data)] = data
        written[role][off:off + len(data)] = b'\1' * len(data)
    for role, m in img.allocs.items():
        for off, data in m.items():
            put(role, off, data, 'object')
    for r in built.regions:
        put(r.role, r.offset, desc.encode_blob(r.data, r, am), r.how)
        for s in r.sites:
            va = am[s.sym.role] + s.sym.offset
            sites.append(decode.PassSite(r.role, r.offset + s.offset, 'site', s.form, s.sym, va, None))
    return PoolImage(pools, written, sites, img.command)


def _kind(site):
    """(container kind, site offset delta) of an encoder site, or None when the container cannot hold it"""
    f = site.form
    if f == 'va64' or f == 'q64':
        return C.R_Q64, 0
    if f == 'va_lo32':
        return C.R_U32, 0
    if f == 'va_vdm6':
        return C.R_VDM6, -4
    if f == 'split':
        return (C.R_SH4, 0) if site.field.endswith(('base', 'tag')) else (C.R_U32, 0)
    if f in ('esl', 'shdr', 'jmp', 'sh4'):
        return {'esl': C.R_ESL, 'shdr': C.R_SHDR, 'jmp': C.R_JMP, 'sh4': C.R_SH4}[f], 0
    return None


def make_container(built, name='gen', addr_map=None):
    am = addr_map or built.addr_map()
    pi = pool_image(built, am)
    lay = built.layout
    segs, segrole = [], []
    def is_mapped(role):                          # the user-driver pool is never reached by a pass, except when a lossy colour target lives in it (rule lossy_target: DRVPOOL58 + 0x800): then the container maps it (zero fill)
        return role != L.DRVPOOL58 or (built.rt is not None and built.rt['role'] == L.DRVPOOL58)
    for role in lay.roles():
        if not is_mapped(role):
            continue
        va, size = am[role], lay.sizes[role]
        if role in ('RT_MS0', 'RT_MS1'):                        # private multisample surface: zero fill, data + tag plane rounded up to 0x4000 (g12_ms4: 0x14000), no expected image
            ms = built.plan.zms_seg if (role == 'RT_MS0' and built.plan.zms) else built.plan.ms_seg
            segs.append(C.Segment(va, ms, C.K_ZERO, 0, 0, b'', ms, 'private multisample surface'))
        elif role.startswith('RT_'):
            segs.append(C.Segment(va, size, C.K_RT, 0, 0, b'', size, 'rt'))
        elif role in pi.pools:
            lo, hi = pi.span(role)
            lo = lo & ~15
            hi = (hi + 15) & ~15
            heap = role in (L.USC_HEAP, L.PIPE_HEAP)
            if role == L.USC_HEAP:
                lo = 0
            mapped = size if (heap or size <= ZCAP) else max(ZCAP, (hi + 0x3fff) & ~0x3fff)
            body = bytes(pi.pools[role][lo:hi])
            if not any(body) and not heap:                      # an object that is all zero bytes (depth-bias entry 0): the proven containers map such a pool as zero fill
                segs.append(C.Segment(va, mapped, C.K_ZERO, 0, 0, b'', size, 'pool %s (zero)' % role))
            else:
                segs.append(C.Segment(va, mapped, C.K_HEAP if heap else C.K_DATA, 0, lo, body, size, 'pool %s' % role))
        elif role == L.VA0:
            raise PackError('no VA-0 table in the built pass')
        else:
            segs.append(C.Segment(va, size, C.K_ZERO, 0, 0, b'', size, 'pool %s (zero)' % role))
        segrole.append(role)
    segrole = [r for r in lay.roles() if is_mapped(r)]
    skipped = []
    relocs = []
    rec_lo = userblock.HDR_SIZE
    rec_hi = rec_lo + userblock.USER_SIZE
    index = {r: i for i, r in enumerate(segrole)}
    for s in pi.sites:
        k = _kind(s)
        if k is None:
            skipped.append(s)
            continue
        kind, delta = k
        if not any(sg.gpu <= s.va < sg.gpu + sg.size for sg in segs):          # a pointer to memory no segment maps (the gap page after a pool): left as is, like the proven containers do
            skipped.append(s)
            continue
        if s.where == 'command':
            if not rec_lo <= s.offset < rec_hi:
                skipped.append(s)
                continue
            relocs.append(C.Reloc(-1, s.offset - rec_lo, kind, s.va))
            continue
        if s.where not in index:
            skipped.append(s)
            continue
        relocs.append(C.Reloc(index[s.where], s.offset + delta, kind, s.va))
    rec = pi.command[rec_lo:rec_hi]
    c = C.Container(rec, segs, relocs)
    c.validate()
    return Packed(c, pi, skipped, am, segrole)


def make_expected(built, post, addr_map=None, name='color0'):
    """post = the post-pass bytes of the render target allocation (length rt alloc), or {role: bytes} for several targets (RT_COLOR0, RT_DEPTH); the pre-pass image is zero data and the raw tag
    over the tag plane(s).  Targets in the order of the proven sets: depth first, then color0.  M3c: a pass without colour attachment has the depth / stencil target alone (rt is None); a depth
    target that is a sub-range of the constants pool has role CONST_TABLE and an offset (its post bytes = data + tag plane)"""
    am = addr_map or built.addr_map()
    rt = built.rt
    dr = built.depth_rt
    posts = post if isinstance(post, dict) else {(rt if rt is not None else dr)['role']: post}
    targets = []
    if rt is not None:
        want = rt['data'] + rt['tag'] if rt.get('subrange') else rt['alloc']
        if len(posts[rt['role']]) != want:
            raise PackError('post-pass image of %d bytes, the render target allocation is %d' % (len(posts[rt['role']]), want))
    if dr is not None:
        if len(posts.get(dr['role'], b'')) != dr['alloc']:
            raise PackError('post-pass image of the depth target missing or not %d bytes' % dr['alloc'])
        targets.append(C.Target(am[dr['role']] + dr.get('offset', 0), posts[dr['role']], dr['width'], dr['height'], scenedesc.FORMATS[dr['format']], 1, dr['runs'], 0, 'depth'))
    if rt is not None:
        f = built.plan.fmt
        mtl = scenedesc.FORMATS[rt['format']]
        pre = (getattr(built, 'pre_images', None) or {}).get(rt['role'])
        if pre is not None:                                       # a pass after an earlier pass (prefill.py): the monitor writes the earlier pass's result as the pre-pass image
            targets.append(C.Target(am[rt['role']] + rt.get('offset', 0), posts[rt['role']], rt['width'], rt['height'], mtl, 1, [], C.F_PREIMG, name, (bytes(pre) + bytes(len(posts[rt['role']])))[:len(posts[rt['role']])]))
        else:
            targets.append(C.Target(am[rt['role']] + rt.get('offset', 0), posts[rt['role']], rt['width'], rt['height'], mtl, 1, [(rt['data'], rt['tag'], f.tag_fill)], 0, name))
    return C.Expected(targets)


def listing(built, packed, name, header=()):
    return packed.container.listing('generated pass %s from donor items of %s' % (name, built.donor), header=header)


def write_set(built, out_dir, name, post, notes=(), addr_map=None):
    os.makedirs(out_dir, exist_ok=True)
    pk = make_container(built, name, addr_map)
    c = pk.container
    blob = c.to_bytes()
    if len(blob) > 0x100000 or len(c.segments) > 40:
        raise PackError('container %d bytes / %d segments exceed the monitor limits' % (len(blob), len(c.segments)))
    exp = make_expected(built, post, pk.addr_map)
    eb = exp.to_bytes()
    if len(eb) > 0x50000:
        raise PackError('.exp of %d bytes exceeds 0x50000' % len(eb))
    base = os.path.join(out_dir, name)
    with open(base + '.rpl', 'wb') as f:
        f.write(blob)
    with open(base + '.crc', 'w') as f:
        f.write(C.crc_text(blob))
    with open(base + '.exp', 'wb') as f:
        f.write(eb)
    hdr = ['set %s generated by tools/agxgen (build.py, pack.py) from scene description %s; donor of the blob-store items: %s' % (name, built.plan.desc.name, built.donor)]
    hdr += ['note: ' + n for n in notes]
    if built.rt is not None:
        hdr += ['compared: color0 %dx%d %s at %x' % (built.rt['width'], built.rt['height'], built.rt['format'], pk.addr_map[built.rt['role']] + built.rt.get('offset', 0))]
    if built.depth_rt is not None:
        dr = built.depth_rt
        hdr += ['compared: depth %dx%d %s at %x' % (dr['width'], dr['height'], dr['format'], pk.addr_map[dr['role']] + dr.get('offset', 0))]
    hdr += ['']
    with open(base + '.txt', 'w') as f:
        f.write('\n'.join(hdr) + '\n' + listing(built, pk, name))
    return [base + e for e in ('.rpl', '.crc', '.exp', '.txt')]


# ---------------------------------------------------------------- hedge variants: unreached device content as named opaque capture items
UNREACHED_ROLES = (L.USC_HEAP, L.ETAB, L.CONST_TABLE)
JOIN_GAP = 0x100


def unreached_items(built, scene, rolemap):
    """[Region] (tag 'unreached') of the non-zero bytes of the capture's device allocations (USC heap, ETAB, constants heap) that the built pass does not write: records and tables no pointer
    of the pass names.  Each item is a run of such bytes (runs less than 0x100 apart, with nothing the builder wrote between them, are joined) with its provenance in `how`
    (scene, role, offset, length, sha256).  Sites: found in the documented forms (desc.find_sites) in ETAB and constants-heap items and re-targeted to this vocabulary, so the sh4 words that
    point at the render target are real relocation sites; USC records hold none (BLOBS.md) and get none."""
    am = L.canon_addr_map(scene, rolemap)
    pi = pool_image(built, am)
    inv = {v: k for k, v in rolemap.items()}
    out = []
    for role in UNREACHED_ROLES:
        a = [x for x in scene.allocs if rolemap[x.role] == role][0]
        data = scene.read(a.gpu, a.size) or b''
        wr = pi.written.get(role) or bytearray(len(data))
        cand = [i for i, b in enumerate(data) if b and not wr[i]]
        runs, i = [], 0
        while i < len(cand):
            lo = hi = cand[i]
            j = i + 1
            while j < len(cand) and cand[j] - hi <= JOIN_GAP and not any(wr[hi:cand[j]]):
                hi = cand[j]
                j += 1
            h8 = min((hi + 8) & ~7, len(data))              # whole 8-byte words (a site must not be cut), unless the builder wrote there
            runs.append((lo, h8 if not any(wr[hi + 1:h8]) else hi + 1))
            i = j
        for lo, hi in runs:
            chunk = bytes(data[lo:hi])
            sites = []
            if role != L.USC_HEAP:
                for st in desc.find_sites(scene, chunk):
                    if st.sym is None:
                        continue
                    r = rolemap.get(st.sym.role)
                    if r is None or r not in built.layout.sizes or r == L.DRVPOOL58:      # a pointer into the never-mapped user-driver pool (0x10000058000) stays a plain value
                        continue
                    sites.append(desc.Site(st.offset, st.form, None, L.Sym(r, st.sym.offset)))
            if role != L.USC_HEAP:                       # desc.find_sites skips the 8-byte base / tag words (sh4) in a block that also has ESL-pair-like data: scan them here
                have = {x.offset for x in sites}
                for o in range(0, len(chunk) - 7, 8):
                    v = struct.unpack_from('<Q', chunk, o)[0]
                    v4 = (v & C.SH4_MASK) << 4
                    y = scene.sym(v4) if (1 << 40) <= v4 < (1 << 41) and not v4 & 0xff else None
                    if y and o not in have and rolemap.get(y[0]) in built.layout.sizes and rolemap[y[0]] != L.DRVPOOL58 and not any(
                            x.offset <= o < x.offset + 16 for x in sites):
                        sites.append(desc.Site(o, 'sh4', None, L.Sym(rolemap[y[0]], y[1])))
                sites.sort(key=lambda x: x.offset)
            how = 'unreached %s+0x%x len 0x%x sha256 %s (scene %s)' % (role, lo, hi - lo, hashlib.sha256(chunk).hexdigest()[:16], scene.name)
            out.append(B.Region(role, lo, chunk, sites, how, 'unreached'))
    return out


def with_unreached(built, scene, rolemap):
    """a copy of the Built whose regions also hold the unreached items"""
    b = copy.copy(built)
    b.regions = list(built.regions) + unreached_items(built, scene, rolemap)
    return b


# ---------------------------------------------------------------- CLI
def _find_capture(arg):
    if os.path.isdir(arg):
        return arg
    try:
        from . import scenecache
    except ImportError:
        import scenecache
    d = os.path.join(scenecache.ROOTS['3'], arg)
    return d if os.path.isdir(d) else None


def post_image(capture, built):
    """post-pass bytes of the render target from a capture's after-pass dump (d001); a dict {role: bytes} when the pass has a depth target as well"""
    try:
        from . import scenecache, decode as DEC
    except ImportError:
        import scenecache
        import decode as DEC
    s = scenecache.load(capture)
    rm = DEC.decode_pass(s, canonical=True).rolemap
    inv = {v: k for k, v in rm.items()}

    def plane(role, offset, n, what):
        a = [x for x in s.allocs if x.role == inv.get(role)]
        data = s.read_after(a[0].gpu + offset, n) if a else None
        if data is None or len(data) != n:
            raise PackError('%s: no after-pass dump of %s (or another size)' % (capture, what))
        return data
    out = {}
    rt, dr = built.rt, built.depth_rt
    if rt is not None:
        if rt.get('subrange'):                  # the target is a sub-range of the constants pool: its bytes at +offset, data plus tag plane
            out[rt['role']] = plane(rt['role'], rt['offset'], rt['data'] + rt['tag'], 'the sub-range render target')
        else:
            try:
                out[rt['role']] = plane(rt['role'] if rt['role'] in inv else 'RT_COLOR0', 0, rt['alloc'], rt['role'])
            except PackError:
                pre = (getattr(built, 'pre_images', None) or {}).get(rt['role'])
                c = built.plan.desc.targets.color[0]
                if pre is None or built.plan.desc.draws or not (c.store == 'dontcare' or (c.load, c.store) == ('load', 'store')):
                    raise
                # a pass after an earlier pass that draws nothing and either discards its store or loads and stores the target changes no byte of it (the capture has no after-pass dump of an unchanged
                # target; the proven sets b3_clrLS / b3_clrCD compare the pre-pass image, flag 1): the expected image is the result of the earlier pass
                out[rt['role']] = (bytes(pre) + bytes(rt['alloc']))[:rt['alloc']]
    if dr is not None:
        t_ = built.plan.desc.targets
        stored = [x.store for x in (t_.depth, t_.stencil) if x is not None]
        if stored and all(x == 'dontcare' for x in stored):          # nothing is stored: the proven set expects the pre-pass image (zero data, raw tag plane), the capture has no after-pass dump
            img = bytearray(dr['alloc'])
            for o, n, fill in dr['runs']:
                img[o:o + n] = bytes([fill]) * n
            out[dr['role']] = bytes(img)
        else:
            out[dr['role']] = plane(dr['role'], dr.get('offset', 0), dr['alloc'], 'the depth target')
    if len(out) == 1 and dr is None:
        return list(out.values())[0]
    return out


def apply_overrides(d, clear=None, viewport=None):
    """the description with another clear colour of attachment 0 and / or another viewport (the two deliberate one-change variants)"""
    data = scenedesc.to_dict(d)
    if clear is not None:
        data['targets']['color'][0]['clear'] = list(clear)
    if viewport is not None:
        for rs in data['raster_states'].values():
            rs['viewports'][0].update(dict(zip(('x', 'y', 'w', 'h'), (float(v) for v in viewport))))
    return scenedesc.from_dict(data)


def main(argv=None):
    ap = argparse.ArgumentParser(prog='build', description='build a render pass from a scene description and package it as a replay set')
    ap.add_argument('scene', help='scene description JSON')
    ap.add_argument('--out', required=True, help='output directory')
    ap.add_argument('--name', required=True, help='set name (gen_<x>)')
    ap.add_argument('--capture', help='capture scene (name or directory) whose after-pass dump is the expected image (default: the scene of the description)')
    ap.add_argument('--clear', help='r,g,b,a: another clear colour of attachment 0')
    ap.add_argument('--viewport', help='x,y,w,h: another viewport')
    ap.add_argument('--exclude', action='append', default=[], help='blob-store scene to leave out as donor (repeatable)')
    ap.add_argument('--with-unreached', action='store_true', help='hedge variant: also place the capture\'s unreached device content (USC / ETAB / constants heap) as opaque items')
    ap.add_argument('--exp-from-codec', help='OLD:NEW (as --post-recolour): the expected image of the set itself is the codec-computed one (no capture has this colour); also writes <name>.rgba '
                    '(AGXRGB01, the pixel image for `agxfw render 17`) and notes the byte-compare caveat in the .txt')
    ap.add_argument('--rgba', action='store_true', help='write <name>.rgba (AGXRGB01 of the expected image, for the monitor\'s pixel verdict)')
    ap.add_argument('--post-recolour', help='r,g,b,a bytes of the old colour : of the new colour (decimal, e.g. 17,34,51,68:0,0,0,255): the expected image is the capture image with that '
                    'background replaced through the framebuffer codec (fbc.py); written as <name>.exp.codec next to the real .exp')
    a = ap.parse_args(sys.argv[1:] if argv is None else argv)
    if not re.fullmatch(r'\w+', a.name):
        ap.error('set name: [A-Za-z0-9_]+')
    d = scenedesc.load(a.scene)
    d = apply_overrides(d, [float(x) for x in a.clear.split(',')] if a.clear else None, [float(x) for x in a.viewport.split(',')] if a.viewport else None)
    st = blobstore.Store().load()
    built = B.build(d, st, exclude=tuple(a.exclude))
    own_cap = _find_capture(d.name)
    cap = _find_capture(a.capture or d.name)
    if cap is None:
        ap.error('no capture with an after-pass dump for %s: pass --capture' % (a.capture or d.name))
    notes = []
    codec = None
    if a.post_recolour or a.exp_from_codec:
        old, new = [bytes(int(v) for v in part.split(',')) for part in (a.exp_from_codec or a.post_recolour).split(':')]
        own = post_image(own_cap, built)                 # the capture of the description itself (r2_t0), not the one of --capture
        rc = fbc.replace_colour(own, built.rt['width'], built.rt['height'], scenedesc.FORMATS[built.rt['format']], old, new)
        codec = rc + own[len(rc):]                       # the allocation beyond data + tag plane stays as in the capture
    if a.exp_from_codec:
        post = codec
        notes += ['expected image: NO capture has this clear colour. It is the after-pass dump of capture %s with every pixel of the old background colour %s replaced by %s through fbc.py '
                  '(decode, replace, encode with solid / raw records)' % (os.path.basename(own_cap), old.hex(), new.hex()),
                  'CAVEAT: the byte compare of `render 12` can FAIL at the edge subtiles even when every pixel is right: the GPU writes compressed records where fbc.py writes raw ones (the tags and '
                  'the later records of those tiles differ). Judge this set by the PIXEL verdict: `agxfw render 11 <id>`, `render 17 <id>` (loads /agxreplay/%s.rgba), `render 9 1`, run, `render 16`.' % a.name]
    else:
        post = post_image(cap, built)
        notes.append('expected image: after-pass dump of capture %s' % os.path.basename(cap))
    if a.clear:
        notes.append('clear colour %s' % a.clear)
    if a.viewport:
        notes.append('viewport %s' % a.viewport)
    if a.with_unreached:
        sc = scenecache.load(own_cap)
        rm = decode.decode_pass(sc, canonical=True).rolemap
        built = with_unreached(built, sc, rm)
        its = [r for r in built.regions if r.tag == 'unreached']
        notes.append('HEDGE VARIANT: the plain set plus %d opaque items of kind "unreached" (%d bytes) from the capture: ' % (len(its), sum(r.length for r in its)) +
                     '; '.join(r.how for r in its))
    paths = write_set(built, a.out, a.name, post, notes)
    if a.post_recolour and not a.exp_from_codec:
        x = make_expected(built, codec, None, 'color0')
        with open(os.path.join(a.out, a.name + '.exp.codec'), 'wb') as f:
            f.write(x.to_bytes())
        paths.append(os.path.join(a.out, a.name + '.exp.codec'))
    if a.rgba or a.exp_from_codec:
        w, h = built.rt['width'], built.rt['height']
        img, _ = fbc.decode(post, w, h, scenedesc.FORMATS[built.rt['format']])
        import zlib
        with open(os.path.join(a.out, a.name + '.rgba'), 'wb') as f:
            f.write(b'AGXRGB01' + struct.pack('<6I', 1, w, h, 0, 0x20, zlib.crc32(img) & 0xffffffff) + img)
        paths.append(os.path.join(a.out, a.name + '.rgba'))
    print('\n'.join(paths))
    return 0


if __name__ == '__main__':
    sys.exit(main())
