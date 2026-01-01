#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen reachability: which byte ranges of a pass image (or of a replay container) does a pointer of the pass reach.

    closure(space, ptrs, scan=None) -> Reach           follow every pointer from the typed content (user block, stream, PPP records, descriptors, ESL blocks) into the device allocations
    built_space(built, pi) -> (Space, ptrs, scan)       a built pass (pack.PoolImage): its own pointers, exactly as the encoder produced them (typed address fields incl. the 32-bit words of the
                                                         per-draw record, header and trailer; relocation sites of the opaque items)
    capture_space(scene, rolemap, am, img) -> ...       the capture: encode_pass sites + the relocation forms found by value inside the reached constants / ETAB runs
    container_reach(container) -> Reach                 the same on a container (relocation records only: q64 esl u32 sh4 vdm6 shdr jmp)
    dangling(...)                                       pointers whose target is not content of the right kind (a shader-load pointer not on a code record header, an ESL program pointer not
                                                         on an ESL block, a pointer into a device allocation at a byte that holds nothing)

Extent of a target in a device allocation (the model, one rule per allocation kind):
  USC_HEAP / ETAB   a chain record: u16 size at the record start (every record starts on a 0x40 unit; the capture's chain is contiguous, a built image keeps the donor's offsets and leaves gaps
                    that the walker steps over); the whole record [start, start + size).  A target inside a record reaches that record.
  CONST_TABLE       from the target to the end of its maximal run of non-zero 0x40-byte units (a pointer at the start of a buffer reaches the run; bytes of the run before the pointer are not reached)
  VA0               the whole table (a hardware state table indexed by slot: every unit is live as soon as one entry is named)
  PIPE_HEAP, DRVPOOL58   the whole allocation
  device prefixes   the leading records of the USC heap (0x26c0) and the ETAB (0x140) are the driver's own bring-up content: reached without a pointer.  A capture of another prefix variant
                    (blobstore: r3_rt_frag) gives its own length.
