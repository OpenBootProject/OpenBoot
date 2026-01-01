# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""AGXEXP03 writer / reader (the format is documented in openboot/src/agx_rplfile.h): the expectation of a target too big for a verbatim copy.
Per target: the descriptor of AGXEXP02, the expected tag plane of a compressed colour target, and a crc32 table of 1 << chunk_log2 byte chunks of the post-pass image with
the dead words of the data plane read as zero (the rule of agx_exp2_dead, openboot/src/agx_rplfile.c, ported here and checked against the C code by the host tests)."""
import struct, zlib

MAGIC = b'AGXEXP03'
DESC = 0x80
MAXT, MAXRUN = 8, 4
BPP = {}
for f in (10, 12, 13, 14): BPP[f] = 1
for f in (20, 22, 23, 24, 25, 30, 32, 33, 34): BPP[f] = 2
for f in (53, 54, 55, 60, 62, 63, 64, 65, 70, 71, 72, 73, 74, 80, 81, 90, 92, 93): BPP[f] = 4
for f in (103, 104, 105, 110, 112, 113, 114, 115): BPP[f] = 8
TILE = {1: (128, 128), 2: (128, 64), 4: (64, 64), 8: (64, 32)}


def npot(v):
    p = 1
    while p < v: p <<= 1
    return p


def ilv(x, y):
    r = 0
    for i in range(16): r |= ((x >> i) & 1) << (2 * i) | ((y >> i) & 1) << (2 * i + 1)
    return r


class Layout:
    """exp2_layout: the compressed-target layout (data plane, tag plane after it); None when it does not apply (agx_exp2_check then applies no dead rule)"""
    def __init__(self, w, h, fmt, samples, length, runs):
        self.ok = False
        b = BPP.get(fmt, 0)
        if not b or samples != 1 or w < 1 or h < 1 or w > 16384 or h > 16384: return
        self.bpp = b
        tw, th = TILE[b]
        if w >= tw and h >= th:
            self.tw, self.th = tw, th
            self.aw = (w + tw - 1) // tw * tw
            data = self.aw * ((h + th - 1) // th * th) * b
        else:
            pw, ph = npot(w), npot(h)
            self.tw = self.th = min(pw, ph)
            self.aw = pw
            data = pw * ph * b
        data = (data + 127) // 128 * 128
        self.mw, self.mh = npot(max(w, 16)) // 16, npot(max(h, 16)) // 16
        self.meta = (self.mw * self.mh * 8 + 127) // 128 * 128
        self.ntx, self.nty = (w + 15) // 16, (h + 15) // 16
        if data + self.meta > length: return
        self.data = data
        for off, ln, _ in runs:
            if off == data and ln >= self.meta:
                self.ok = True
                self.tag_off = data
                return

    def tile_n(self, tags, tx, ty):
        """(base, record bytes) of tile (tx, ty); None outside the image / the tag plane"""
        if tx >= self.ntx or ty >= self.nty: return None
        b = self.bpp
        base = (((ty * 16) & ~(self.th - 1)) * self.aw + ((tx * 16) & ~(self.tw - 1)) * self.th + ilv((tx * 16) & (self.tw - 1), (ty * 16) & (self.th - 1))) * b
        mn = min(self.mw, self.mh)
        ib = 0
        while (1 << ib) < mn: ib += 1
        mk = (1 << ib) - 1
        major = tx if self.mw > self.mh else ty
        mi = ilv(tx & mk, ty & mk) + ((major & ~mk) << ib)
        if mi * 8 + 8 > len(tags): return None
        n = 0
        for k in range(8):
            tg = tags[mi * 8 + k]
            n += 0 if tg == 0 else (tg & 0x1f) + 1 if b == 1 else (tg & 0x3f) + 1 if b == 2 else tg + 1
        return base, n

    def xy(self, off):
        b = self.bpp
        gt = self.tw * self.th
        q = off // b
        row, rem = divmod(q, self.aw * self.th)
        m = rem % gt
        x, y = (rem // gt) * self.tw, row * self.th
        for i in range(16):
            x |= ((m >> (2 * i)) & 1) << i
            y |= ((m >> (2 * i + 1)) & 1) << i
        return x, y

    def live(self, tags, rs):
        """live bytes of the tile region (256 * bpp bytes) starting at rs"""
        R = 256 * self.bpp
        x, y = self.xy(rs)
        t = self.tile_n(tags, x // 16, y // 16)
        if t is None or t[0] != rs: return R
        return min((t[1] + 3) & ~3, R)


def masked(post, lay, tags, a, b):
    """crc32 of post[a:b] with the dead words of the data plane zero; returns (crc, dead words skipped)"""
    if lay is None or not lay.ok: return zlib.crc32(post[a:b]) & 0xffffffff, 0
    R = 256 * lay.bpp
    out, dead, o = bytearray(), 0, a
    dend = min(lay.data, b)
    while o < dend:
        rs = o // R * R
        hi = min(dend, rs + R)
        live = rs + lay.live(tags, rs)
        if o < live:
            lh = min(live, hi)
            out += post[o:lh]
            o = lh
        if o < hi:
            out += bytes(hi - o)
            dead += (hi - o) // 4
            o = hi
    out += post[o:b]
    return zlib.crc32(bytes(out)) & 0xffffffff, dead


def chunk_table(post, lay, log2):
    tags = post[lay.tag_off:lay.tag_off + lay.meta] if lay is not None and lay.ok else b''
    cs = 1 << log2
    tab, dead = [], 0
    for a in range(0, len(post), cs):
        c, d = masked(post, lay, tags, a, min(len(post), a + cs))
        tab.append(c)
        dead += d
    return tab, dead


def pack_exp3(targets, log2=16):
    """targets: dicts as mkset14.build_set makes them (gpu, post, w, h, fmt, samples, runs, name, flags). Returns (file bytes, info list)"""
    n = len(targets)
    pos = 0x40 + DESC * n
    blob = b''
    descs = b''
    info = []
    for t in targets:
        if t['flags']: raise ValueError('target %s: flags %d (a full pre-pass image / extra buffer) cannot be carried by AGXEXP03' % (t['name'], t['flags']))
        if len(t['post']) % 4 or len(t['runs']) > MAXRUN: raise ValueError('target %s: length / runs' % t['name'])
        lay = Layout(t['w'], t['h'], t['fmt'], t['samples'], len(t['post']), t['runs'])
        lay = lay if lay.ok else None
        tab, dead = chunk_table(t['post'], lay, log2)
        blob += b'\0' * (-(pos + len(blob)) % 16)
        toff = pos + len(blob) if lay else 0
        if lay: blob += t['post'][lay.tag_off:lay.tag_off + lay.meta]
        blob += b'\0' * (-(pos + len(blob)) % 16)
        coff = pos + len(blob)
        blob += struct.pack('<%dI' % len(tab), *tab)
        d = bytearray(DESC)
        struct.pack_into('<QIIIIIIII', d, 0, t['gpu'], len(t['post']), toff, t['w'], t['h'], t['fmt'], t['samples'], len(t['runs']), 0)
        for k, (o, l, v) in enumerate(t['runs']): struct.pack_into('<III', d, 0x28 + 12 * k, o, l, v)
        d[0x58:0x58 + 16] = t['name'].encode()[:15].ljust(16, b'\0')
        struct.pack_into('<IIIII', d, 0x68, log2, len(tab), coff, lay.meta if lay else 0, lay.tag_off if lay else 0)
        descs += bytes(d)
        info.append(dict(name=t['name'], chunks=len(tab), dead_words=dead, tag_len=lay.meta if lay else 0, layout=bool(lay)))
    body = descs + blob
    h = bytearray(0x40)
    h[0:8] = MAGIC
    struct.pack_into('<IIII', h, 8, 3, n, 0x40 + len(body), zlib.crc32(body) & 0xffffffff)
    return bytes(h) + body, info


def parse_exp3(b):
    """as the monitor parses it (agx_exp3_open): [dict(gpu, len, w, h, fmt, samples, runs, name, log2, crcs, tags, tag_pos)]; raises ValueError on a bad file"""
    if b[:8] != MAGIC or len(b) < 0x40: raise ValueError('no AGXEXP03 magic')
    ver, n, total, crc = struct.unpack_from('<IIII', b, 8)
    if ver != 3 or total != len(b) or not 1 <= n <= MAXT or zlib.crc32(b[0x40:]) & 0xffffffff != crc or struct.unpack_from('<I', b, 0x18)[0]:
        raise ValueError('bad AGXEXP03 header / crc')
    out = []
    for i in range(n):
        d = b[0x40 + DESC * i:0x40 + DESC * (i + 1)]
        gpu, ln, toff, w, h, fmt, smp, nrun, fl = struct.unpack_from('<QIIIIIIII', d, 0)
        log2, nch, coff, tlen, tpos = struct.unpack_from('<IIIII', d, 0x68)
        if fl or nrun > MAXRUN or not 12 <= log2 <= 24 or nch != -(-ln // (1 << log2)) or coff + 4 * nch > len(b): raise ValueError('bad descriptor %d' % i)
        runs = [struct.unpack_from('<III', d, 0x28 + 12 * k) for k in range(nrun)]
        tags = b[toff:toff + tlen] if tlen else b''
        if tlen:
            lay = Layout(w, h, fmt, smp, ln, runs)
            if not lay.ok or lay.tag_off != tpos or lay.meta != tlen or toff + tlen > len(b): raise ValueError('tag plane does not match the layout')
        out.append(dict(gpu=gpu, len=ln, w=w, h=h, fmt=fmt, samples=smp, runs=runs, name=d[0x58:0x68].rstrip(b'\0').decode(), log2=log2,
                        crcs=list(struct.unpack_from('<%dI' % nch, b, coff)), tags=tags, tag_pos=tpos))
    return out
