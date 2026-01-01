#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen pool model: the one vocabulary of allocation roles of a render pass, the capture-role mapping, and the placement rules (M2).

Roles are SEMANTIC names, not capture pool numbers (the capture names pools L0.., D0.. in allocation order, and that order shifts between scenes):

    STREAM       VDM control stream                       DRAWREC    per-draw record (IPF record, header 0x300)
    STATE        PPP state records                        CTXSW      context-switch memory (viewport record, user words +0x60 / +0x68 / +0x228)
    DESC         D0 descriptor pool                       ATTACH     attachment / store descriptor sets
    ESL_V        vertex / launch ESL programs             ESL_F      background / end-of-tile / fragment ESL programs (ESL_VF: one pool for both)
    SCISSOR      scissor array                            DEPTHBIAS  depth-bias array              BIND   fragment binding tables (D5)
    VA0          low-heap table at VA 0                   USC_HEAP   USC code heap at 2^40         CONST_TABLE  driver constants heap
    ETAB         ESL constant records                     DRVPOOL58  user-driver pool at 0x10000058000 (never reached)
    PIPE_HEAP    pipeline heap (programs)                 RT_COLOR<k> / RT_DEPTH / RT_STENCIL  render targets      VIS  visibility buffer
    SCRATCH_LOW<k> / SCRATCH_HIGH<k>   pass pools no pointer of the pass names (zero in the capture), k = index within the class in VA order
    X_<hex va>   any other allocation

A second allocation of one role gets the suffix `_2`, `_3` (by VA order).  `canon_roles(scene, pass)` gives {capture role: role}; `canonicalize(pass, rolemap)` rewrites a decoded Pass
(decode.decode_pass(scene, canonical=True) does both).  The inverse is the address map: `canon_addr_map(scene, rolemap)` = {role: capture VA}.