Everything outside the device allocations (typed pools, render targets) is not tracked: the typed objects are compared field by field.
"""
import collections
import struct

try:
    from . import container as C, layout as L
except ImportError:
    import container as C
    import layout as L

DEVICE = (L.USC_HEAP, L.ETAB, L.CONST_TABLE, L.PIPE_HEAP, L.DRVPOOL58, L.VA0)
USC_PREFIX = 0x26c0
ETAB_PREFIX = 0x140
UNIT = 0x40
# pointer forms whose target must be the start of a code record of the USC heap / of an ESL block
CODE_FORMS = ('shdr', 'jmp')
ESL_PROGRAM_FIELDS = ('background_args_va', 'eot_a_va', 'eot_b_va', 'partial_background_va', 'partial_eot_a_va', 'partial_eot_b_va', 'shader')
# memory that the hardware / the driver fills at run time or that a pass only names: a pointer into it needs no content in the image
RUNTIME_ROLES = (L.CTXSW, 'RT_COLOR0', 'RT_COLOR1', 'RT_COLOR2', 'RT_COLOR3', 'RT_DEPTH', 'RT_STENCIL', 'RT_MS0', 'RT_MS1', L.VIS, L.DRVPOOL58)

Ptr = collections.namedtuple('Ptr', 'src_role src_off form field dst_role dst_off')
Dangling = collections.namedtuple('Dangling', 'ptr why')


def u16(b, o):
    return struct.unpack_from('<H', b, o)[0]


def merge(iv):
    out = []
    for lo, hi in sorted(iv):
        if out and lo <= out[-1][1]:
            out[-1] = (out[-1][0], max(out[-1][1], hi))
        else:
            out.append((lo, hi))
    return out


def inside(iv, o):
    """True when offset o lies in the merged interval list iv"""
    for lo, hi in iv:
        if lo <= o < hi:
            return True
        if lo > o:
            break
    return False


def runs_nz(b, unit=UNIT):
    out, start = [], None
    for o in range(0, len(b), unit):
        nz = any(b[o:o + unit])
        if nz and start is None:
            start = o
        elif not nz and start is not None:
            out.append((start, o))
            start = None
    if start is not None:
        out.append((start, len(b)))
    return out


def records(b, written=None):
    """[(start, size)] of the records of a heap image.  The chain is followed from 0; where the size word is zero / not a multiple of 0x40 / leaves the image (an unreached record the built image does not
    hold, or the end), the walker steps to the next 0x40 unit that holds a plausible size word and goes on"""
    out, o, n = [], 0, len(b)
    while o + 2 <= n:
        sz = u16(b, o)
        ok = sz != 0 and sz % UNIT == 0 and o + sz <= n and (written is None or written[o])
        if ok:
            out.append((o, sz))
            o += sz
        else:
            o += UNIT
    return out


class Space(object):
    """mem {role: bytes of the allocation}; written {role: bytes 0/1 or None}; always [(role, lo, hi)] device prefixes; known {role: [(lo, hi, kind)]} typed items of a built image (for the right-item checks)"""
    def __init__(self):
        self.mem, self.written, self.always, self.starts_cache = {}, {}, [], {}
        self.blob_starts = {}
        self.esl_roles = set()
        self.cuts = collections.defaultdict(list)          # role -> offsets where a run of non-zero units ends although the next unit is non-zero too (the end of a buffer the description binds: adjacent items)
        self.runtime = collections.defaultdict(list)       # role -> [(lo, hi)] render-target memory inside a device allocation (written by the monitor from the .exp, not part of the image)

    def rec_list(self, role):
        if role not in self.starts_cache:
            self.starts_cache[role] = records(self.mem.get(role, b''), self.written.get(role))
        return self.starts_cache[role]

    def record_at(self, role, o):
        """(start, size, exact) of the chain record holding offset o, or None; exact = o is the record start"""
        for st, sz in self.rec_list(role):
            if st <= o < st + sz:
                return st, sz, st == o
            if st > o:
                break
        return None

    def run_at(self, role, o):
        b = self.mem.get(role, b'')
        if o >= len(b):
            return None
        u = o // UNIT * UNIT
        if not any(b[u:u + UNIT]):
            return None
        e = u
        cuts = [c for c in self.cuts.get(role, ()) if c > o]
        stop = min(cuts) if cuts else len(b)
        while e < len(b) and e < stop and any(b[e:e + UNIT]):
            e += UNIT
        return o, min(e, stop)


class Reach(object):
    def __init__(self):
        self.ranges = collections.defaultdict(list)       # role -> merged [(lo, hi)]
        self.dangling = []                                # [Dangling]
        self.targets = 0

    def has(self, role, o):
        return inside(self.ranges.get(role, ()), o)

    def total(self, role):
        return sum(h - l for l, h in self.ranges.get(role, ()))


def closure(space, ptrs, scan=None):
    """Reach of a pass.  ptrs: every pointer whose source is typed content (not inside a device allocation) or the command; scan(role, lo, hi) -> [Ptr] the pointers found inside a reached device range
    (a built image: its own sites; a capture: the forms found by value).  Dangling pointers are recorded as they are met"""
    R = Reach()
    done = set()
    raw = collections.defaultdict(list)
    for role, lo, hi in space.always:
        raw[role].append((lo, hi))
    queue = list(ptrs)
    scanned = collections.defaultdict(list)

    def add(role, lo, hi):
        new = False
        for a, b in raw[role]:
            if a <= lo and hi <= b:
                return False
        raw[role].append((lo, hi))
        raw[role] = merge(raw[role])
        return True

    def look(role, lo, hi):
        if scan is None:
            return
        for x in scan(role, lo, hi):
            queue.append(x)
    for role, lo, hi in space.always:
        look(role, lo, hi)
    while queue:
        p = queue.pop()
        key = (p.src_role, p.src_off, p.dst_role, p.dst_off)
        if key in done:
            continue
        done.add(key)
        R.targets += 1
        r, o = p.dst_role, p.dst_off
        if r not in DEVICE:
            continue
        why = None
        ext = None
        if r in (L.USC_HEAP, L.ETAB):
            rec = space.record_at(r, o)
            if rec is None:
                why = 'no record at %s+0x%x' % (r, o)
            else:
                st, sz, exact = rec
                ext = (st, st + sz)
        elif r == L.CONST_TABLE:
            ext = space.run_at(r, o)
            if ext is None and not (space.written.get(r) is not None and o < len(space.written[r]) and space.written[r][o]):
                why = 'no content at %s+0x%x' % (r, o)
        elif r == L.VA0:
            b = space.mem.get(r, b'')
            n = (len(b.rstrip(b'\0')) + UNIT - 1) // UNIT * UNIT
            ext = (0, n)
            if o >= len(b) or not any(b[o // UNIT * UNIT:o // UNIT * UNIT + UNIT]):
                why = 'no content at VA0+0x%x' % o
        else:
            b = space.mem.get(r, b'')
            ext = (0, len(b))
            if r != L.DRVPOOL58 and o >= len(b):
                why = 'outside %s' % r
        w = space.written.get(r)
        if why is None and w is not None and ext is not None and not (o < len(w) and w[o]):
            why = '%s+0x%x was not written by the builder' % (r, o)
        if why is not None and inside(space.runtime.get(r, ()), o):
            why = None
        if why is not None:
            R.dangling.append(Dangling(p, why))
        if ext is not None and add(r, ext[0], ext[1]):
            look(r, ext[0], ext[1])
    for role, iv in raw.items():
        R.ranges[role] = merge(iv)
    return R


# ---------------------------------------------------------------- built image
def built_space(built, pi):
    """(Space, [Ptr], scan) of a built pass; pi = pack.pool_image(built, am).  Sites whose source lies in a device allocation are the opaque items' own sites (scan); every other site is typed content"""
    sp = Space()
    for role, b in pi.pools.items():
        sp.mem[role] = bytes(b)
        sp.written[role] = bytes(pi.written[role])
    ptrs, dev = [], collections.defaultdict(list)
    for s in pi.sites:
        if s.sym is None:
            continue
        src = None if s.where == 'command' else s.where
        p = Ptr(src, s.offset, s.form, s.field, s.sym.role, s.sym.offset)
        if src in DEVICE:
            dev[src].append(p)
        else:
            ptrs.append(p)
    for role, lo, hi in _always_ranges(built, sp):
        sp.always.append((role, lo, hi))
    for rt in (built.rt, built.depth_rt):
        if rt is not None and rt.get('subrange') and rt['role'] in DEVICE:
            sp.runtime[rt['role']].append((rt['offset'], rt['offset'] + rt['alloc']))

    def scan(role, lo, hi):
        return [p for p in dev.get(role, ()) if lo <= p.src_off < hi]
    sp.esl_starts = {(b.role, b.offset) for b in built.pass_.blobs}
    return sp, ptrs, scan


