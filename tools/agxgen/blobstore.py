#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen blob store: the opaque byte ranges a phase-1 generator takes from a capture (BLOBS.md).

Phase 1 does not generate shader code or the small driver programs (ESL programs).  They are copied bytes with provenance, named, with their address
sites known so that they can be placed at other addresses.  Nothing here interprets an instruction: the only structure used is the documented
relocation forms (esl / shdr / jmp / q64 / sh4 of container.py) to find and re-encode address sites, and the framing words of the two record heaps
(see "Heap records").

    extract(scene)  -> Bundle       every item of the scene's (first) render pass, addresses symbolised as (canonical role, offset)
    Store(payload_dir, manifest_dir).add(bundle) / .write_manifests() / .item_bytes(name)
    place(item, role_addr_map)  -> bytes      the payload with every site re-encoded (container.PUT) for the address map {canonical role: base VA}; a key
                                              '@<item name>' moves a region record (site.item) independently of its role
    python3 -m tools.agxgen.blobstore extract-all | stats | show <scene>

Items.  An Item is one contiguous byte range with provenance (kind, tag, canonical role, offset, length), the sites inside it and optional holes
(byte ranges that are per-pass parameters and zeroed in the stored payload).  Kinds:
    device         constant per device / per driver build: USC heap prefix, the 0x10000090000-style heaps with the background programs, ...
    pipeline       belongs to one (vs, fs, formats, ...) pipeline: vertex / fragment ESL block, the code records they reach, ESL constant records
    pass_program   background / end-of-tile / fast-clear programs and the code records they reach
    template       fixed-shape region with holes (the VA-0 state table)
    scene          per-scene content that is not a program (inline buffer data in the constants heap, ray-tracing pools)
Payloads are stored in a CANONICAL address frame: every site is encoded for canonical_base(role) + offset, so two items that differ only in the
addresses of their targets have equal bytes and are stored once.  `Bundle.addr_map` is the capture's own frame (canonical role -> VA).