Placement (class Layout, bottom of the file).  Two kinds of rule, kept apart:
  SEMANTIC (exact or the pass does not work): VA0 at 0; USC_HEAP at 2^40; a render target inside another allocation where the capture has one (not needed for the first scenes).
  CONVENTION (macOS's placement, copied because the proven containers only ever ran with it; the GPU follows pointers): see `Layout`.
"""
import collections

try:
    from .packrt import Sym
except ImportError:                        # run as a script from tools/agxgen
    from packrt import Sym

DH = 1 << 40
GAP = 0x8000                               # a pointer into the page(s) after a pool that no allocation maps may be up to GAP past its end
GUARD = 0x4000                             # hardware fact (P, 4431 of 4471 neighbouring allocations of corpus 3; the others hold a private surface in between): next = align_up(end + 0x4000, 0x8000)


def next_va(va, size):
    """VA of the allocation that follows one at `va` of `size` bytes: the 0x4000 guard page, then 0x8000 alignment (hardware fact: gap 0x8000 after multiples of 0x8000, 0x4000 after 0xc000 / 0x14000 / 0x44000)"""
    return (va + size + GUARD + 0x7fff) & ~0x7fff

STREAM, DRAWREC, STATE, CTXSW = 'STREAM', 'DRAWREC', 'STATE', 'CTXSW'
DESC, ATTACH, ESL_V, ESL_F, ESL_VF = 'DESC', 'ATTACH', 'ESL_V', 'ESL_F', 'ESL_VF'
SCISSOR, DEPTHBIAS, BIND = 'SCISSOR', 'DEPTHBIAS', 'BIND'
VA0, USC_HEAP, CONST_TABLE, ETAB, DRVPOOL58, PIPE_HEAP, VIS = 'VA0', 'USC_HEAP', 'CONST_TABLE', 'ETAB', 'DRVPOOL58', 'PIPE_HEAP', 'VIS'

# fixed allocations of the GPU VA layout (reference 2.2): VA -> role
FIXED = {0: VA0, DH: USC_HEAP, 0x10000018000: CONST_TABLE, 0x10000040000: ETAB, 0x10000058000: DRVPOOL58}

# the blob store's canonical roles (blobstore.canon_roles) -> this vocabulary
STORE_ROLES = {'VA0': VA0, 'USC': USC_HEAP, 'CONST': CONST_TABLE, 'ETAB': ETAB, 'Z58': DRVPOOL58, 'ATT': ATTACH, 'DESC': DESC, 'ESLV': ESL_V, 'ESLF': ESL_F, 'ESLVF': ESL_VF,
               'SCISSOR': SCISSOR, 'DBIAS': DEPTHBIAS, 'FDATA': BIND, 'POOL_D5': BIND, 'RT0': 'RT_COLOR0', 'RT1': 'RT_COLOR1', 'RT2': 'RT_COLOR2', 'RT3': 'RT_COLOR3'}


def store_role(r):
    """vocabulary role of a blob-store canonical role (HEAP_<sha8> -> PIPE_HEAP, POOL_<scene role> and the rest are not mapped here)"""
    if r in STORE_ROLES:
        return STORE_ROLES[r]
    if r.startswith('HEAP_'):
        return PIPE_HEAP + ('_2' if r.endswith('_b') else '')
    return r


# ---------------------------------------------------------------- capture roles -> vocabulary
def _va(scene, x):
    if isinstance(x, int):
        return x
    return scene._byrole[x.role].gpu + x.offset


def canon_roles(scene, p):
    """{capture role: role of this vocabulary} for every allocation of the scene; p = the decoded Pass (capture roles)"""
    u = p.submit.user
    canon = {}
    byrole = {a.role: a for a in scene.allocs}

    def put(role, name):
        if role is not None and role in byrole and role not in canon:
            canon[role] = name

    def role_of(x):
        if x is None or isinstance(x, int):
            return None
        return x.role
    for a in scene.allocs:
        if a.gpu in FIXED:
            canon[a.role] = FIXED[a.gpu]
    put(role_of(u.stream_va), STREAM)
    put(role_of(u.ctxsw_base_va), CTXSW)
    put(role_of(u.scissor_array_va), SCISSOR)
    put(role_of(u.depth_bias_array_va), DEPTHBIAS)
    put(role_of(u.d5_fragment_data_va), BIND)
    for o in p.objects:
        if o.kind.startswith('D0'):
            put(o.role, DESC)
        elif o.kind.startswith(('AttachSet', 'StoreSet', 'CompactSet')):
            put(o.role, ATTACH)
    for b in p.stream.pairs():
        if type(b.record).__name__ == 'PppIpf':
            put(role_of(b.header.record), DRAWREC)
    cnt = collections.Counter(role_of(b.header.record) for b in p.stream.pairs())
    for role, _ in cnt.most_common():
        a = byrole.get(role)
        if a is not None and a.is_pool and role not in canon:
            put(role, STATE)
            break
    held = collections.defaultdict(set)
    for b in p.blobs:
        if not any(s.form in ('esl', 'shdr', 'jmp') for s in b.sites):
            continue
        held[b.role].add('V' if b.how.startswith('stream launch') else 'F')
    for role in sorted(held):
        put(role, ESL_V if held[role] == {'V'} else ESL_F if held[role] == {'F'} else ESL_VF)
    vis = u.visibility_buffer_va
    # render targets: by the trailer entries (capture.Scene already names them RT<k>); depth / stencil by the user-block plane words
    plane = {}
    for nm, role in (('depth_load_va', 'RT_DEPTH'), ('depth_store_va', 'RT_DEPTH'), ('stencil_load_va', 'RT_STENCIL'), ('stencil_store_va', 'RT_STENCIL')):
        v = getattr(u, nm)
        if not isinstance(v, int):
            plane.setdefault(v.role, role)
    k = 0
    for a in sorted(scene.allocs, key=lambda a: a.gpu):
        if a.role.startswith('RT') and a.role not in canon:
            if a.role in plane:
                canon[a.role] = plane[a.role]
            else:
                canon[a.role] = 'RT_COLOR%d' % k
                k += 1
        elif a.role == 'VIS0':
            canon[a.role] = VIS
    for a in sorted(scene.allocs, key=lambda a: a.gpu):
        if a.role in canon:
            continue
        if not a.is_pool and a.gpu >= DH and scene.cap.is_heap((a.gpu, a.cpu, a.size, a.call, ())):
            canon[a.role] = PIPE_HEAP
    nl = nh = 0
    for a in sorted(scene.allocs, key=lambda a: a.gpu):
        if a.role in canon:
            continue
        if a.is_pool and a.gpu >= DH:
            canon[a.role] = 'SCRATCH_HIGH%d' % nh
            nh += 1
        elif a.is_pool:
            canon[a.role] = 'SCRATCH_LOW%d' % nl
            nl += 1
        else:
            canon[a.role] = 'X_%x' % a.gpu
    seen = collections.defaultdict(list)
    for a in sorted(scene.allocs, key=lambda a: a.gpu):
        seen[canon[a.role]].append(a.role)
    for nm, roles in seen.items():
        for i, r in enumerate(roles[1:], 2):
            canon[r] = '%s_%d' % (nm, i)
    return canon


def private_surfaces(scene):
    """[(role 'RT_MS<k>', VA, data bytes)] of the render surfaces the trailer names that no allocation of the capture holds: the private multisample surface of an MSAA pass (not mapped for the
    capture; its tag plane sits right after the data, in the gap before the next pool).  M3c, rule msaa_surface"""
    out = []
    if not scene.records:
        return out
    for (va, sid, size128, fmt) in scene.records[0].rts:
        if scene.cap.g2a(va) is None:
            out.append(('RT_MS%d' % len(out), va, size128 * 128))
    return out


def canon_addr_map(scene, rolemap):
    """{role: capture VA of its allocation}: the capture's own address map in this vocabulary (private multisample surfaces included)"""
    m = {rolemap[a.role]: a.gpu for a in scene.allocs}
    for role, va, size in private_surfaces(scene):
        m[role] = va
    return m


# ---------------------------------------------------------------- rewriting symbols of a Pass
def _map_value(v, fn, int_fn=None):
    if isinstance(v, Sym):
        return fn(v)
    if int_fn is not None and isinstance(v, int) and v:
        return int_fn(v)
    return v


def map_struct(obj, fn, int_fn=None):
    """rewrite every Sym held by a generated struct (recursively), in place"""
    for f in type(obj).fields():
        x = getattr(obj, f['name'])
        n = f['count']
        if f['kind'] == 'struct':
            for e in (x if n else [x]):
                map_struct(e, fn, int_fn)
        elif f['kind'] == 'address':
            if n:
                setattr(obj, f['name'], [_map_value(e, fn, int_fn) for e in x])
            else:
                setattr(obj, f['name'], _map_value(x, fn, int_fn))
    return obj


def canonicalize(p, rolemap):
    """a copy of the Pass with every role renamed by rolemap (roles not in the map keep their name)"""
    try:
        from . import decode
    except ImportError:
        import decode
    q = decode.Pass.from_dict(p.to_dict())

    def fn(s):
        return Sym(rolemap.get(s.role, s.role), s.offset)
    map_struct(q.submit.header, fn)
    map_struct(q.submit.user, fn)
    map_struct(q.submit.trailer_header, fn)
    for e in q.submit.entries:
        map_struct(e, fn)
    q.stream.stream = fn(q.stream.stream) if isinstance(q.stream.stream, Sym) else q.stream.stream
    for b in q.stream.blocks:
        for x in b.parts:
            map_struct(x, fn)
        if b.record is not None:
            map_struct(b.record, fn)
    for o in q.objects:
        o_role = rolemap.get(o.role, o.role)
        map_struct(o.value, fn)
        o_ = o._replace(role=o_role)
        q.objects[q.objects.index(o)] = o_
    for b in q.blobs:
        b.role = rolemap.get(b.role, b.role)
        b.sites = [type(s)(s.offset, s.form, s.va, fn(s.sym) if s.sym is not None else None) for s in b.sites]
    return q


# ---------------------------------------------------------------- the device small-allocation heap (the constants pool)
class SmallHeap(object):
    """ONE allocator rule for what lives in the constants pool after the driver's records (status H; the open-questions list Q13 B / Q15 small-allocation bump, 31 textured scenes + 6 sub-range targets + the
    vertex-data scenes): the cursor starts at +0x4d00 (after the driver's 0x2d00 record and its 8 KiB table) plus the bytes of the buffers the pass binds (each rounded up to 0x100: the vertex data of
    the region regime sits right there, in the inline regime the driver records are shifted by it, the cursor lands on the same place); an allocation is aligned to its size class: a block of 0x1000
    bytes that CARRIES A TAG PLANE (a compressed texture or render target, whatever its size: 0x780 for the 64x64 r_tex_* textures) to 0x1000, every other block to 0x100 (the plain 64x64 textures of 0x4000 bytes sit at +0x4f00).  A target of less than 0x4000 bytes (data + tag) is allocated here instead of owning a
    pool.  `restart(0)` starts over at offset 0 on top of the existing bytes (a pass that follows an earlier pass of a recycled pool: not built yet, the allocator must be able to)."""
    BASE = 0x4d00
    LIMIT = 0x4000

    def __init__(self, buffer_bytes=0, base=None):
        self.cursor = (self.BASE if base is None else base) + buffer_bytes
        self.allocs = []

    def alloc(self, size, tagged=False, name=''):
        align = 0x1000 if tagged else 0x100
        off = _up(self.cursor, align)
        self.cursor = off + size
        self.allocs.append((name, off, size))
        return off

    def restart(self, offset=0):
        self.cursor = offset
        return self


def small_alloc_offset(size, buffer_bytes=0, tagged=False):
    """offset in the constants pool of a block of `size` bytes allocated after `buffer_bytes` of bound buffers (SmallHeap rule)"""
    return SmallHeap(buffer_bytes).alloc(size, tagged)


# ---------------------------------------------------------------- placement
class LayoutError(ValueError):
    pass


def _up(x, a):
    return (x + a - 1) // a * a


# CONVENTION (copied from macOS, see the table in m2-report.md): pool sizes, and the allocation order of the pools.  Sizes are what the capture allocated; the objects of a
# pass need far less (none of them reaches 0x8000 except the arrays), the sizes matter only because the proven containers map them (zero fill) and an object must not leave its pool.
POOL_SIZES = {STREAM: 0x8000, 'SCRATCH_LOW0': 0x8000, 'SCRATCH_LOW1': 0x8000, DRAWREC: 0x8000, STATE: 0x8000, CTXSW: 0xc000,
              USC_HEAP: 0x10000, CONST_TABLE: 0x20000, ETAB: 0x10000, DRVPOOL58: 0x20000, PIPE_HEAP: 0x70000,
              DESC: 0x8000, ATTACH: 0x8000, ESL_V: 0x8000, ESL_F: 0x8000, SCISSOR: 0x100000, BIND: 0x8000,
              'SCRATCH_HIGH0': 0x8000, 'SCRATCH_HIGH1': 0x8000, 'SCRATCH_HIGH2': 0x8000, 'SCRATCH_HIGH3': 0x8000, DEPTHBIAS: 0xc0000, VA0: 0x10000}
LOW_ORDER = [STREAM, 'SCRATCH_LOW0', 'SCRATCH_LOW1', DRAWREC, STATE, CTXSW]
HIGH_ORDER = [DESC, ATTACH, ESL_V, ESL_F, SCISSOR, BIND, 'SCRATCH_HIGH0', 'SCRATCH_HIGH1', 'SCRATCH_HIGH2', 'SCRATCH_HIGH3', DEPTHBIAS]
DEVICE_ORDER = [USC_HEAP, CONST_TABLE, ETAB, DRVPOOL58]


class Object(object):
    """an object placed in a pool: key (what the builder calls it), role, offset, size"""
    __slots__ = ('key', 'role', 'offset', 'size', 'rule')

    def __init__(self, key, role, offset, size, rule):
        self.key, self.role, self.offset, self.size, self.rule = key, role, offset, size, rule

    def __repr__(self):
        return 'Object(%s %s+0x%x size 0x%x %s)' % (self.key, self.role, self.offset, self.size, self.rule)


class Layout(object):
    """The pool model: which pools exist (role, size), where each object sits inside its pool, and the VA of every pool.

    Rules (R = a rule seen in the corpus and applied as a rule, C = a convention copied from macOS where only the value is known):
      R  pool VAs: one bump allocator, next = align_up(end + 0x4000, 0x8000) (hardware fact), in the order VA0 | low pools | USC_HEAP CONST_TABLE ETAB DRVPOOL58 | render targets |
         PIPE_HEAP | high pools.  The low class starts after the 64 KiB VA0 table (0x18000), the high class after the heap.  Exact for r2_t0 and r_tri; the test compares it
         with the capture's own addresses.  USC_HEAP (2^40) and VA0 (0) are pinned (SEMANTIC).
      C  pool sizes (POOL_SIZES), render-target allocation size = data + tag plane rounded up to 0x4000 (H, derived from the trailer size word).
      R  objects of one pool are bump-allocated in the order the builder asks, each aligned as stated by its rule; `fixed(role, offset, size, key)` records an offset that is a
         convention (the context-switch pool words, ...).
    `reserve(role, size, align, key)` returns the offset; `objects` lists every placement with the rule that made it (for the placement report).
    """

    def __init__(self, rt_sizes=None, extra_pools=None):
        """rt_sizes: [(role, allocation bytes)] of the render targets in trailer order; extra_pools: {role: size} for pools of kinds the plain triangle does not have"""
        self.sizes = dict(POOL_SIZES)
        self.sizes.update(extra_pools or {})
        self.rts = list(rt_sizes or [])
        for r, n in self.rts:
            self.sizes[r] = n
        self.objects = []
        self._top = collections.defaultdict(int)

    def reserve(self, role, size, align=1, key='', rule='R bump'):
        off = _up(self._top[role], align)
        if off + size > self.sizes.get(role, 0x8000):
            raise LayoutError('%s: %s of 0x%x bytes at +0x%x does not fit in the pool of 0x%x bytes' % (role, key, size, off, self.sizes.get(role, 0x8000)))
        self._top[role] = off + size
        self.objects.append(Object(key, role, off, size, rule))
        return off

    def fixed(self, role, offset, size, key='', rule='C fixed'):
        if offset + size > self.sizes.get(role, 0x8000):
            raise LayoutError('%s: %s at +0x%x does not fit' % (role, key, offset))
        for o in self.objects:
            if o.role == role and o.offset < offset + size and offset < o.offset + o.size:
                raise LayoutError('%s: %s at +0x%x overlaps %s' % (role, key, offset, o))
        self._top[role] = max(self._top[role], offset + size)
        self.objects.append(Object(key, role, offset, size, rule))
        return offset

    def roles(self):
        """every pool of the pass in allocation order"""
        return [VA0] + LOW_ORDER + DEVICE_ORDER + [r for r, _ in self.rts] + [PIPE_HEAP] + HIGH_ORDER

    def addr_map(self):
        """{role: VA}: R bump allocator with a 0x8000 gap (see the class docstring)"""
        m = {VA0: 0}
        va = next_va(0, self.sizes[VA0])
        for r in LOW_ORDER:
            m[r] = va
            va = next_va(va, self.sizes[r])
        m[USC_HEAP] = DH
        va = next_va(DH, self.sizes[USC_HEAP])
        for r in DEVICE_ORDER[1:] + [r for r, _ in self.rts] + [PIPE_HEAP] + HIGH_ORDER:
            m[r] = va
            va = next_va(va, self.sizes[r])
        return m

    def objects_of(self, role):
        return sorted((o for o in self.objects if o.role == role), key=lambda o: o.offset)