def _always_ranges(built, sp):
    out = []
    for role, n in ((L.USC_HEAP, USC_PREFIX), (L.ETAB, ETAB_PREFIX)):
        if role in sp.mem:
            out.append((role, 0, min(n, len(sp.mem[role]))))
    return out


def new_dangling(R_built, R_cap):
    """the dangling pointers of a built pass that the capture's own closure does not have at the same source and target (a pointer into the unused tail of a heap exists in the capture too)"""
    have = {(d.ptr.src_role, d.ptr.src_off, d.ptr.dst_role, d.ptr.dst_off) for d in R_cap.dangling}
    return [d for d in R_built.dangling if (d.ptr.src_role, d.ptr.src_off, d.ptr.dst_role, d.ptr.dst_off) not in have]


def built_reach(built, pi):
    sp, ptrs, scan = built_space(built, pi)
    R = closure(sp, ptrs, scan)
    R.dangling += _typed_dangling(built, pi, sp, ptrs)
    return R


def _typed_dangling(built, pi, sp, ptrs):
    """right-item checks of the typed pointers of a built pass: a program pointer (user words, vertex launch, fragment record) must land on the start of an ESL block of the pass; a pointer into a typed
    pool or the constants heap must land on written bytes (RUNTIME_ROLES are memory the driver fills)"""
    out = []
    starts = sp.esl_starts
    for p in ptrs:
        if p.dst_role in DEVICE or p.dst_role is None:
            continue
        field = (p.field or '').split('.')[-1].split('[')[0]
        if field in ESL_PROGRAM_FIELDS or p.form == 'va_vdm6':
            if (p.dst_role, p.dst_off) not in starts:
                out.append(Dangling(p, 'program pointer does not land on the start of an ESL block'))
            continue
        if p.dst_role in RUNTIME_ROLES or p.dst_role.startswith('RT_'):
            continue
        w = pi.written.get(p.dst_role)
        size = built.layout.sizes.get(p.dst_role)
        if size is not None and size <= p.dst_off < size + L.GAP:
            continue                            # the gap page after the pool: an ESL operand that names memory no allocation holds (the capture's sites there carry no symbol either)
        if p.dst_role.startswith('SCRATCH') or size is None or p.dst_off >= size:
            out.append(Dangling(p, 'typed pointer into %s+0x%x outside any pool of the layout' % (p.dst_role, p.dst_off)))
        elif (w is None or not any(w)) and p.dst_off != 0:
            out.append(Dangling(p, 'typed pointer into the pool %s that holds no object' % p.dst_role))
        # a user word that names the base of a pool the pass does not use (clear passes: depth-bias array, D5 pool) is not an error
    return out


