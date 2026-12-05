#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Reader / writer for the render replay container (AGXRPL01), its expectation (AGXEXP02), the .crc sidecar, the .txt listing and the monitor's set table.

Authoritative readers: win/gpu/agxkmd/core/agx_render_replay.{c,h} (container, relocation), openboot/src/agx_rplfile.{c,h} (expectation, sidecar, set table).
Writers it reproduces byte for byte: tools/agxcap/gen_replay.py pack() (container), tools/agxtri/mkset14.py pack_exp() (expectation; mkset12/13 write the
same bytes for flags 0), mkset12-14 (sidecar, listing header). See CONTAINER.md.  Python 3 standard library only.
"""
import re
import struct
import zlib

MAGIC = b'AGXRPL01'
HDR, SEG_BYTES, REL_BYTES = 0x40, 32, 24
REC_SEG = 0xffffffff
K_DATA, K_ZERO, K_RT, K_HEAP, K_GAP = 0, 1, 2, 3, 4
R_Q64, R_ESL, R_U32, R_SH4, R_VDM6, R_SHDR, R_JMP = 0, 1, 2, 3, 4, 5, 6
KNAMES = ('q64', 'esl', 'u32', 'sh4', 'vdm6', 'shdr', 'jmp')
SH4_MASK = (1 << 40) - 1
PIN_LOW = 0x10000
M64 = (1 << 64) - 1
JMP_POS = (7, 12, 13, 14, 17, 19, 21, 22, 23, 8, 9, 10, 11, 28, 32, 33, 34, 35, 36, 48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58,
           62, 63, 64, 65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 78)
# bytes the site occupies (agx_rpl_open: wd)
SITE_WIDTH = {R_Q64: 8, R_ESL: 16, R_U32: 4, R_SH4: 8, R_VDM6: 8, R_SHDR: 10, R_JMP: 10}
RPLF_MAX = 0x100000       # agx_rplfile.h AGX_RPLF_MAX
EXP_MAX = 0x50000         # AGX_EXP_MAX
MAXSEG = 40               # AGX_RPL_MAXSEG (agx_render.h)
MAXT, MAXRUN, DESC = 8, 4, 0x80
F_PREIMG, F_EXTRA = 1, 2


class FormatError(ValueError):
    pass


# ---------------------------------------------------------------- relocation kinds: get(buf, off) -> VA, put(buf, off, VA)
def _u32(b, o): return struct.unpack_from('<I', b, o)[0]
def _u64(b, o): return struct.unpack_from('<Q', b, o)[0]


def q64_get(b, o): return _u64(b, o)
def q64_put(b, o, va): struct.pack_into('<Q', b, o, va & M64)
def u32_get(b, o): return _u32(b, o)
def u32_put(b, o, va):
    if not 0 <= va < 1 << 32: raise FormatError('u32 site overflow')
    struct.pack_into('<I', b, o, va)


def esl_half_get(b, o):
    """half of an ESL pair: two LoadImmediate32 halves {op, b1, b2, b3, data le32}; agx_render_replay.c esl_half_get"""
    d = _u32(b, o + 4)
    return (b[o + 1] & 0x7f) | ((d >> 1) & 0xf) << 7 | ((d >> 10) & 3) << 11 | ((d >> 16) & 0xfff) << 13 | (b[o + 3] >> 1) << 25


def esl_half_put(b, o, v):
    b[o + 1] = 0x80 | (v & 0x7f)
    b[o + 3] = (v >> 24) & 0xfe
    struct.pack_into('<I', b, o + 4, ((v >> 7) & 0xf) << 1 | ((v >> 11) & 3) << 10 | ((v >> 13) & 0xfff) << 16)


def esl_get(b, o): return esl_half_get(b, o) | esl_half_get(b, o + 8) << 32
def esl_put(b, o, va):
    esl_half_put(b, o, va & 0xffffffff)
    esl_half_put(b, o + 8, va >> 32)


def sh4_get(b, o): return (_u64(b, o) & SH4_MASK) << 4
def sh4_put(b, o, va): struct.pack_into('<Q', b, o, (_u64(b, o) & ~SH4_MASK & M64) | (va >> 4) & SH4_MASK)


def vdm6_get(b, o): return (1 << 40) + ((_u32(b, o + 4) & 0x0fffffff) << 6)
def vdm6_put(b, o, va): struct.pack_into('<I', b, o + 4, (_u32(b, o + 4) & 0xf0000000) | (((va - (1 << 40)) >> 6) & 0x0fffffff))


def shdr_get(b, o): return (b[o] & 0xc0) | b[o + 1] << 8 | _u32(b, o + 6) << 16
def shdr_put(b, o, va):
    b[o] = (b[o] & 0x3f) | (va & 0xc0)
    b[o + 1] = (va >> 8) & 0xff
    struct.pack_into('<I', b, o + 6, (va >> 16) & 0xffffffff)


def jmp_get(b, o):
    va = 0
    for i, p in enumerate(JMP_POS): va |= ((b[o + (p >> 3)] >> (p & 7)) & 1) << (i + 1)
    return va


def jmp_put(b, o, va):
    for i, p in enumerate(JMP_POS):
        m = 1 << (p & 7)
        b[o + (p >> 3)] = (b[o + (p >> 3)] | m) if (va >> (i + 1)) & 1 else (b[o + (p >> 3)] & ~m & 0xff)


GET = {R_Q64: q64_get, R_ESL: esl_get, R_U32: u32_get, R_SH4: sh4_get, R_VDM6: vdm6_get, R_SHDR: shdr_get, R_JMP: jmp_get}
PUT = {R_Q64: q64_put, R_ESL: esl_put, R_U32: u32_put, R_SH4: sh4_put, R_VDM6: vdm6_put, R_SHDR: shdr_put, R_JMP: jmp_put}


def esl_pairs(buf):
    """(offset, va) of every ESL absolute-VA pair at 4-aligned offsets (tools/agxcap/extract_render.py esl_pairs; used for the listing's unresolved pairs)"""
    out = []
    for o in range(0, len(buf) - 15, 4):
        a, b = buf[o:o + 8], buf[o + 8:o + 16]
        if a[0] & 0xf != 0xc or b[0] & 0xf != 0xc or not (a[1] & 0x80 and b[1] & 0x80): continue
        if ((b[0] >> 4) | (b[2] >> 6) << 4) != ((a[0] >> 4) | (a[2] >> 6) << 4) + 1: continue
        if (a[2] & 0x3f) != 2 or (b[2] & 0x3f) != 2 or a[3] & 1 or b[3] & 1: continue
        out.append((o, esl_get(buf, o)))
    return out


# ---------------------------------------------------------------- model
class Segment:
    """One GPU allocation. `off` of relocation sites is relative to the segment (data_start + offset inside body).
    body = the stored bytes (data_len of them) located at data_start inside the mapped `size`; no body = zero fill / render target / gap.
    full / why are NOT in the container: the .txt listing carries them (provenance), None when unknown."""
    def __init__(self, gpu, size, kind=K_DATA, call=0, data_start=0, body=b'', full=None, why='', data_off=0):
        self.gpu, self.size, self.kind, self.call, self.data_start = gpu, size, kind, call, data_start
        self.body = bytes(body)
        self.full, self.why = full, why
        self.data_off = data_off      # file offset as read (informational: the writer places bodies itself)

    def __eq__(self, o):
        return isinstance(o, Segment) and (self.gpu, self.size, self.kind, self.call, self.data_start, self.body) == (o.gpu, o.size, o.kind, o.call, o.data_start, o.body)
    __hash__ = None

    def __repr__(self):
        return 'Segment(gpu=%#x, size=%#x, kind=%d, call=%d, start=%#x, len=%#x)' % (self.gpu, self.size, self.kind, self.call, self.data_start, len(self.body))

    def contains(self, va): return self.gpu <= va < self.gpu + self.size


class Reloc:
    """seg = segment index or -1 (user block); off = offset inside the segment / user block; pad = the u32 at +12 of the record (always 0 in the files)"""
    def __init__(self, seg, off, kind, target, pad=0):
        self.seg, self.off, self.kind, self.target, self.pad = seg, off, kind, target, pad

    def __eq__(self, o):
        return isinstance(o, Reloc) and (self.seg, self.off, self.kind, self.target, self.pad) == (o.seg, o.off, o.kind, o.target, o.pad)
    __hash__ = None

    def __repr__(self):
        return 'Reloc(seg=%d, off=%#x, %s, target=%#x)' % (self.seg, self.off, KNAMES[self.kind], self.target)


class Stats:
    def __init__(self): self.copied = self.zeroed = self.relocs = self.unresolved = self.bad = self.zero = 0; self.bad_first = None


class Container:
    def __init__(self, rec=b'', segments=None, relocs=None, flags=0, version=1, reserved=bytes(0x14)):
        self.version, self.flags, self.reserved = version, flags, bytes(reserved)   # reserved = header bytes 0x2c..0x3f
        self.rec = bytes(rec)
        self.segments = list(segments or [])
        self.relocs = list(relocs or [])

    # -- reading
    @classmethod
    def from_bytes(cls, b, strict=True):
        b = bytes(b)
        if len(b) < HDR or b[:8] != MAGIC: raise FormatError('no AGXRPL01 magic')
        ver, flags, nseg, nrel, rec_off, rec_len, seg_off, rel_off, total, _z = struct.unpack_from('<10I', b, 8)
        if ver != 1 or total != len(b) or nseg > 4096 or nrel > 65536 or rec_len > 0x10000: raise FormatError('bad header')
        if seg_off + nseg * SEG_BYTES > len(b) or rel_off + nrel * REL_BYTES > len(b) or rec_off + rec_len > len(b): raise FormatError('table out of bounds')
        c = cls(b[rec_off:rec_off + rec_len], flags=flags, version=ver, reserved=b[0x2c:0x40])
        for i in range(nseg):
            gpu, size, doff, dlen, dstart, kind, call = struct.unpack_from('<QIIIIII', b, seg_off + SEG_BYTES * i)
            if dlen and (doff < HDR or doff + dlen > len(b)): raise FormatError('segment %d data out of bounds' % i)
            c.segments.append(Segment(gpu, size, kind, call, dstart, b[doff:doff + dlen] if dlen else b'', data_off=doff))
        for i in range(nrel):
            seg, off, kind, pad, target = struct.unpack_from('<IIIIQ', b, rel_off + REL_BYTES * i)
            c.relocs.append(Reloc(-1 if seg == REC_SEG else seg, off, kind, target, pad))
        c.validate()
        if strict and c.to_bytes() != b: raise FormatError('not in the canonical gen_replay.py layout (merged / appended container?)')
        return c

    @classmethod
    def read(cls, path, strict=True):
        with open(path, 'rb') as f: return cls.from_bytes(f.read(), strict)

    # -- checks, as agx_rpl_open
    def validate(self):
        for i, s in enumerate(self.segments):
            if s.size == 0 or s.size & 0xfff or s.gpu & 0xfff or s.kind > K_GAP: raise FormatError('segment %d: size / alignment / kind' % i)
            if s.data_start + len(s.body) > s.size: raise FormatError('segment %d: data beyond the mapped size' % i)
        for i, x in enumerate(self.relocs):
            if x.kind > R_JMP or (x.seg != -1 and not 0 <= x.seg < len(self.segments)): raise FormatError('site %d: kind / segment' % i)
            wd = SITE_WIDTH[x.kind]
            if x.seg == -1: lim = len(self.rec)
            else:
                s = self.segments[x.seg]
                if x.off < s.data_start or x.off - s.data_start >= len(s.body): raise FormatError('site %d lies outside the stored data' % i)
                lim = s.data_start + len(s.body)
            if x.off + wd > lim: raise FormatError('site %d runs past the data' % i)

    # -- writing (gen_replay.py pack(): header, segment table, relocation table, user block, pad to 4 KiB, bodies each padded to 16)
    def to_bytes(self):
        nseg, nrel = len(self.segments), len(self.relocs)
        seg_off = HDR
        rel_off = seg_off + SEG_BYTES * nseg
        rec_off = rel_off + REL_BYTES * nrel
        pos = (rec_off + len(self.rec) + 0xfff) & ~0xfff
        entries, blob = [], b''
        for s in self.segments:
            if s.body:
                entries.append((pos + len(blob), len(s.body)))
                blob += s.body
                blob += b'\0' * (-len(blob) % 16)
            else: entries.append((0, 0))
        out = bytearray(HDR)
        out[0:8] = MAGIC
        struct.pack_into('<10I', out, 8, self.version, self.flags, nseg, nrel, rec_off, len(self.rec), seg_off, rel_off, pos + len(blob), 0)
        out[0x2c:0x40] = self.reserved
        for s, (do, dl) in zip(self.segments, entries):
            out += struct.pack('<QIIIIII', s.gpu, s.size, do, dl, s.data_start, s.kind, s.call)
        for x in self.relocs:
            out += struct.pack('<IIIIQ', REC_SEG if x.seg < 0 else x.seg, x.off, x.kind, x.pad, x.target)
        out += self.rec
        out += b'\0' * (pos - len(out))
        out += blob
        return bytes(out)

    def write(self, path):
        with open(path, 'wb') as f: f.write(self.to_bytes())

    def crc(self): return crc32(self.to_bytes())

    # -- sites
    def seg_of(self, va):
        """index of the first segment whose mapped extent holds va (agx_render_replay.c seg_of), or None"""
        for i, s in enumerate(self.segments):
            if s.contains(va): return i
        return None

    def site_buf(self, x):
        """(bytes object, offset) of a site"""
        if x.seg < 0: return self.rec, x.off
        s = self.segments[x.seg]
        return s.body, x.off - s.data_start

    def site_va(self, x):
        b, o = self.site_buf(x)
        return GET[x.kind](b, o)

    # -- relocation, as the monitor (agx_rpl_plan / agx_rpl_apply)
    def plan(self, base_lo=0, base_hi=0):
        """destination VA per segment (agx_rpl_plan). Low class (gpu < 4 GiB) moves to base_lo, the others to base_hi, each by ONE constant (distances between
        segments stay); base 0 = identity of that class; pinned: gpu < 0x10000 and the code heap at 2^40."""
        def pinned(s): return (s.kind == K_HEAP and s.gpu == 1 << 40) or s.gpu < PIN_LOW
        lo = [None, None]
        for s in self.segments:
            c = int(s.gpu >= 1 << 32)
            if not pinned(s) and (lo[c] is None or s.gpu < lo[c]): lo[c] = s.gpu
        base, dst = (base_lo, base_hi), []
        for s in self.segments:
            c = int(s.gpu >= 1 << 32)
            if base[c] == 0 or pinned(s): dst.append(s.gpu)
            else:
                if (base[c] - lo[c]) & 0x3fff: raise FormatError('base not 16 KiB aligned relative to the lowest segment')
                d = s.gpu - lo[c] + base[c]
                if not c and d + s.size > 1 << 32: raise FormatError('low class beyond 4 GiB')
                dst.append(d)
        return dst

    def apply_relocation(self, addr_map):
        """addr_map: destination VA of every segment (the list agx_rpl_plan fills). Returns (new Container with segment VAs, bodies, user block and site targets
        moved, Stats). Semantics of agx_rpl_apply: a site whose target is in no segment is counted and left; an all-zero site stays zero; a site that does not decode to
        its target or whose new VA violates the kind's constraint is refused (stats.bad, left unchanged)."""
        if len(addr_map) != len(self.segments): raise ValueError('addr_map needs one VA per segment')
        st = Stats()
        bodies = [bytearray(s.body) for s in self.segments]
        rec = bytearray(self.rec)
        st.copied = sum(1 for s in self.segments if s.body)
        st.zeroed = sum(s.size for s in self.segments)
        newrels = []
        for i, x in enumerate(self.relocs):
            nx = Reloc(x.seg, x.off, x.kind, x.target, x.pad)
            newrels.append(nx)
            t = self.seg_of(x.target)
            if t is None: st.unresolved += 1; continue
            nv = addr_map[t] + (x.target - self.segments[t].gpu)
            buf, o = (rec, x.off) if x.seg < 0 else (bodies[x.seg], x.off - self.segments[x.seg].data_start)
            if (_u32(buf, o) == 0 and x.target & 0xffffffff) if x.kind == R_U32 else _u64(buf, o) == 0: st.zero += 1; continue
            ok = True
            if x.kind == R_Q64: q64_put(buf, o, _u64(buf, o) - x.target + nv)
            elif x.kind == R_ESL:
                ok = esl_get(buf, o) == x.target
                if ok: esl_put(buf, o, nv)
            elif x.kind == R_SH4:
                ok = sh4_get(buf, o) == x.target and not (nv & 0xf) and not nv >> 44
                if ok: sh4_put(buf, o, nv)
            elif x.kind == R_VDM6:
                ok = vdm6_get(buf, o) == x.target and not (nv & 0x3f) and (1 << 40) <= nv < (1 << 40) + (1 << 34)
                if ok: vdm6_put(buf, o, nv)
            elif x.kind == R_SHDR:
                ok = shdr_get(buf, o) == x.target and not (nv & 0x3f) and not nv >> 48
                if ok: shdr_put(buf, o, nv)
            elif x.kind == R_JMP:
                ok = jmp_get(buf, o) == x.target and not (nv & 1) and not nv >> 48
                if ok: jmp_put(buf, o, nv)
            else:
                nw = _u32(buf, o) - x.target + nv
                ok = 0 <= nw <= 0xffffffff
                if ok: struct.pack_into('<I', buf, o, nw)
            if not ok:
                if st.bad == 0: st.bad_first = i
                st.bad += 1
                continue
            nx.target = nv
            st.relocs += 1
        segs = [Segment(addr_map[i], s.size, s.kind, s.call, s.data_start, bytes(bodies[i]), s.full, s.why, s.data_off) for i, s in enumerate(self.segments)]
        return Container(bytes(rec), segs, newrels, self.flags, self.version, self.reserved), st

    def rebase(self, base_lo=0, base_hi=0):
        """what `agxfw render` does with RPL base_lo / base_hi: plan + apply. Raises FormatError when a site is refused."""
        c, st = self.apply_relocation(self.plan(base_lo, base_hi))
        if st.bad: raise FormatError('%d relocation site(s) refused (first: %d)' % (st.bad, st.bad_first))
        return c

    def normalize(self, base_lo=0x1000000, base_hi=0x10020000000):
        """canonical form for 'equal after address rebasing': segments sorted by captured VA, each non-pinned segment re-placed back to back in 64 KiB steps from a
        fixed base per class (low class from base_lo, the rest from base_hi, the pin rules of plan() kept: gpu < 0x10000 and the code heap at 2^40 stay), all sites
        relocated; a nested tuple that ignores what is not placement-independent content: data_off, capture call numbers, reserved bytes, full / why."""
        order = sorted(range(len(self.segments)), key=lambda i: (self.segments[i].gpu, i))
        cur, dst = {0: base_lo, 1: base_hi}, {}
        for i in order:
            s = self.segments[i]
            c = int(s.gpu >= 1 << 32)
            if (s.kind == K_HEAP and s.gpu == 1 << 40) or s.gpu < PIN_LOW: dst[i] = s.gpu
            else:
                dst[i] = cur[c]
                cur[c] += (s.size + 0xffff) & ~0xffff
        c, st = self.apply_relocation([dst[i] for i in range(len(self.segments))])
        if st.bad: raise FormatError('normalize: %d site(s) refused' % st.bad)
        pos = {i: k for k, i in enumerate(order)}
        segs = tuple((c.segments[i].gpu, c.segments[i].size, c.segments[i].kind, c.segments[i].data_start, c.segments[i].body) for i in order)
        rels = tuple(sorted(((pos[x.seg] if x.seg >= 0 else -1), x.off, x.kind, x.target) for x in c.relocs))
        return (c.version, c.flags, c.rec, segs, rels)

    # -- .txt listing (gen_replay.py listing(), same text; provenance header lines and segment full / why come from the caller)
    def listing(self, scene, header=()):
        L = list(header)
        L += ['replay container of %s (macOS 27.3 capture)' % scene, '%d segments, %d relocation sites, user block %d bytes' % (len(self.segments), len(self.relocs), len(self.rec)), '',
              'segments (kind: 0 data, 1 zero fill, 2 render target, 3 code heap, 4 gap):', '  gpu va          mapped   full     data_start data_len kind call why']
        for s in self.segments:
            L.append('  %-15x %-8x %-8x %-10x %-8x %-4d %-4d %s' % (s.gpu, s.size, s.size if s.full is None else s.full, s.data_start, len(s.body), s.kind, s.call, s.why))
        L += ['', 'relocation sites (seg -1 = user block): seg offset kind target(segment+off)']
        for x in self.relocs:
            ti = self.seg_of(x.target)
            L.append('  %-3d %05x %-4s %x -> seg%d+%x' % (x.seg, x.off, KNAMES[x.kind], x.target, ti, x.target - self.segments[ti].gpu))
        L += ['', 'ESL address pairs that point at no captured segment (left as is; they name GPU-only memory or allocations without a CPU mapping):']
        for si, s in enumerate(self.segments):
            if s.body and s.kind != K_HEAP:
                for o, va in esl_pairs(s.body):
                    if self.seg_of(va) is None: L.append('  seg%d+%x -> %x' % (si, s.data_start + o, va))
        return '\n'.join(L) + '\n'

    def c_array(self):
        """the --c-out file of gen_replay.py (AGX_REPLAY_C=<file> links it into the monitor as the container of `render 9` / `render 10`)"""
        return c_array(self.to_bytes())


def c_array(blob):
    out = ['/* generated by tools/agxcap/gen_replay.py from a macOS 27.3 capture; replay data for the same machine, not part of win/, not committed */',
           '#include <stdint.h>', '#include <stddef.h>', 'static const uint8_t blob[] = {']
    for i in range(0, len(blob), 16): out.append('    ' + ','.join('0x%02x' % b for b in blob[i:i + 16]) + ',')
    out += ['};', 'const void *agx_replay_data(size_t *len) { *len = sizeof blob; return blob; }', '']
    return '\n'.join(out)


def parse_listing(text):
    """split a .txt written by mkset12-14 + listing(): (header lines, scene path, [(full, why)] per segment, [(seg, off, kind name, target, tseg, toff)])"""
    L = text.split('\n')
    k = next(i for i, l in enumerate(L) if l.startswith('replay container of '))
    scene = re.match(r'replay container of (.*) \(macOS 27.3 capture\)$', L[k]).group(1)
    i = L.index('  gpu va          mapped   full     data_start data_len kind call why', k) + 1
    metas = []
    while L[i].strip():
        p = L[i].split(None, 7)       # gpu mapped full start len kind call why (why may be empty)
        metas.append((int(p[2], 16), p[7] if len(p) > 7 else ''))
        i += 1
    i = next(j for j in range(i, len(L)) if L[j].startswith('relocation sites')) + 1
    sites = []
    while L[i].strip():
        m = re.match(r'\s*(-?\d+)\s+([0-9a-f]+)\s+(\w+)\s+([0-9a-f]+) -> seg(\d+)\+([0-9a-f]+)$', L[i])
        sites.append((int(m.group(1)), int(m.group(2), 16), m.group(3), int(m.group(4), 16), int(m.group(5)), int(m.group(6), 16)))
        i += 1
    return L[:k], scene, metas, sites


# ---------------------------------------------------------------- crc sidecar
def crc32(b): return zlib.crc32(b) & 0xffffffff
def crc_text(blob): return '%08x\n' % crc32(blob)       # the .crc file: 8 lowercase hex digits and a newline; agx_rplf_parse_crc reads the first 8 digits, the file may be 8..16 bytes
def parse_crc(txt):
    if len(txt) < 8 or not re.match(rb'[0-9a-fA-F]{8}', bytes(txt[:8])): raise FormatError('crc sidecar: not 8 hex digits')
    return int(bytes(txt[:8]), 16)


# ---------------------------------------------------------------- expectation (.exp, AGXEXP02)
def pre_image(n, runs):
    b = bytearray(n)
    for o, l, v in runs: b[o:o + l] = bytes([v]) * l
    return bytes(b)


class Target:
    """one compared range: gpu = captured VA; post = macOS post-pass bytes; runs = pre-pass bytes as up to 4 {off, len, byte} runs over zero, or flags & F_PREIMG and
    pre = the full pre-pass image; flags & F_EXTRA = extra verdict buffer (no render target; w = h = fmt = 0)."""
    def __init__(self, gpu, post, w=0, h=0, fmt=0, samples=1, runs=(), flags=0, name='', pre=None):
        self.gpu, self.post, self.w, self.h, self.fmt, self.samples = gpu, bytes(post), w, h, fmt, samples
        self.runs, self.flags, self.name = [tuple(r) for r in runs], flags, name
        self.pre = None if pre is None else bytes(pre)

    def pre_image(self):
        return self.pre if self.flags & F_PREIMG else pre_image(len(self.post), self.runs)

    def __eq__(self, o):
        return isinstance(o, Target) and self.__dict__ == o.__dict__
    __hash__ = None


class Expected:
    def __init__(self, targets=(), version=2):
        self.targets, self.version = list(targets), version

    @classmethod
    def from_bytes(cls, b, strict=True):
        """as agx_exp2_open + the byte-exact check (strict)"""
        b = bytes(b)
        if len(b) < 0x40 or b[:8] != b'AGXEXP02': raise FormatError('no AGXEXP02 magic')
        ver, n, total, crc = struct.unpack_from('<IIII', b, 8)
        if ver != 2 or total != len(b) or not 1 <= n <= MAXT or crc32(b[0x40:]) != crc: raise FormatError('bad AGXEXP02 header / crc')
        out = []
        for i in range(n):
            d = b[0x40 + DESC * i:0x40 + DESC * (i + 1)]
            gpu, ln, off, w, h, fmt, smp, nrun, fl = struct.unpack_from('<QIIIIIIII', d, 0)
            if nrun > MAXRUN or off + ln > len(b): raise FormatError('target %d: runs / bounds' % i)
            runs = [struct.unpack_from('<III', d, 0x28 + 12 * k) for k in range(nrun)]
            pr = _u32(d, 0x68)
            pre = None
            if fl & F_PREIMG:
                if nrun or pr < 0x40 + DESC * n or pr + ln > len(b): raise FormatError('target %d: pre-pass image bounds' % i)
                pre = b[pr:pr + ln]
            out.append(Target(gpu, b[off:off + ln], w, h, fmt, smp, runs, fl, d[0x58:0x68].rstrip(b'\0').decode(), pre))
        e = cls(out, ver)
        if strict and e.to_bytes() != b: raise FormatError('AGXEXP02 not in the canonical mkset14.py layout')
        return e

    @classmethod
    def read(cls, path, strict=True):
        with open(path, 'rb') as f: return cls.from_bytes(f.read(), strict)

    def to_bytes(self):
        """mkset14.py pack_exp: header 0x40, n descriptors of 0x80, then every post image (each 16-aligned), then the full pre-pass images (16-aligned); the file crc covers 0x40.."""
        n = len(self.targets)
        if not 1 <= n <= MAXT: raise FormatError('1..%d targets' % MAXT)
        pos = 0x40 + DESC * n
        blob, offs = b'', []
        for t in self.targets:
            blob += b'\0' * (-(pos + len(blob)) % 16)
            offs.append([pos + len(blob), 0])
            blob += t.post
        for i, t in enumerate(self.targets):
            if t.flags & F_PREIMG:
                if t.pre is None or len(t.pre) != len(t.post) or t.runs: raise FormatError('F_PREIMG: pre image of len bytes and no runs')
                blob += b'\0' * (-(pos + len(blob)) % 16)
                offs[i][1] = pos + len(blob)
                blob += t.pre
        descs = b''
        for t, (po, pr) in zip(self.targets, offs):
            if len(t.runs) > MAXRUN: raise FormatError('at most %d runs' % MAXRUN)
            d = bytearray(DESC)
            struct.pack_into('<QIIIIIIII', d, 0, t.gpu, len(t.post), po, t.w, t.h, t.fmt, t.samples, len(t.runs), t.flags)
            for k, (o, l, v) in enumerate(t.runs): struct.pack_into('<III', d, 0x28 + 12 * k, o, l, v)
            d[0x58:0x58 + 16] = t.name.encode()[:15].ljust(16, b'\0')
            struct.pack_into('<I', d, 0x68, pr)
            descs += bytes(d)
        body = descs + blob
        h = bytearray(0x40)
        h[0:8] = b'AGXEXP02'
        struct.pack_into('<IIII', h, 8, 2, n, 0x40 + len(body), crc32(body))
        return bytes(h) + body

    def write(self, path):
        with open(path, 'wb') as f: f.write(self.to_bytes())


# ---------------------------------------------------------------- the monitor's set table (the only place an id exists)
def parse_set_table(c_source):
    """{name: id} from openboot/src/agx_rplfile.c: ids 1..5 the single containers (names[]), 6..8 sets3[] (tri, tri2, trifs), 9.. the S1("name") rows of sets1[] in order"""
    m = re.search(r'names\[\]\s*=\s*\{(.*?)\};', c_source, re.S)
    names = re.findall(r'"([^"]+)"', m.group(1))
    sets3 = re.search(r'sets3\[\]\s*=\s*\{(.*?)\n\};', c_source, re.S).group(1)
    names += re.findall(r'^\s*\{"(\w+)"', sets3, re.M)
    body = c_source[c_source.index('static const char sets1[]'):]
    body = body[:body.index('#undef S1')]
    names += re.findall(r'^\s*S1\("(\w+)"\)', body, re.M)
    return {n: i + 1 for i, n in enumerate(names)}


def set_table_row(name):
    """the line to append to sets1[] in openboot/src/agx_rplfile.c (before `#undef S1`), in the existing style"""
    if not re.fullmatch(r'\w+', name): raise ValueError('set name: [A-Za-z0-9_]+')
    return '    S1("%s")' % name


def append_set_row(c_source, name):
    """c_source of agx_rplfile.c with S1("name") appended as the last row of sets1[] (the former last row loses its ';'); the new set gets the next id"""
    if name in parse_set_table(c_source): raise ValueError('set %s already in the table' % name)
    i = c_source.index('#undef S1')
    head = c_source[:i].rstrip()
    if not head.endswith(';'): raise FormatError('sets1[] does not end with ;')
    return head[:-1] + '\n' + set_table_row(name) + ';\n' + c_source[i:]


def index_row_id(text, name):
    m = re.search(r'^id (\d+) %s ' % re.escape(name), text, re.M)
    return int(m.group(1)) if m else None


# ---------------------------------------------------------------- CLI
KIND_NAMES = ('data', 'zero', 'rt', 'heap', 'gap')


def info(path, strict=False):
    """text lines: header counts, segment table, relocation sites by kind and by target segment"""
    c = Container.read(path, strict)
    out = ['%s: version %d flags %#x, %d segments, %d relocation sites, user block %d bytes' % (path, c.version, c.flags, len(c.segments), len(c.relocs), len(c.rec))]
    for i, s in enumerate(c.segments):
        n = sum(1 for r in c.relocs if r.seg == i)
        out.append('  seg %-2d %#014x size %#8x %-4s call %-3d body %#7x at +%#x, %d sites' % (i, s.gpu, s.size, KIND_NAMES[s.kind], s.call, len(s.body), s.data_start, n))
    out.append('  user block: %d sites' % sum(1 for r in c.relocs if r.seg == -1))
    kinds = {}
    for r in c.relocs:
        kinds[KNAMES[r.kind]] = kinds.get(KNAMES[r.kind], 0) + 1
    out.append('  sites by kind: ' + ', '.join('%s %d' % kv for kv in sorted(kinds.items())))
    return out


def main(argv=None):
    import sys
    argv = sys.argv[1:] if argv is None else list(argv)
    if len(argv) < 2 or argv[0] != 'info':
        print('usage: container.py info <file.rpl>...')
        return 2
    rc = 0
    for p in argv[1:]:
        try:
            print('\n'.join(info(p)))
        except (OSError, FormatError) as e:
            print('%s: %s' % (p, e), file=sys.stderr)
            rc = 1
    return rc


if __name__ == '__main__':
    import sys
    sys.exit(main())