Heap records.  The USC heap (VA 2^40) and the constant table at 0x10000040000 are chains of records: u16 size at the record start, the next record
at start + size, all-zero after the last (checked for all 271 scenes).  An item that lives there is a whole record; references into it are sites
of other items with target (role, offset); the record itself holds no relocatable site (no shdr / jmp / esl pattern with a heap target).
"""
import bisect
import collections
import hashlib
import json
import os
import struct
import sys
import zlib

try:
    from . import capture, container, decode, desc, scenecache, walk
except ImportError:                        # run as a script from tools/agxgen
    import capture, container, decode, desc, scenecache, walk

HERE = os.path.dirname(os.path.abspath(__file__))
DH = 1 << 40
PAYLOAD_DIR = './scratch/agxgen/blobs'
MANIFEST_DIR = os.path.join(HERE, 'blobs')
SCENES_DIR = os.path.join(HERE, 'scenes')

FORM_KIND = {'q64': container.R_Q64, 'esl': container.R_ESL, 'sh4': container.R_SH4, 'shdr': container.R_SHDR, 'jmp': container.R_JMP}

# fixed allocations of the GPU VA layout (agx3 reference 2.2) -> canonical role
FIXED_ROLES = {0: 'VA0', DH: 'USC', 0x10000018000: 'CONST', 0x10000040000: 'ETAB', 0x10000058000: 'Z58'}
# device prefixes (verified by `stats`, tests/test_blobstore.py): leading chain records identical in every scene (one scene, r3_rt_frag, differs
# inside the USC prefix: a second variant of the same item)
USC_PREFIX = 0x26c0
ETAB_PREFIX = 0x140
CONST_SCENE_BYTES = 0x800          # CONST[0:0x800] is inline buffer data of the scene (vertex bytes), the rest is driver tables
GAP_PAGE = 0x8000

Site = collections.namedtuple('Site', 'offset kind role target item item_off', defaults=(None, None))
# kind: q64 esl sh4 shdr jmp; the target is (role, target offset); when it lies inside a region record item (USC / ETAB / CONST) `item` names that
# item and item_off is the offset inside it (so identity does not depend on where the record was in the capture)


def is_static(role):
    """roles whose layout is fixed by the device (their site targets are part of an item's identity); every other role is a per-pass pool, render target
    or ESL block holder whose placement the generator chooses: a site that targets it is a PARAMETER site (identity: offset, kind, role only)"""
    return role in ('USC', 'ETAB', 'CONST', 'VA0', 'Z58') or role.startswith(('HEAP_', 'GAP'))


def _fixed(s):
    """a site whose target offset is part of an item's identity: static role and not inside a region record item"""
    return is_static(s.role) and s.item is None


def _u16(b, o):
    return struct.unpack_from('<H', b, o)[0]


def _u32(b, o):
    return struct.unpack_from('<I', b, o)[0]


def canonical_base(role):
    """the VA a role has in the canonical frame: USC at 2^40 (pinned), VA0 at 0, every other role in its own 256 MiB slot below 2^44 (sh4 limit)"""
    if role == 'USC':
        return DH
    if role == 'VA0':
        return 0
    return 0x40000000000 + (zlib.crc32(role.encode()) % 1024) * 0x10000000


class Item(object):
    """name: identity within the store (kind/tag/hash); local: name inside the bundle; role / offset / length: where it was in the capture (canonical
    role); payload: canonical-frame bytes (holes zeroed); sites: [Site]; holes: [(offset, length)]; refs: what reached it (informational)"""
    def __init__(self, local, kind, tag, role, offset, payload, sites=(), holes=(), refs=(), why='', family=None):
        self.local, self.kind, self.tag, self.role, self.offset = local, kind, tag, role, offset
        self.family = family or kind
        self.payload = bytes(payload)
        self.sites = sorted(Site(*s) for s in sites)
        self.holes = [tuple(h) for h in holes]
        self.refs = sorted(set(refs))
        self.why = why
        self.owners = set()            # local names of the blobs whose sites reach this item
        self.raw = None                # captured bytes (set for items whose payload is re-encoded after the sites are linked)

    @property
    def length(self):
        return len(self.payload)

    @property
    def sha256(self):
        return hashlib.sha256(self.payload).hexdigest()

    def ident(self):
        h = hashlib.sha256()
        sk = [(s.offset, s.kind, s.item or s.role, s.item_off if s.item else (s.target if is_static(s.role) else None)) for s in self.sites]
        h.update(('%s|%s|%r|%r' % (self.family, self.sha256, sk, self.holes)).encode())
        return h.hexdigest()

    @property
    def name(self):
        return '%s/%s' % (self.family, self.ident()[:16])

    def meta(self):
        return {'family': self.family, 'sha256': self.sha256, 'length': self.length,
                'sites': [[s.offset, s.kind, s.role, s.target if _fixed(s) else None, s.item, s.item_off] for s in self.sites],
                'holes': [list(h) for h in self.holes]}

    def param_targets(self):
        """{site offset: target offset} of the parameter sites: a site into a per-pass role (the layout choice of the pass) or into a region record (where
        that record sat in this scene's heap)"""
        return {s.offset: s.target for s in self.sites if not _fixed(s)}


class Bundle(object):
    """scene: scene name; items: {local name: Item}; roles: {canonical role: {'scene_role', 'gpu', 'size'}}; addr_map: {canonical role: capture VA};
    pipelines: [dict]; passinfo: dict (what the scene description says); params: {local item name: {offset: bytes}} hole values; unreached: stats of
    what the pass does not reach; unclassified: [str]"""
    def __init__(self, scene):
        self.scene = scene
        self.items = collections.OrderedDict()
        self.roles = {}
        self.addr_map = {}
        self.pipelines = []
        self.passinfo = {}
        self.params = {}
        self.site_targets = {}
        self.unreached = {}
        self.unclassified = []

    def by_kind(self):
        d = collections.defaultdict(list)
        for it in self.items.values():
            d[it.kind].append(it)
        return d

    def to_dict(self):
        return {'scene': self.scene, 'passinfo': self.passinfo, 'pipelines': self.pipelines, 'unreached': self.unreached, 'unclassified': self.unclassified,
                'roles': self.roles, 'addr_map': {k: v for k, v in self.addr_map.items()},
                'items': {l: {'name': it.name, 'family': it.family, 'kind': it.kind, 'tag': it.tag, 'role': it.role, 'offset': it.offset, 'length': it.length,
                              'refs': it.refs, 'why': it.why} for l, it in self.items.items()},
                'params': {l: {str(o): v.hex() for o, v in m.items()} for l, m in self.params.items()},
                'site_targets': {l: {str(o): t for o, t in m.items()} for l, m in self.site_targets.items() if m}}


# ---------------------------------------------------------------- placing
def _target_va(role_addr_map, site, targets):
    if site.item is not None and '@' + site.item in role_addr_map:
        return role_addr_map['@' + site.item] + site.item_off
    t = site.target
    if not _fixed(site) and targets is not None and site.offset in targets:
        t = targets[site.offset]
    if t is None:
        raise ValueError('site at +0x%x targets %s: the target offset of a parameter site must be given (targets=)' % (site.offset, site.role))
    base = role_addr_map[site.role]
    return base(t) if callable(base) else base + t


def place(item, role_addr_map, params=None, targets=None):
    """the payload of `item` with every site re-encoded for the address map {canonical role: base VA, or a function offset -> VA}.
    params: {hole offset: bytes} written into the holes (default: they stay zero).
    targets: {site offset: target offset} for parameter sites (default: the item's own, i.e. the capture's layout; required for items loaded from a store)"""
    buf = bytearray(item.payload)
    for s in item.sites:
        container.PUT[FORM_KIND[s.kind]](buf, s.offset, _target_va(role_addr_map, s, targets))
    for o, v in (params or {}).items():
        buf[o:o + len(v)] = v
    return bytes(buf)


def canonical_map(roles):
    return {r: canonical_base(r) for r in roles}


# ---------------------------------------------------------------- heap records
def chain(b, gran=0x40):
    """[(offset, size)] of the record chain of a heap image and the offset where it ends"""
    recs = []
    o = 0
    while o + 2 <= len(b):
        sz = _u16(b, o)
        if sz == 0 or sz % gran or o + sz > len(b):
            break
        recs.append((o, sz))
        o += sz
    return recs, o


def scene_chains(scene):
    """{'USC': [[offset, size]], 'ETAB': [[offset, size]]}: the record chains of the scene's two heaps from the end of the device prefix on, every record the driver put there (reached or not).
    The unreached records are the driver's variant records (the open-questions list Q19 A): their sizes decide where the later records sit, their bytes are never read."""
    out = {}
    for role, va, pre in (('USC', DH, USC_PREFIX), ('ETAB', 0x10000040000, ETAB_PREFIX)):
        al = [a for a in scene.allocs if a.gpu == va]
        recs, _ = chain(scene.read(al[0].gpu, al[0].size)) if al else ([], 0)
        out[role] = [[o, sz] for o, sz in recs if o >= pre]
    return out


CHAINS_PATH = os.path.join(MANIFEST_DIR, 'chains.json')
_CHAINS = {}


def chains(path=None):
    """{scene: {'USC': [[offset, size]], 'ETAB': [...]}} from blobs/chains.json (`python3 -m tools.agxgen.blobstore chains` rewrites it)"""
    path = path or CHAINS_PATH
    if path not in _CHAINS:
        with open(path) as f:
            _CHAINS[path] = json.load(f)
    return _CHAINS[path]


def runs(b, unit=0x40):
    """[(offset, length)] of maximal runs of non-zero `unit`-byte units"""
    out = []
    start = None
    for o in range(0, len(b), unit):
        nz = any(b[o:o + unit])
        if nz and start is None:
            start = o
        elif not nz and start is not None:
            out.append((start, o - start))
            start = None
    if start is not None:
        out.append((start, len(b) - start))
    return out


# ---------------------------------------------------------------- scene facts
def _walk_facts(scene, record):
    """launches [(block offset, words)] of the 0x4000002e blocks and FS records [(block offset, words)] of the stream (words as read)"""
    try:
        w = walk.walk_record(scene, record)
    except walk.UnknownBlock as e:
        w = e.walk
    launches, fsrecs = [], []
    if w:
        for b in w.blocks:
            if b.header == 0x4000002e and len(b.words) > 5:
                launches.append((b.offset, list(b.words)))
        for b, r in w.pairs:
            if r.readable and len(r.words) > 5 and r.words[0] == 0x01000000:
                fsrecs.append((b.offset, list(r.words)))
    return launches, fsrecs


def _is_kernel_launch(words):
    """Q7 (analysis result): the launch flag (bit 6 of the flag byte, word 2 of the block) with trailing word 0x24 (word 5) marks the driver kernel launches of
    clear passes ((1, 0x24) in the census: 90 launches)"""
    return bool(words[2] & 0x40) and words[5] == 0x24


def _category(how):
    """blob category from desc's `how` text"""
    h = how.split(' @')[0].split(' of ')[0]
    if h.startswith('user.'):
        return h[5:-3] if h.endswith('_va') else h[5:]
    if h.startswith('pass pointer'):
        return 'pointer'
    return {'stream launch': 'launch', 'FS record': 'fs_record', 'esl target': 'esl_target'}.get(h, 'structure' if h.startswith('structure') else 'other')


def _scene_json(name):
    try:
        with open(os.path.join(SCENES_DIR, name + '.json')) as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


def _src_hash(d, fn):
    if not fn or fn not in d.get('shaders', {}):
        return None
    sh = d['shaders'][fn]
    return hashlib.sha256((sh.get('prelude', '') + sh.get('source', '')).encode()).hexdigest()[:12]


def passinfo_of(d):
    """what the scene description says that can decide a program: formats, sizes, samples, load / store actions, targets, pipelines"""
    if d is None:
        return {}
    t = d['targets']
    col = t.get('color') or []
    info = {'width': t.get('width'), 'height': t.get('height'), 'layers': t.get('layers'),
            'ncolor': len(col), 'color_formats': [c['format'] for c in col], 'color_load': [c['load'] for c in col], 'color_store': [c['store'] for c in col],
            'color_resolve': [c.get('resolve') is not None for c in col], 'samples': (col[0]['samples'] if col else (t['depth'] or t['stencil'] or {}).get('samples')),
            'depth_format': (t.get('depth') or {}).get('format'), 'depth_load': (t.get('depth') or {}).get('load'), 'depth_store': (t.get('depth') or {}).get('store'),
            'stencil_format': (t.get('stencil') or {}).get('format'), 'stencil_load': (t.get('stencil') or {}).get('load'), 'stencil_store': (t.get('stencil') or {}).get('store'),
            'ndraws': len(d.get('draws') or []), 'npipelines': len(d.get('pipelines') or []), 'prefill': bool(d.get('setup'))}
    info['pipelines'] = []
    for p in d.get('pipelines') or []:
        info['pipelines'].append({'name': p['name'], 'kind': p.get('kind'), 'vs': _src_hash(d, p.get('vs')), 'fs': _src_hash(d, p.get('fs')),
                                  'vs_name': p.get('vs'), 'fs_name': p.get('fs'), 'sample_count': p.get('sample_count'), 'a2c': p.get('alpha_to_coverage'),
                                  'vertex_layout': hashlib.sha256(json.dumps(p.get('vertex_layout'), sort_keys=True).encode()).hexdigest()[:10], 'mesh': bool(p.get('mesh')), 'tess': bool(p.get('tessellation')),
                                  'colors': [{'format': c['format'], 'blend': c.get('blend'), 'write_mask': c.get('write_mask')} for c in p.get('color_attachments') or []],
                                  'depth_format': p.get('depth_format'), 'stencil_format': p.get('stencil_format')})
    used = []
    for x in d.get('draws') or []:
        if x.get('pipeline') not in used:
            used.append(x.get('pipeline'))
    info['used_pipelines'] = used
    return info


# ---------------------------------------------------------------- role canonicalisation
def canon_roles(scene, p, blobs=None):
    """{scene role: canonical role} for every allocation.  Fixed VAs by the GPU VA layout; code heaps by content ('HEAP_<sha8>'); pool allocations by what the
    decoded pass finds in them (descriptor objects, ESL blocks); render targets and anything else keep the scene's name."""
    canon = {}
    for a in scene.allocs:
        if a.gpu in FIXED_ROLES:
            canon[a.role] = FIXED_ROLES[a.gpu]
    kindmap = (('D0', 'DESC'), ('AttachSet', 'ATT'), ('StoreSet', 'ATT'), ('D5', 'FDATA'), ('ScissorEntry', 'SCISSOR'), ('DepthBiasEntry', 'DBIAS'), ('TexStateRead', 'TEXST'))
    for o in p.objects:
        for pre, nm in kindmap:
            if o.kind.startswith(pre) and o.role not in canon:
                canon[o.role] = nm
    held = collections.defaultdict(set)
    nonprog = set()
    blobs = p.blobs if blobs is None else blobs
    for b in blobs:
        cat = _category(b.how)
        held[b.role].add('V' if cat == 'launch' else 'F')
        if not any(s.form in ('esl', 'shdr', 'jmp') for s in b.sites):
            nonprog.add(b.role)
    for role in sorted(held):
        if role not in canon:
            canon[role] = 'ATT' if role in nonprog and held[role] == {'F'} else 'ESL' + ''.join(sorted(held[role]))
    byrole = {a.role: a for a in scene.allocs}
    for b in blobs:                              # a pool-flagged allocation that an shdr / jmp site targets holds code (compiled late, r3_rt_frag, r3_tess_gpu_factors)
        for s in b.sites:
            if s.sym is not None and s.form in ('shdr', 'jmp') and s.sym.role not in canon and byrole[s.sym.role].is_pool and byrole[s.sym.role].gpu >= DH:
                a = byrole[s.sym.role]
                canon[a.role] = 'CODE_%s' % hashlib.sha256(scene.read(a.gpu, a.size) or b'').hexdigest()[:8]
    used = set()
    for a in sorted(scene.allocs, key=lambda a: a.gpu):
        if a.role in canon or a.role.startswith('RT'):
            continue
        if not a.is_pool and a.gpu >= DH and scene.cap.is_heap((a.gpu, a.cpu, a.size, a.call, ())):
            d = scene.read(a.gpu, a.size) or b''
            nm = 'HEAP_%s' % hashlib.sha256(d).hexdigest()[:8]
            while nm in used:                       # two heaps with the same content: second by VA order gets a suffix
                nm += '_b'
            used.add(nm)
            canon[a.role] = nm
        elif a.is_pool:
            canon[a.role] = 'POOL_' + a.role
        else:
            canon[a.role] = 'X_' + a.role
    for a in scene.allocs:
        canon.setdefault(a.role, a.role)
    seen = collections.defaultdict(list)                  # two allocations of one class (two ESL pools, two attachment pools): second and later by VA get a suffix
    for a in sorted(scene.allocs, key=lambda a: a.gpu):
        seen[canon[a.role]].append(a.role)
    for nm, roles in seen.items():
        for k, r in enumerate(roles[1:], 2):
            canon[r] = '%s_%d' % (nm, k)
    return canon


def _site_list(blob, canon, gaps):
    """Site list of a captured blob in canonical roles.  esl pairs whose value is no VA of the heap range are immediates (not sites); VAs of the heap range
    in no capture allocation are ESL targets without mapping (container 'gap' segments): role GAP<k> by 32 KiB page"""
    out = []
    for s in blob.sites:
        if s.sym is not None:
            out.append(Site(s.offset, s.form, canon[s.sym.role], s.sym.offset))
        elif DH <= s.va < 2 * DH:
            page = s.va & ~(GAP_PAGE - 1)
            out.append(Site(s.offset, s.form, gaps(page), s.va - page))
    return out


def _canon_va(s):
    if s.item is not None:
        return canonical_base('@' + s.item) + s.item_off
    return canonical_base(s.role) + (s.target if is_static(s.role) else 0)


def canonical_payload(raw, sites):
    """re-encode every site for the canonical frame (a site that lies in a region record item points into that record's own canonical slot)"""
    buf = bytearray(raw)
    for s in sites:
        container.PUT[FORM_KIND[s.kind]](buf, s.offset, _canon_va(s))
    return bytes(buf)


ExtraBlob = collections.namedtuple('ExtraBlob', 'role offset data sites how length')


def _covered(img, role, off):
    """True when the encoded pass image holds a piece (object, blob, stream, record) that contains byte `off` of the allocation"""
    return any(o <= off < o + len(d) for o, d in img.allocs.get(role, {}).items())


def _pointer_blobs(scene, p, img):
    """ESL programs that a pointer of the pass (user block, stream, PPP record) names in a pool allocation where no decoded piece lies at the target (the
    mesh object / mesh programs of r_mesh and r3_mesh_object, which the pointer fields name but desc.find_blobs does not follow): the block from the pointer
    to the last non-zero 16-byte unit of the allocation, when it holds esl / shdr / jmp sites"""
    byrole = {a.role: a for a in scene.allocs}
    out, seen = [], set()
    for s in img.sites:
        if s.sym is None or _covered(img, s.sym.role, s.sym.offset) or (s.sym.role, s.sym.offset) in seen:
            continue
        a = byrole[s.sym.role]
        if not a.is_pool:
            continue
        seen.add((s.sym.role, s.sym.offset))
        d = scene.read(a.gpu + s.sym.offset, a.size - s.sym.offset) or b''
        n = (len(d.rstrip(b'\0')) + 15) & ~15
        if not n:
            continue
        data = d[:n]
        sites = desc.find_sites(scene, data)
        if any(x.form in ('esl', 'shdr', 'jmp') for x in sites):
            out.append(ExtraBlob(a.role, s.sym.offset, data, sites, 'pass pointer %s+0x%x (%s)' % (s.where, s.offset, s.field), n))
    return out


# ---------------------------------------------------------------- extract
def extract(scene, record=None):
    """the Bundle of one pass of a loaded capture.Scene (default: the first record)"""
    rec = scene.records[0] if record is None else record
    p = decode.decode_pass(scene, rec)
    img = decode.encode_pass(p, decode.scene_addr_map(scene))
    launches, fsrecs = _walk_facts(scene, rec)
    d = _scene_json(scene.name)
    bun = Bundle(scene.name)
    bun.passinfo = passinfo_of(d)
    bun.passinfo['capture'] = {'launches': len(launches), 'kernel_launches': sum(1 for o, w in launches if _is_kernel_launch(w)), 'fs_records': len(fsrecs)}
    blobs = list(p.blobs) + _pointer_blobs(scene, p, img)
    canon = canon_roles(scene, p, blobs)
    gap_pages = {}

    def gaps(page):
        if page not in gap_pages:
            gap_pages[page] = None
        return page

    # pass 1: gap pages named by ascending VA
    for b in blobs:
        for s in b.sites:
            if s.sym is None and DH <= s.va < 2 * DH:
                gap_pages[s.va & ~(GAP_PAGE - 1)] = None
    for i, pg in enumerate(sorted(gap_pages)):
        gap_pages[pg] = 'GAP%d' % i
    gaps = lambda page: gap_pages[page]                                    # noqa: E731
    byrole = {a.role: a for a in scene.allocs}
    for a in scene.allocs:
        c = canon[a.role]
        bun.roles.setdefault(c, {'scene_role': a.role, 'gpu': a.gpu, 'size': a.size})
        bun.addr_map.setdefault(c, a.gpu)
    for pg, nm in gap_pages.items():
        bun.roles[nm] = {'scene_role': None, 'gpu': pg, 'size': GAP_PAGE}
        bun.addr_map[nm] = pg

    refs = collections.defaultdict(list)           # (canonical role, offset) -> [referrer text]

    def add_ref(role, off, who):
        refs[(role, off)].append(who)

    # ---- ESL blobs
    kernel_off = {off for off, w in launches if _is_kernel_launch(w)}
    cats = []
    for b in blobs:
        cat = _category(b.how)
        if cat == 'launch':
            try:
                boff = int(b.how.split('@0x')[1].split()[0], 16)
            except (IndexError, ValueError):
                boff = None
            if boff in kernel_off:
                cat = 'kernel'
        cats.append(cat)
    npl = collections.Counter()
    blob_items = []
    descr_like = []
    for b, cat in zip(blobs, cats):
        sites = _site_list(b, canon, gaps)
        if not any(s.kind in ('esl', 'shdr', 'jmp') for s in sites):
            descr_like.append((b, cat, sites))
            continue
        blob_items.append((b, cat, sites))
    for k, (b, cat, sites) in enumerate(descr_like):
        local = 'scene.args%d' % k
        bun.items[local] = Item(local, 'scene', 'attach_args', canon[b.role], b.offset, canonical_payload(b.data, sites), sites, refs=['%s (%s)' % (b.how, b.role)],
                                why='descriptor-like block (q64 / sh4 sites only), found as ESL target of a fast-clear program; the attachment descriptors of the pass', family='args')
        bun.items[local].raw = b.data
    # pipeline index of vertex / fragment blocks
    vs_blobs = [x for x in blob_items if x[1] == 'launch']
    fs_blobs = [x for x in blob_items if x[1] == 'fs_record']
    kern_blobs = [x for x in blob_items if x[1] == 'kernel']
    owner = {}
    for i, x in enumerate(vs_blobs):
        owner[id(x[0])] = ('pipeline', 'vs_esl', i)
    for i, x in enumerate(fs_blobs):
        owner[id(x[0])] = ('pipeline', 'fs_esl', i)
    seen_tag = collections.Counter()
    esl_items = []
    for b, cat, sites in blob_items:
        if id(b) in owner:
            kind, tag, idx = owner[id(b)]
            local = 'pipeline%d.%s' % (idx, tag)
        else:
            kind, tag = 'pass_program', {'kernel': 'kernel', 'structure': 'extra', 'esl_target': 'extra', 'other': 'extra'}.get(cat, cat)
            if cat == 'pointer':
                kind, tag = 'pipeline', 'ptr_esl'

            seen_tag[tag] += 1
            local = '%s.%s%s' % (kind, tag, '' if seen_tag[tag] == 1 else str(seen_tag[tag] - 1))
        raw = desc.blob_bytes(scene, desc.Blob(b.role, b.offset, b.length, b.sha256, b.sites, b.how)) if False else b.data
        it = Item(local, kind, tag, canon[b.role], b.offset, canonical_payload(raw, sites), sites, refs=['%s (%s)' % (b.how, b.role)], family='esl')
        it.raw = b.data
        bun.items[local] = it
        esl_items.append((it, kind, tag, local, idx if id(b) in owner else None))
        for s in sites:
            add_ref(s.role, s.target, (local, s.kind))

    # ---- CF binding / launch references the stream makes into the heaps
    for i, (off, w) in enumerate(fsrecs):
        if w[2]:
            add_ref('USC', w[2], ('pipeline%d.fs_esl' % i, 'cf'))
    # pass-level sites that point into the fixed regions (user block, stream, descriptors)
    for s in img.sites:
        if s.sym is not None and canon.get(s.sym.role) in ('CONST', 'VA0', 'Z58') and s.field != 'site':
            add_ref(canon[s.sym.role], s.sym.offset, ('pass:%s+0x%x' % (s.where, s.offset), s.form))

    # ---- fixed regions
    _region_items(scene, bun, canon, refs, byrole)
    _heap_items(scene, bun, canon, refs, byrole)
    _link_sites(bun)
    _pipelines(bun, launches, fsrecs, vs_blobs, fs_blobs, d)
    # pool allocations the pass points at that neither decode nor this module models
    modelled = {a.role for a in scene.allocs if canon[a.role] in ('USC', 'ETAB', 'CONST', 'VA0', 'Z58') or canon[a.role].startswith(('HEAP_', 'CODE_', 'RT'))}
    modelled |= set(img.allocs)
    item_cover = collections.defaultdict(list)
    for it in bun.items.values():
        item_cover[it.role].append((it.offset, it.offset + it.length))
    seen = set()
    for s in img.sites:
        if s.sym is None or s.sym.role in modelled or s.sym.role in seen:
            continue
        if any(lo <= s.sym.offset < hi for lo, hi in item_cover[canon[s.sym.role]]):
            continue
        seen.add(s.sym.role)
        a = byrole[s.sym.role]
        nz = len((scene.read(a.gpu, a.size) or b'').rstrip(b'\0'))
        if nz:
            bun.unclassified.append('pool %s (scene role %s, 0x%x bytes up to the last non-zero byte) is reached by %s+0x%x (%s) and modelled by neither decode nor the blob store' % (
                canon[s.sym.role], s.sym.role, nz, s.where, s.offset, s.field))
    return bun


def _link_sites(bun):
    reg = collections.defaultdict(list)
    for it in bun.items.values():
        if it.family in ('code', 'const', 'ctable', 'prefix_usc', 'prefix_etab', 'heap'):
            reg[it.role].append(it)
    for it in bun.items.values():
        if it.raw is None:
            continue
        new = []
        for s in it.sites:
            for r in reg.get(s.role, ()):
                if r.offset <= s.target < r.offset + r.length:
                    s = s._replace(item=r.name, item_off=s.target - r.offset)
                    break
            new.append(s)
        it.sites = new
        it.payload = canonical_payload(it.raw, new)
        bun.site_targets[it.local] = it.param_targets()


def _referrers(refs, role, lo, hi):
    out = []
    for (r, off), who in refs.items():
        if r == role and lo <= off < hi:
            out += who
    return out


_PIECE = {'shdr': 'code', 'jmp': 'code', 'esl': 'const', 'cf': 'cf', 'q64': 'ptr', 'sh4': 'ptr'}


def _kind_tag_of(whos):
    """kind / tag of a record reached by blobs: pipeline when a pipeline block reaches it, else pass_program; tag = sorted set of '<referrer>_<use>' where the
    referrer is vs / fs for a pipeline or the pass-program name and the use is code (shdr / jmp), const (esl pair) or cf (CF-binding word)"""
    pieces = set()
    kinds = set()
    for w in whos:
        local, form = w[0], (w[1] if len(w) > 1 else 'x')
        if local.startswith('pipeline'):
            kinds.add('pipeline')
            who = {'vs_esl': 'vs', 'fs_esl': 'fs'}.get(local.split('.')[1], local.split('.')[1])
        elif local.startswith('pass_program'):
            kinds.add('pass_program')
            who = local.split('.')[1].rstrip('0123456789')
        else:
            who = local.split(':')[0]
        pieces.add('%s_%s' % (who, _PIECE.get(form, form)))
    return ('pipeline' if 'pipeline' in kinds else 'pass_program'), '+'.join(sorted(pieces))


def _region_items(scene, bun, canon, refs, byrole):
    for a in scene.allocs:
        c = canon[a.role]
        if c not in ('USC', 'ETAB', 'CONST', 'VA0', 'Z58'):
            continue
        b = scene.read(a.gpu, a.size) or b''
        who_all = [(off, w) for (r, off), w in refs.items() if r == c]
        if c in ('USC', 'ETAB'):
            recs, end = chain(b)
            starts = [r[0] for r in recs]
            pre = USC_PREFIX if c == 'USC' else ETAB_PREFIX
            reached = collections.defaultdict(list)
            for off, w in who_all:
                k = bisect.bisect_right(starts, off) - 1
                if k >= 0 and off < recs[k][0] + recs[k][1]:
                    reached[recs[k][0]] += w
                else:
                    bun.unclassified.append('%s+0x%x reached but inside no record' % (c, off))
            if pre not in starts:                  # r3_rt_frag: another device record set; everything before the first record the pass reaches
                pre = min(reached) if reached else end
                bun.unreached.setdefault('variant_prefix', {})[c] = pre
            nm = 'device.%s_prefix' % c.lower()
            bun.items[nm] = Item(nm, 'device', c.lower() + '_prefix', c, 0, b[:pre], why='chain records before 0x%x' % pre, family='prefix_' + c.lower())
            nrec = len(recs)
            nreach = 0
            for (o, sz) in recs:
                if o < pre:
                    continue
                if o in reached:
                    nreach += 1
                    kind, tag = _kind_tag_of(reached[o])
                    local = '%s.%s_%x' % (kind, ('code' if c == 'USC' else 'const'), o)
                    it = Item(local, kind, tag, c, o, b[o:o + sz], refs=[str(x) for x in reached[o]], family='code' if c == 'USC' else 'const')
                    it.owners = {x[0] for x in reached[o]}
                    bun.items[local] = it
            bun.unreached[c] = {'records': nrec, 'reached_records': nreach, 'unreached_bytes': sum(sz for (o, sz) in recs if o >= pre and o not in reached)}
        elif c == 'CONST':
            nreach = 0
            unreached = 0
            for (o, ln) in runs(b):
                hit = [w for off, w in who_all if o <= off < o + ln]
                if not hit:
                    unreached += ln
                    continue
                nreach += 1
                kind, tag = ('scene', 'const_data') if o < CONST_SCENE_BYTES else ('template', 'const_table')
                local = '%s.const_%x' % (kind, o)
                ws = [x for w in hit for x in w]
                bun.items[local] = Item(local, kind, tag, c, o, b[o:o + ln], refs=[str(x) for x in ws], family='ctable')
            bun.unreached[c] = {'reached_runs': nreach, 'unreached_bytes': unreached}
        elif c == 'VA0':
            _va0_item(bun, b, who_all)
        elif c == 'Z58':
            hit = [w for off, w in who_all]
            if hit and any(b):
                n = len(b.rstrip(b'\0'))
                n = (n + 0xfff) & ~0xfff
                bun.items['scene.z58'] = Item('scene.z58', 'scene', 'z58', c, 0, b[:n], refs=[str(x) for w in hit for x in w], family='z58')


def _va0_item(bun, b, who_all):
    """The VA-0 table: 0x40-byte units, entries of two units {0x80 .. | 0x10100000 .., w1 ..}, a trailer unit holding the remaining size.  Word 1 of each
    second unit (the varying-component record of Q6) is a hole: the pipeline's scalar."""
    n = len(b.rstrip(b'\0'))
    n = (n + 0x3f) & ~0x3f
    data = bytearray(b[:n])
    holes = []
    for o in range(0, n, 0x40):
        if _u32(data, o) == 0x10100000:
            holes.append((o + 4, 4))
    vals = {o: bytes(data[o:o + ln]) for o, ln in holes}
    for o, ln in holes:
        data[o:o + ln] = bytes(ln)
    it = Item('template.va0', 'template', 'va0_table', 'VA0', 0, data, holes=holes, refs=[str(x) for off, w in who_all for x in w], why='VDM state table at VA 0', family='va0')
    bun.items['template.va0'] = it
    bun.params['template.va0'] = vals


def _heap_items(scene, bun, canon, refs, byrole):
    """code heaps (anything outside the USC heap that the pass's sites reach and that is a large mostly non-zero allocation): one device item per heap"""
    for a in scene.allocs:
        c = canon[a.role]
        if not c.startswith(('HEAP_', 'CODE_')):
            continue
        who = [w for (r, off), w in refs.items() if r == c]
        if not who:
            bun.unreached.setdefault('heaps', []).append({'role': c, 'size': a.size})
            continue
        b = scene.read(a.gpu, a.size) or b''
        local = 'device.heap_%s' % c[5:]
        if c.startswith('CODE_'):                    # code in a pool allocation: per scene, trimmed to its non-zero extent
            n = (len(b.rstrip(b'\0')) + 0x3f) & ~0x3f
            local = 'scene.code_%s' % c[5:]
            bun.items[local] = Item(local, 'scene', 'code_pool', c, 0, b[:n], refs=[str(x) for w in who for x in w], family='codepool',
                                    why='compiled code that macOS placed in a pool-flagged allocation (not in the USC heap)')
            continue
        bun.items[local] = Item(local, 'device', 'heap', c, 0, b, refs=[str(x) for w in who for x in w], family='heap')


def _pipelines(bun, launches, fsrecs, vs_blobs, fs_blobs, d):
    info = bun.passinfo
    used = info.get('used_pipelines') or []
    plist = {p['name']: p for p in info.get('pipelines', [])}
    nvs = [(off, w) for off, w in launches if not _is_kernel_launch(w)]
    n = max(len(vs_blobs), len(fs_blobs))
    for i in range(n):
        pl = {'index': i}
        if i < len(used) and used[i] in plist:
            pl['scene_pipeline'] = plist[used[i]]
        if i < len(nvs):
            w = nvs[i][1]
            pl['vertex_launch'] = {'block_offset': nvs[i][0], 'flag_word': w[1], 'word2': w[2], 'outputs_word': w[4], 'tail_word': w[5]}
        if i < len(fsrecs):
            w = fsrecs[i][1]
            pl['fragment_record'] = {'block_offset': fsrecs[i][0], 'words': w, 'cf_binding_va_low': w[2], 'cf_binding_count': w[1] >> 16 & 0x7f,
                                     'has_cf_bindings': bool(w[1] >> 8 & 1)}
        pre = 'pipeline%d.' % i
        pres = (pre, 'pipeline.') if i == 0 else (pre,)       # pointer-named (mesh) programs belong to the first pipeline
        pl['items'] = sorted(l for l, it in bun.items.items() if l.startswith(pres) or any(o.startswith(pres) for o in it.owners))
        for tag in ('vs_esl', 'fs_esl'):
            if '%s%s' % (pre, tag) in bun.items:
                pl[tag] = pre + tag
        for l, it in bun.items.items():
            if it.kind == 'pipeline' and any(o.startswith(pre) for o in it.owners):
                for piece in it.tag.split('+'):
                    if piece in ('vs_code', 'fs_code', 'vs_const', 'fs_const'):
                        if (piece[:2] + '_esl') in pl and any(o == pre + piece[:2] + '_esl' for o in it.owners):
                            pl[piece] = l
                    elif piece == 'fs_cf' and any(o == pre + 'fs_esl' for o in it.owners):
                        pl['cf_table'] = l
        bun.pipelines.append(pl)


# ---------------------------------------------------------------- store
class Store(object):
    """Content-addressed payload directory (<sha256>.bin, big data: outside git) + JSON manifests (in git):
        <manifest_dir>/items.json         {'items': {item name: {family, sha256, length, sites, holes, kinds {kind/tag: n}, scenes [..], origin {...}}}}
        <manifest_dir>/scenes/<scene>.json  Bundle.to_dict() (item local name -> store item name, roles, addr_map, passinfo, pipelines, site_targets, params)
    Identical items of different scenes are stored once; the manifest lists every scene that shares one."""
    def __init__(self, payload_dir=PAYLOAD_DIR, manifest_dir=MANIFEST_DIR):
        self.payload_dir, self.manifest_dir = payload_dir, manifest_dir
        self.items = {}
        self.scenes = {}

    # -- writing
    def add(self, bun):
        os.makedirs(self.payload_dir, exist_ok=True)
        for local, it in bun.items.items():
            name = it.name
            m = self.items.get(name)
            if m is None:
                m = dict(it.meta())
                m['kinds'] = {}
                m['scenes'] = []
                m['origin'] = {'scene': bun.scene, 'local': local, 'role': it.role, 'offset': it.offset, 'why': it.why}
                self.items[name] = m
                path = os.path.join(self.payload_dir, m['sha256'] + '.bin')
                if not os.path.exists(path):
                    tmp = path + '.tmp%d' % os.getpid()
                    with open(tmp, 'wb') as f:
                        f.write(it.payload)
                    os.replace(tmp, path)
            k = '%s/%s' % (it.kind, it.tag)
            m['kinds'][k] = m['kinds'].get(k, 0) + 1
            if bun.scene not in m['scenes']:
                m['scenes'].append(bun.scene)
        d = bun.to_dict()
        for v in d['items'].values():
            v.pop('refs', None)
        self.scenes[bun.scene] = d

    def write_manifests(self):
        os.makedirs(os.path.join(self.manifest_dir, 'scenes'), exist_ok=True)
        for m in self.items.values():
            m['scenes'].sort()
        with open(os.path.join(self.manifest_dir, 'items.json'), 'w') as f:
            json.dump({'format': 1, 'items': self.items}, f, sort_keys=True, separators=(',', ':'))
            f.write('\n')
        for sc, d in self.scenes.items():
            with open(os.path.join(self.manifest_dir, 'scenes', sc + '.json'), 'w') as f:
                json.dump(d, f, sort_keys=True, separators=(',', ':'))
                f.write('\n')

    # -- reading
    def load(self):
        with open(os.path.join(self.manifest_dir, 'items.json')) as f:
            self.items = json.load(f)['items']
        self.scenes = {}
        sd = os.path.join(self.manifest_dir, 'scenes')
        for fn in sorted(os.listdir(sd)):
            if fn.endswith('.json'):
                with open(os.path.join(sd, fn)) as f:
                    self.scenes[fn[:-5]] = json.load(f)
        return self

    def payload(self, name):
        with open(os.path.join(self.payload_dir, self.items[name]['sha256'] + '.bin'), 'rb') as f:
            data = f.read()
        if hashlib.sha256(data).hexdigest() != self.items[name]['sha256']:
            raise ValueError('payload of %s does not match its hash' % name)
        return data

    def item(self, name, local='', targets=None):
        """Item rebuilt from the manifest; parameter sites get their target from `targets` ({site offset: target offset}) or stay None"""
        m = self.items[name]
        sites = []
        for off, kind, role, target, item, item_off in m['sites']:
            if target is None and targets is not None:
                target = targets.get(off, targets.get(str(off)))
            sites.append(Site(off, kind, role, target, item, item_off))
        it = Item(local or name, 'stored', m['family'], m['origin']['role'], m['origin']['offset'], self.payload(name), sites, m['holes'], family=m['family'])
        return it

    def bundle(self, scene):
        """the Bundle of a scene rebuilt from the manifests and payloads"""
        d = self.scenes[scene]
        bun = Bundle(scene)
        bun.passinfo, bun.pipelines, bun.unreached, bun.unclassified = d['passinfo'], d['pipelines'], d['unreached'], d['unclassified']
        bun.roles, bun.addr_map = d['roles'], d['addr_map']
        for local, v in d['items'].items():
            it = self.item(v['name'], local, d['site_targets'].get(local))
            it.kind, it.tag, it.role, it.offset, it.why = v['kind'], v['tag'], v['role'], v['offset'], v.get('why', '')
            bun.items[local] = it
        bun.params = {l: {int(o): bytes.fromhex(h) for o, h in m.items()} for l, m in d['params'].items()}
        bun.site_targets = {l: {int(o): t for o, t in m.items()} for l, m in d['site_targets'].items()}
        return bun


# ---------------------------------------------------------------- lookup by key (M2; static analysis, hardware fact)
def earlier_render_pass(d):
    """True when an earlier RENDER pass of the same command buffer wrote the target (Q12): a prefill_pass setup step counts, a compute pass, an acceleration-structure build or
    a readback does not.  `d` = scene description dict or scenedesc.SceneDesc"""
    setup = d.get('setup') if isinstance(d, dict) else d.setup
    return any((x['kind'] if isinstance(x, dict) else x.kind) == 'prefill_pass' for x in setup or [])


def pass_program_key(d):
    """the key of the pass programs (background, end-of-tile, partial variants, fast-clear kernels): samples, per-target (format, load, store, resolve) of the colour targets and of
    depth / stencil (a depth / stencil-only pass is its own group: no colour entries), `earlier_render_pass` (replaces the old 'prefill' flag) and whether the pass has draws (a pass without draws clears through TA kernels and has no background program).  d = scene description dict"""
    t = d['targets']
    col = t.get('color') or []
    samples = col[0]['samples'] if col else (t['depth'] or t['stencil'] or {}).get('samples')
    def att(a):
        return None if a is None else [a['format'], a['load'], a['store'], bool(a.get('resolve'))]
    key = {'samples': samples, 'color': [att(c) for c in col], 'depth': att(t.get('depth')), 'stencil': att(t.get('stencil')), 'earlier_render': earlier_render_pass(d), 'has_draws': bool(d.get('draws'))}
    if any(c.get('width') == 1 and c.get('height') == 1 for c in col):                  # M3e: a 1x1 colour target is not compressed: its no-draw pass runs the background programs, not the TA clear kernels
        key['uncompressed_target'] = True
    return json.dumps(key, sort_keys=True)


POLICIES = ('inline', 'region')


def creation_regime(d):
    """where the device small-allocation heap puts the pass's buffer data, from the scene's CREATION ORDER (description field `creation_order`, source order of the Metal program; the open-questions list
    Q13 B, status H): a buffer created before the render targets, the pipeline state and the command queue is the first suballocation of the heap (CONST+0: 'inline'); one created after them finds
    the cursor past the driver's own 0x2d00 record and 8 KiB table ('region': CONST+0x4d00).  d = scene description dict"""
    order = d.get('creation_order')
    if not order:
        raise ValueError('scene %s has no creation_order' % d.get('name'))
    if 'buffers' not in order:
        return 'region'
    b = order.index('buffers')
    return 'inline' if all(b < k for k, x in enumerate(order) if x != 'buffers') else 'region'


def buffer_regime(d, policy=None):
    """where the driver put the pass's vertex data: 'none' (no buffer bound by a draw), 'inline' (at the start of the constants heap) or 'region' (in the record at CONST+0x2d00, vertex data from
    +0x4d00), both from the description's creation order (creation_regime); `policy` is an explicit what-if override (tests), never read from a capture.  d = scene description dict"""
    if not any(b.get('kind') == 'buffer' and b.get('resource') for x in d.get('draws') or [] for b in x.get('bindings') or []):
        return 'none'
    return policy or creation_regime(d)


def scene_key(d, policy=None, loose=False):
    """pass_program_key plus the pipeline part (vertex / fragment source hashes, formats, blend, write mask, layout, a2c, kind) and the draw count: the key of a whole donor pass.
    loose=True drops the draw count and the per-draw kind / primitive (review B3: neither is a program key; census in compose.py): the key of the CONTEXT donor, the scene whose constants
    heap block, scene block and VA-0 table come with the pass (those are not predicted by any smaller key: tests/test_compose.py)"""
    info = passinfo_of(d)
    pl = [{k: p.get(k) for k in ('kind', 'vs', 'fs', 'sample_count', 'a2c', 'vertex_layout', 'mesh', 'tess', 'colors', 'depth_format', 'stencil_format')} for p in info.get('pipelines', [])]
    key = {'program': pass_program_key(d), 'ndraws': info.get('ndraws'), 'pipelines': pl, 'used': len(info.get('used_pipelines') or []), 'layers': info.get('layers'), 'regime': buffer_regime(d, policy),
           'dkinds': [[x.get('kind'), bool(x.get('indirect')), (x.get('index') or {}).get('type'), x.get('primitive')] for x in d.get('draws') or []]}
    if loose:
        key.pop('ndraws')
        key.pop('dkinds')
    return json.dumps(key, sort_keys=True)


def launches_of(d):
    """[(pipeline name, [draw dict])]: one entry per pipeline launch of the pass (the first draw and every change of pipeline, as build.Plan.launches); d = description dict"""
    out = []
    prev = None
    for x in d.get('draws') or []:
        if not out or x.get('pipeline') != prev:
            out.append((x.get('pipeline'), []))
            prev = x.get('pipeline')
        out[-1][1].append(x)
    return out


def instance_keys(d, depth_free=False):
    """one key per pipeline launch: what the pipeline's compiled items (vertex / fragment ESL blocks, code records, constants records, launch and fragment-record words) depend on, found by
    census over the corpus (compose.py, tests/test_compose.py: 2 residual conflicts of 209 instances):
      the pipeline (vertex / fragment source, vertex layout, kind, colour formats with blend and write mask, samples, alpha to coverage, depth / stencil format),
      whether an earlier render pass wrote the target (+ the colour load actions then: the fragment ESL block of r2_clrdraw_D_S / L_S differs),
      the shape of the draws of the launch that the vertex ESL block holds (indirect / instanced / indexed),
      and whether it is a later launch of the pass (the second pipeline of a pass is compiled behind the first).
    NOT in it: the draw count, the primitive type, the vertex / index counts, any raster, depth or stencil state.
    depth_free=True (M4b): the depth / stencil FORMAT of the pipeline is left out as well (None): the compiled items of the five classes of the corpus whose pipeline occurs with several depth /
    stencil formats are identical (tests/test_m4b.py::test_the_compiled_items_do_not_depend_on_the_depth_format), but the key stays conservative by default."""
    info = passinfo_of(d)
    plist = {p['name']: p for p in info.get('pipelines', [])}
    earlier = earlier_render_pass(d)
    col = (d['targets'].get('color') or [])
    out = []
    for k, (pn, dr) in enumerate(launches_of(d)):
        p = plist[pn]
        key = {'vs': p['vs'], 'vertex_layout': p['vertex_layout'], 'kind': p['kind'], 'mesh': p['mesh'], 'tess': p['tess'], 'fs': p['fs'],
               'colors': json.dumps(p['colors'], sort_keys=True), 'samples': p['sample_count'], 'a2c': p['a2c'], 'depth_format': None if depth_free else p['depth_format'], 'stencil_format': None if depth_free else p['stencil_format'],
               'earlier_render': earlier, 'cload': [c['load'] for c in col] if earlier else None,
               'indirect': any(bool(x.get('indirect')) for x in dr), 'instanced': any((x.get('instance_count') or 1) > 1 for x in dr), 'indexed': any(bool(x.get('index')) for x in dr),
               'later_launch': k > 0}
        out.append(json.dumps(key, sort_keys=True))
    return out


_KEYS = {}


def scenes_with_key(store, d, exclude=(), policy=None, loose=False):
    """names of the store scenes whose description has the same scene_key as `d` (a dict), in name order"""
    want = scene_key(d, policy, loose)
    out = []
    for n in sorted(store.scenes):
        if n in exclude:
            continue
        if (n, loose) not in _KEYS:
            sd = _scene_json(n)
            _KEYS[(n, loose)] = scene_key(sd, None, loose) if sd is not None else None
        if _KEYS[(n, loose)] == want:
            out.append(n)
    return out


_IKEYS = {}
_IKEYS_DF = {}


def scenes_with_instance(store, key, exclude=(), depth_free=False):
    """[(scene name, launch index)] of the store scenes that have a pipeline launch with the instance key `key`, in name order (depth_free: the keys of the scenes are compared without the depth / stencil format)"""
    out = []
    cache = _IKEYS_DF if depth_free else _IKEYS
    for n in sorted(store.scenes):
        if n in exclude:
            continue
        if n not in cache:
            sd = _scene_json(n)
            cache[n] = instance_keys(sd, depth_free) if sd is not None and sd.get('draws') else []
        out += [(n, k) for k, x in enumerate(cache[n]) if x == key]
    return out


def program_key_census(store):
    """{item tag: (classes, [(scene, majority item name, its own item name)] of the scenes that disagree with the majority of their key class)} for the pass programs: shows
    whether pass_program_key predicts them"""
    out = {}
    for tag in ('background_args', 'partial_background', 'eot_a', 'eot_b', 'partial_eot_a', 'partial_eot_b'):
        cls = collections.defaultdict(list)
        for n, m in store.scenes.items():
            sd = _scene_json(n)
            if sd is None:
                continue
            it = m['items'].get('pass_program.' + tag)
            cls[pass_program_key(sd)].append((n, it['name'] if it else None))
        bad = []
        for k, v in cls.items():
            maj = collections.Counter(x for _, x in v).most_common(1)[0][0]
            bad += [(n, maj, x) for n, x in v if x != maj]
        out[tag] = (len(cls), sorted(bad))
    return out


# ---------------------------------------------------------------- statistics (from manifests only)
def _fmt_table(rows, head):
    w = [max(len(str(r[i])) for r in [head] + rows) for i in range(len(head))]
    return ['  '.join(str(c).ljust(w[i]) if i == 0 else str(c).rjust(w[i]) for i, c in enumerate(r)) for r in [head] + rows]


def _attrs(p):
    ct = tuple(zip(p['color_formats'], p['color_load'], p['color_store'], p['color_resolve']))
    ds = (p['depth_format'], p['depth_load'], p['depth_store'], p['stencil_format'], p['stencil_load'], p['stencil_store'])
    cap = p.get('capture', {})
    return {'samples': p['samples'], 'ctuple': ct, 'dstuple': ds, 'prefill': p['prefill'], 'size': (p['width'], p['height']), 'draws': p['ndraws'] > 0,
            'ncolor': p['ncolor'], 'cfmt': tuple(p['color_formats']), 'cload': tuple(p['color_load']), 'cstore': tuple(p['color_store']),
            'kernels': cap.get('kernel_launches', 0), 'fs_records': cap.get('fs_records', 0), 'launches': cap.get('launches', 0)}


KEY_ATTRS = ('samples', 'ctuple', 'dstuple', 'prefill', 'size', 'draws', 'kernels', 'fs_records')


def key_search(ident, attrs, names=KEY_ATTRS, maxk=4):
    """ident {scene: item-name tuple}, attrs {scene: attribute dict}.  The attribute subsets (smallest first, fewest classes, fewest conflicts first) that
    predict the identity; conflicts = scenes that differ from the majority identity of their key class.  Returns [(conflicts, k, classes, subset)]"""
    import itertools
    scs = sorted(ident)
    best = []
    for k in range(0, maxk + 1):
        for sub in itertools.combinations(names, k):
            groups = collections.defaultdict(collections.Counter)
            for sc in scs:
                groups[tuple(attrs[sc][a] for a in sub)][ident[sc]] += 1
            bad = sum(sum(c.values()) - max(c.values()) for c in groups.values())
            best.append((bad, k, len(groups), sub))
    best.sort()
    return best


def stats_text(store):
    """the sharing statistics table (deterministic text; snapshot-tested)"""
    L = []
    nsc = len(store.scenes)
    L.append('scenes %d' % nsc)
    fam = collections.defaultdict(lambda: [0, 0, 0, 0])
    for name, m in store.items.items():
        f = fam[m['family']]
        f[0] += 1
        f[1] += sum(m['kinds'].values())
        f[2] += m['length']
        f[3] = max(f[3], len(m['scenes']))
    rows = [(k, v[0], v[1], v[2], v[3]) for k, v in sorted(fam.items())]
    rows.append(('total', sum(r[1] for r in rows), sum(r[2] for r in rows), sum(r[3] for r in rows), ''))
    L.append('')
    L.append('items by family (distinct items, instances over all scenes, payload bytes of the distinct items, most scenes sharing one item)')
    L += _fmt_table(rows, ('family', 'distinct', 'instances', 'bytes', 'max_scenes'))
    # by kind / tag
    kt = collections.defaultdict(lambda: [set(), 0])
    for name, m in store.items.items():
        for k, n in m['kinds'].items():
            kt[(k, m['family'])][0].add(name)
            kt[(k, m['family'])][1] += n
    rows = [(k[0], k[1], len(v[0]), v[1]) for k, v in sorted(kt.items())]
    L.append('')
    L.append('items by kind/tag and family (distinct, instances)')
    L += _fmt_table(rows, ('kind/tag', 'family', 'distinct', 'instances'))
    # program keys
    attrs = {sc: _attrs(d['passinfo']) for sc, d in store.scenes.items() if d['passinfo']}
    L.append('')
    L.append('pass programs: best predicting key (conflicts = scenes off the majority item of their key class; key attributes %s)' % ','.join(KEY_ATTRS))
    rows = []
    for tag in ('background_args', 'partial_background', 'eot_a', 'eot_b', 'partial_eot_a', 'partial_eot_b', 'kernel', 'extra'):
        ident = {}
        for sc, d in store.scenes.items():
            ns = tuple(sorted(v['name'] for v in d['items'].values() if v['family'] == 'esl' and v['tag'] == tag and v['kind'] == 'pass_program'))
            if ns and sc in attrs:
                ident[sc] = ns
        if not ident:
            continue
        b = key_search(ident, attrs)[0]
        rows.append((tag, len(ident), len(set(ident.values())), b[2], b[0], '+'.join(b[3])))
    L += _fmt_table(rows, ('program', 'scenes', 'distinct', 'classes', 'conflicts', 'key'))
    # pipelines
    L.append('')
    L.append('pipeline parts (key = vs source, fs source, formats, blend, write mask, depth / stencil format, samples, a2c, kind, vertex layout)')
    parts = ('vs_esl', 'fs_esl', 'vs_code', 'fs_code', 'cf_table', 'vs_const', 'fs_const')
    rows = []
    D = collections.defaultdict(lambda: collections.defaultdict(collections.Counter))
    keys = set()
    ninst = 0
    for sc, d in store.scenes.items():
        for pl in d['pipelines']:
            sp = pl.get('scene_pipeline')
            if not sp:
                continue
            ninst += 1
            k = (sp['vs'], sp['fs'], tuple((c['format'], json.dumps(c['blend'], sort_keys=True), c['write_mask']) for c in sp['colors']), sp['depth_format'],
                 sp['stencil_format'], sp['sample_count'], sp['a2c'], sp['kind'], sp['vertex_layout'])
            keys.add(k)
            for part in parts:
                if part in pl:
                    D[part][k][d['items'][pl[part]]['name']] += 1
    for part in parts:
        m = D[part]
        names = {n for c in m.values() for n in c}
        rows.append((part, sum(sum(c.values()) for c in m.values()), len(m), len(names), sum(sum(c.values()) - max(c.values()) for c in m.values())))
    L += _fmt_table(rows, ('part', 'instances', 'keys', 'distinct', 'conflicts'))
    L.append('pipeline instances %d, distinct pipeline keys %d' % (ninst, len(keys)))
    # device
    L.append('')
    L.append('device items')
    rows = []
    for fam_ in ('prefix_usc', 'prefix_etab', 'heap', 'va0'):
        names = [n for n, m in store.items.items() if m['family'] == fam_]
        rows.append((fam_, len(names), sum(store.items[n]['length'] for n in names), ','.join(str(len(store.items[n]['scenes'])) for n in sorted(names, key=lambda n: -len(store.items[n]['scenes'])))))
    L += _fmt_table(rows, ('family', 'distinct', 'bytes', 'scenes per item'))
    L.append('')
    unre = collections.Counter()
    for d in store.scenes.values():
        for k, v in d['unreached'].items():
            if isinstance(v, dict):
                unre[k + ' unreached bytes'] += v.get('unreached_bytes', 0)
                unre[k + ' unreached records'] += v.get('records', 0) - v.get('reached_records', 0)
    for k, v in sorted(unre.items()):
        L.append('%s over all scenes: %d' % (k, v))
    L.append('unclassified notes: %d' % sum(len(d['unclassified']) for d in store.scenes.values()))
    return '\n'.join(L) + '\n'


# ---------------------------------------------------------------- census against the hardware-proven containers
CENSUS_KINDS = (container.R_ESL, container.R_SHDR, container.R_JMP)
SET_DIRS = ('./scratch/agxcap-m5-2026-11-20/replay12', './scratch/agxcap-m5-2026-11-20/replay13', './scratch/agxcap-m5-2026-11-21/replay14')


def set_source(txt_path):
    """the source scene directory named by the first line of a set's .txt listing"""
    import re
    with open(txt_path) as f:
        line = f.readline()
    m = re.search(r'(./scratch/[^ ,]+)', line)
    return m.group(1) if m else None


def list_sets(dirs=SET_DIRS):
    """[(set name, .rpl path, source scene dir)]"""
    out = []
    for d in dirs:
        if not os.path.isdir(d):
            continue
        for fn in sorted(os.listdir(d)):
            if fn.endswith('.rpl'):
                out.append((fn[:-4], os.path.join(d, fn), set_source(os.path.join(d, fn[:-4] + '.txt'))))
    return out


def census(bun, cont):
    """Compare the esl / shdr / jmp sites inside the items of a Bundle with those the container lists in the same byte ranges.
    Returns (compared items, only_container, only_mine, not_in_container) with entries (item local, offset in item, kind, target VA)"""
    only_c, only_m, notin = [], [], []
    ncomp = 0
    for local, it in bun.items.items():
        base = bun.addr_map.get(it.role)
        if base is None:
            continue
        va0 = base + it.offset
        si = cont.seg_of(va0)
        if si is None:
            notin.append(local)
            continue
        seg = cont.segments[si]
        lo = va0 - seg.gpu
        ncomp += 1
        theirs = {(r.off - lo, r.kind, r.target) for r in cont.relocs if r.seg == si and r.kind in CENSUS_KINDS and lo <= r.off < lo + it.length}
        mine = set()
        for s in it.sites:
            k = FORM_KIND[s.kind]
            if k in CENSUS_KINDS:
                va = bun.addr_map[s.role] + s.target
                if cont.seg_of(va) is not None:
                    mine.add((s.offset, k, va))
        only_c += [(local, o, container.KNAMES[k], t) for o, k, t in sorted(theirs - mine)]
        only_m += [(local, o, container.KNAMES[k], t) for o, k, t in sorted(mine - theirs)]
    return ncomp, only_c, only_m, notin


# ---------------------------------------------------------------- CLI
def _cmd_extract_all(a):
    ids = a.corpus.split(',') if a.corpus else None
    st = Store(a.payload_dir, a.manifest_dir)
    n = 0
    for cid, scene in scenecache.iter_scenes(ids):
        try:
            bun = extract(scene)
        except Exception as e:                               # a scene the decoder does not model: reported, not hidden
            print('%s: %s: %s' % (scene.name, type(e).__name__, e), file=sys.stderr)
            continue
        st.add(bun)
        n += 1
    st.write_manifests()
    print('extracted %d scenes, %d distinct items, %d payload bytes -> %s, manifests -> %s' % (
        n, len(st.items), sum(m['length'] for m in st.items.values()), a.payload_dir, a.manifest_dir))
    return 0


def _cmd_chains(a):
    out = {}
    for cid, scene in scenecache.iter_scenes(a.corpus.split(',') if a.corpus else None):
        out[scene.name] = scene_chains(scene)
    with open(CHAINS_PATH, 'w') as f:
        json.dump(out, f, sort_keys=True, separators=(',', ':'))
        f.write('\n')
    print('chains of %d scenes -> %s' % (len(out), CHAINS_PATH))
    return 0


def _cmd_stats(a):
    sys.stdout.write(stats_text(Store(a.payload_dir, a.manifest_dir).load()))
    return 0


def _cmd_show(a):
    st = Store(a.payload_dir, a.manifest_dir).load()
    d = st.scenes[a.scene]
    print('scene %s' % d['scene'])
    pi = d['passinfo']
    if pi:
        print('pass: %sx%s samples %s color %s load %s store %s depth %s stencil %s draws %d prefill %s' % (
            pi['width'], pi['height'], pi['samples'], pi['color_formats'], pi['color_load'], pi['color_store'], pi['depth_format'], pi['stencil_format'], pi['ndraws'], pi['prefill']))
    print('items:')
    for local, v in d['items'].items():
        m = st.items[v['name']]
        print('  %-28s %-30s %-5s %6d bytes %-14s +0x%-6x %d sites shared by %d scenes' % (local, v['name'], v['kind'], v['length'], v['role'], v['offset'], len(m['sites']), len(m['scenes'])))
    for pl in d['pipelines']:
        print('pipeline %d: %s' % (pl['index'], {k: pl[k] for k in pl if k in ('vs_esl', 'fs_esl', 'vs_code', 'fs_code', 'cf_table', 'vs_const', 'fs_const')}))
        if 'fragment_record' in pl:
            print('   fragment record words %s' % ['0x%x' % w for w in pl['fragment_record']['words']])
        if 'vertex_launch' in pl:
            print('   vertex launch %s' % {k: hex(v) if isinstance(v, int) else v for k, v in pl['vertex_launch'].items()})
    print('unreached: %s' % json.dumps(d['unreached'], sort_keys=True))
    for u in d['unclassified']:
        print('unclassified: %s' % u)
    return 0


def _cmd_census(a):
    tot = collections.Counter()
    first = []
    for name, rpl, src in list_sets():
        if not src or not os.path.isdir(src):
            print('%s: source %s missing' % (name, src))
            continue
        try:
            scene = scenecache.load(src)
            bun = extract(scene)
            c = container.Container.read(rpl)
        except Exception as e:
            print('%s: %s: %s' % (name, type(e).__name__, e))
            tot['failed'] += 1
            continue
        ncomp, oc, om, notin = census(bun, c)
        tot['sets'] += 1
        tot['items compared'] += ncomp
        tot['items not in container'] += len(notin)
        tot['only in container'] += len(oc)
        tot['only mine'] += len(om)
        for x in oc:
            first.append((name, 'container-only') + x)
        for x in om:
            first.append((name, 'mine-only') + x)
    for k, v in sorted(tot.items()):
        print('%s: %d' % (k, v))
    for x in first[:a.first]:
        print('  %s %s %s +0x%x %s %x' % (x[0], x[1], x[2], x[3], x[4], x[5]))
    return 0


def main(argv=None):
    import argparse
    ap = argparse.ArgumentParser(prog='blobstore', description='agxgen blob store (BLOBS.md)')
    ap.add_argument('--payload-dir', default=PAYLOAD_DIR)
    ap.add_argument('--manifest-dir', default=MANIFEST_DIR)
    sub = ap.add_subparsers(dest='cmd')
    p = sub.add_parser('extract-all', help='extract every scene of the selected corpora into the store')
    p.add_argument('--corpus', default=None, help='comma list of corpus ids (default: the scenecache selection, corpus 3)')
    p.set_defaults(fn=_cmd_extract_all)
    p = sub.add_parser('chains', help='record chains (offset, size of every heap record, reached or not) of the selected corpora -> blobs/chains.json')
    p.add_argument('--corpus', default=None)
    p.set_defaults(fn=_cmd_chains)
    p = sub.add_parser('stats', help='sharing statistics from the manifests')
    p.set_defaults(fn=_cmd_stats)
    p = sub.add_parser('show', help='items, pipelines and facts of one scene (from the manifests)')
    p.add_argument('scene')
    p.set_defaults(fn=_cmd_show)
    p = sub.add_parser('census', help='compare esl / shdr / jmp sites with the hardware-proven containers (replay12 / 13 / 14)')
    p.add_argument('--first', type=int, default=20)
    p.set_defaults(fn=_cmd_census)
    a = ap.parse_args(sys.argv[1:] if argv is None else argv)
    if not a.cmd:
        ap.print_help()
        return 2
    try:
        return a.fn(a)
    finally:
        scenecache.close_all()


if __name__ == '__main__':
    sys.exit(main())