# ---------------------------------------------------------------- capture
def buffer_cuts(built):
    """{role: [offset]} of the ends of the buffers / texture memory that the description binds, laid out by the builder's own rules (each rounded up to 0x100): where two adjacent items of the constants
    heap meet without a zero unit between them"""
    out = collections.defaultdict(list)
    for b, o, data, base in getattr(built, 'vb', None) or ():
        out[L.CONST_TABLE].append(base + ((len(data) + 0xff) & ~0xff))
    for r in built.regions:
        if r.role == L.CONST_TABLE and r.tag in ('rule:texture_memory', 'rule:const_inline', 'rule:const_region'):
            out[L.CONST_TABLE].append(r.offset)
            out[L.CONST_TABLE].append(r.offset + len(r.data))
    return out


def capture_space(scene, rolemap, am, img, prefix=None, cuts=None):
    """(Space, [Ptr], scan) of the capture: the sites of encode_pass(decoded pass) are the typed pointers; the forms found by value (desc.find_sites) inside reached constants / ETAB runs are
    followed too.  prefix = {role: length} of the device prefixes when the capture has another variant"""
    try:
        from . import desc
    except ImportError:
        import desc
    sp = Space()
    inv = {v: k for k, v in rolemap.items()}
    for a in scene.allocs:
        role = rolemap[a.role]
        sp.mem[role] = scene.read(a.gpu, a.size) or bytes(a.size)
    ptrs = []
    for s in img.sites:
        if s.sym is None:
            continue
        src = None if s.where == 'command' else s.where
        if src in DEVICE:
            continue
        ptrs.append(Ptr(src, s.offset, s.form, s.field, s.sym.role, s.sym.offset))
    pre = dict(prefix or {})
    for role, n in ((L.USC_HEAP, USC_PREFIX), (L.ETAB, ETAB_PREFIX)):
        if role in sp.mem:
            sp.always.append((role, 0, min(pre.get(role, n), len(sp.mem[role]))))
    for role, v in (cuts or {}).items():
        sp.cuts[role] = sorted(set(v))

    def scan(role, lo, hi):
        if role not in (L.CONST_TABLE, L.ETAB):
            return []
        chunk = sp.mem[role][lo:hi]
        out = []
        for st in desc.find_sites(scene, chunk):
            if st.sym is None:
                continue
            r = rolemap.get(st.sym.role)
            if r is None:
                continue
            out.append(Ptr(role, lo + st.offset, st.form, 'site', r, st.sym.offset))
        return out
    return sp, ptrs, scan


# ---------------------------------------------------------------- container
def _seg_role(c, i):
    s = c.segments[i]
    fixed = {0: L.VA0, 1 << 40: L.USC_HEAP, 0x10000018000: L.CONST_TABLE, 0x10000040000: L.ETAB, 0x10000058000: L.DRVPOOL58}
    if s.gpu in fixed:
        return fixed[s.gpu]
    if s.kind == C.K_HEAP:
        return L.PIPE_HEAP + ('_%d' % i)
    return 'SEG%d' % i


def container_reach(c, cuts=None, runtime=None):
    """Reach of a replay container (keys are 'SEG<i>' for typed pools, the device role names for the fixed allocations, PIPE_HEAP_<i> for other heaps), from the user-block relocations only.
    Typed pools (and render targets) are reached as a whole by the first pointer into them; their own relocations are followed from then on.  Returns (Reach, roles {index: role})"""
    roles = {i: _seg_role(c, i) for i in range(len(c.segments))}
    sp = Space()
    for i, s in enumerate(c.segments):
        b = bytearray(s.size)
        b[s.data_start:s.data_start + len(s.body)] = s.body
        sp.mem[roles[i]] = bytes(b)
    by_seg = collections.defaultdict(list)
    roots = []
    for r in c.relocs:
        t = c.seg_of(r.target)
        if t is None:
            continue
        p = Ptr(None if r.seg < 0 else roles[r.seg], r.off, C.KNAMES[r.kind], 'reloc', roles[t], r.target - c.segments[t].gpu)
        if r.seg < 0:
            roots.append(p)
        else:
            by_seg[roles[r.seg]].append(p)
    for role, n in ((L.USC_HEAP, USC_PREFIX), (L.ETAB, ETAB_PREFIX)):
        if role in sp.mem:
            sp.always.append((role, 0, min(n, len(sp.mem[role]))))
    for role, v in (cuts or {}).items():
        sp.cuts[role] = sorted(set(v))
    for role, v in (runtime or {}).items():
        sp.runtime[role] = list(v)
    live = set()
    queue = list(roots)
    # typed pools: whole segment reached by the first pointer; then its relocations are roots
    ptrs = []
    seen_roles = set()
    todo = list(roots)
    while todo:
        p = todo.pop()
        ptrs.append(p)
        r = p.dst_role
        if r not in DEVICE and r not in seen_roles:
            seen_roles.add(r)
            todo += by_seg.get(r, [])

    def scan(role, lo, hi):
        return [p for p in by_seg.get(role, ()) if lo <= p.src_off < hi]
    R = closure(sp, ptrs, scan)
    return R, roles


# ---------------------------------------------------------------- the checks a set must pass before it is written
def pass_dangling(built, scene, rolemap, cap_pass, prefix=None):
    """new dangling pointers of a built pass (not also dangling in the capture's own closure): [Dangling].  scene = the loaded capture of the description's scene"""
    try:
        from . import decode as DEC
    except ImportError:
        import decode as DEC
    try:
        from . import pack
    except ImportError:
        import pack
    am = L.canon_addr_map(scene, rolemap)
    pi = pack.pool_image(built, am)
    img = DEC.encode_pass(cap_pass, am)
    csp, cptrs, cscan = capture_space(scene, rolemap, am, img, prefix, buffer_cuts(built))
    return new_dangling(built_reach(built, pi), closure(csp, cptrs, cscan))


def runtime_ranges(built):
    """{role: [(lo, hi)]} of the render-target memory inside a device allocation (a sub-range colour / depth target): the monitor writes it from the .exp, a pointer to it needs no content in the image"""
    out = collections.defaultdict(list)
    for rt in (built.rt, built.depth_rt):
        if rt is not None and rt.get('subrange') and rt['role'] in DEVICE:
            out[rt['role']].append((rt['offset'], rt['offset'] + rt['alloc']))
    return out


def container_dangling(c, ref=None, runtime=None):
    """dangling pointers of a replay container (target in a device segment at a byte without a record / content), minus those the reference container has at the same (source role, offset, target role,
    offset)"""
    R, roles = container_reach(c, runtime=runtime)
    have = set()
    if ref is not None:
        Rr, _ = container_reach(ref)
        have = {(d.ptr.src_role, d.ptr.src_off, d.ptr.dst_role, d.ptr.dst_off) for d in Rr.dangling}
    return [d for d in R.dangling if (d.ptr.src_role, d.ptr.src_off, d.ptr.dst_role, d.ptr.dst_off) not in have]
