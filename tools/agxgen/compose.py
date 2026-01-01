#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen per-item donor lookup (M3f; review m3-review.md B3 / C.3, fix1-report.md section 6).

Until M3e a pass took EVERY opaque item (shader code records, ESL blocks, constants records, pass programs, tables) from ONE donor scene whose `blobstore.scene_key` equals the
description's: a key that also holds the draw count and the primitive kind, so ten scenes were "self" for that reason alone and the M4 combinations c07 / c08 / c13 had no donor.
Here every item is keyed by what it depends on (census in tests/test_compose.py), and the pass is assembled from those items:

  pipeline instance   one per pipeline LAUNCH: vertex and fragment ESL blocks, the code and constants records they reach, the vertex-launch and fragment-record words.  Key:
                      `blobstore.instance_keys` (pipeline, earlier render pass, draw shape of the launch, later launch; NOT the draw count / primitive / counts / raster / depth state).
  pass programs       background / end-of-tile / kernel ESL blocks and their records, program heap, attachment args.  Key: `blobstore.pass_program_key`.
  context             the constants-heap scene block and driver tables, the VA-0 table shape.  No smaller key predicts them (they carry stale driver bytes: conflicts remain even with the
                      whole scene key), so the CONTEXT DONOR is the scene with the same whole key, or, when there is none, the same key without draw count and per-draw kinds
                      (`scene_key(loose=True)`).  Everything that is not a keyed item of another donor comes from it.

The default is the context donor's own item for every part whose key it satisfies, so a pass whose key class is complete is assembled from one scene exactly as before (the allocator below
reproduces the donor's offsets: tests).  A pipeline launch whose instance key the context donor does not have is JOINED from another scene (`join`): its items move in, and every USC / ETAB
record of the pass is re-placed by the allocator.

Allocator (rule `usc_chain`, static analysis, status P for the rule, H for the gaps).  USC heap: records from 0x26c0, each 0x40-aligned, contiguous, in the order the driver compiled them;
ETAB: the same from 0x140.  The chain also holds records the pass does not reach (the driver's VARIANT records for the state class: 192 / 256 / 64 / 128 bytes between the pipeline records and the
end-of-tile record).  Their bytes are never read, their SIZES decide where later records sit.  The variant list is not derived (no description attribute predicts it over the corpus:
the open-questions list Q19 A): it is carried from the context donor as sizes only (a gap token), the bytes are not written.  A pass whose variant list differs from the capture's therefore differs
from it in the heap offset of the later records only (the scoreboard's `placement` class, every pointer still resolves to the same item at the same offset inside it).
"""
import collections
import copy
import json

try:
    from . import blobstore, scenedesc
except ImportError:
    import blobstore, scenedesc

PREFIX_END = {'USC': blobstore.USC_PREFIX, 'ETAB': blobstore.ETAB_PREFIX}
ALIGN = 0x40
PIPE_PARTS = ('vs_esl', 'fs_esl', 'vs_code', 'fs_code', 'vs_const', 'fs_const', 'cf_table')
RECORD_PARTS = ('vs_code', 'fs_code', 'vs_const', 'fs_const', 'cf_table')
# roles of the sites of a foreign ESL block that are positions in OUR layout (parameter sites, resolved against the layout) or heap records (re-placed here)
JOINABLE_ROLES = ('USC', 'ETAB', 'ATT', 'ATT_2', 'DESC', 'FDATA', 'POOL_D5')


class ComposeError(Exception):
    """no donor / not joinable; `needs_rule` = a missing rule (build.NeedsRule), else a missing capability (build.NotSupported)"""
    def __init__(self, reason, features=(), needs_rule=True):
        Exception.__init__(self, reason)
        self.reason, self.features, self.needs_rule = reason, list(features), needs_rule


def _dd(d):
    return d if isinstance(d, dict) else scenedesc.to_dict(d)


def _pass_key_of(n):
    sd = blobstore._scene_json(n)
    return blobstore.pass_program_key(sd) if sd is not None else None


def select_context(store, d, exclude=(), policy=None, generated=frozenset()):
    """(context donor scene, candidates): the scenes with the whole scene key, else with the key without draw count and per-draw kinds; preferably the same target size, then scenes the builder
    reproduces (rule donor_generated), then by name"""
    dd = _dd(d)
    cand = []
    nl = len(blobstore.launches_of(dd))
    for loose in (False, True):
        cand = [n for n in blobstore.scenes_with_key(store, dd, exclude, policy, loose) if len(store.scenes[n]['pipelines']) == nl]          # the VA-0 table and the stream follow the number of launches
        if cand:
            break
    if not cand:
        raise ComposeError('the blob store has no pass with this key: %s' % blobstore.scene_key(dd, policy, True)[:300])
    info = blobstore.passinfo_of(dd)
    same = [n for n in cand if (store.scenes[n]['passinfo'].get('width'), store.scenes[n]['passinfo'].get('height')) == (info['width'], info['height'])]
    pool = [n for n in cand if n in generated] or cand
    same = [n for n in pool if n in same]
    return sorted(same or pool)[0], cand


def pick_instance(store, key, dd, exclude=(), generated=frozenset(), only=None, depth_free=False):
    """(scene, launch index) of a store pipeline launch with the instance key `key`: the scene's pass key equal to ours first, then the same target size, then scenes the builder reproduces, then name;
    `only` = restrict to one scene.  None when there is none"""
    cands = [(n, j) for n, j in blobstore.scenes_with_instance(store, key, exclude, depth_free) if (only is None or n == only) and len(store.scenes[n]['pipelines']) == len((blobstore._IKEYS_DF if depth_free else blobstore._IKEYS)[n])]
    if not cands:
        return None
    pk = blobstore.pass_program_key(dd)
    info = blobstore.passinfo_of(dd)

    def rank(c):
        n, j = c
        pi = store.scenes[n]['passinfo']
        return (_pass_key_of(n) != pk, (pi.get('width'), pi.get('height')) != (info['width'], info['height']), n not in generated, n, j)
    return sorted(cands, key=rank)[0]


# ---------------------------------------------------------------- chains
def chain_template(bun, role):
    """[(old offset, size, local name or None)] of the records of heap `role` ('USC' / 'ETAB') of a store scene behind the device prefix: reached records carry their item's local name,
    the driver's other records (variant records, libraries) None"""
    toks = blobstore.chains()[bun.scene][role]
    byoff = {it.offset: l for l, it in bun.items.items() if it.role == role and it.offset >= PREFIX_END[role]}
    out = []
    for o, sz in toks:
        l = byoff.get(o)
        if l is not None and bun.items[l].length != sz:
            raise ComposeError('record %s of %s is %d bytes, the chain says %d' % (l, bun.scene, bun.items[l].length, sz), needs_rule=False)
        out.append((o, sz, l))
    for o, l in byoff.items():
        if o not in {t[0] for t in out}:
            raise ComposeError('record %s of %s (offset 0x%x) is not in the heap chain' % (l, bun.scene, o), needs_rule=False)
    return out


def allocate(seq, role):
    """usc_chain: [(key, size)] -> {key: new offset}; key None = a gap token (a record of the driver that nothing reaches: its size counts, no bytes are written).  Records are contiguous
    from the end of the device prefix, each 0x40-aligned"""
    cur = PREFIX_END[role]
    out = []
    for key, sz in seq:
        cur = (cur + ALIGN - 1) & ~(ALIGN - 1)
        out.append((key, cur))
        cur += sz
    return out


def group_parts(p):
    """{part name: local name} of one pipeline entry of a store bundle (vs_esl, fs_esl, vs_code, fs_code, vs_const, fs_const, cf_table)"""
    return {k: p[k] for k in PIPE_PARTS if k in p}


# ---------------------------------------------------------------- the join
def _record_at(bun, role, t):
    """the record item of a store bundle that holds offset t of heap `role` (device prefix records included)"""
    for l, it in bun.items.items():
        if it.role == role and it.offset <= t < it.offset + it.length:
            return l, it
    return None, None


class Composition(object):
    """what a composed bundle is made of: context donor, the instance donor of every launch ((scene, launch) or None = the context donor's own), whether the heap records were re-placed"""
    def __init__(self, context, candidates, pipelines, replaced, moved=0):
        self.context, self.candidates, self.pipelines, self.replaced, self.moved = context, candidates, pipelines, replaced, moved

    def text(self):
        return 'context %s; pipelines %s%s' % (self.context, ', '.join('own' if p is None else '%s:%d' % p for p in self.pipelines), '; records re-placed' if self.replaced else '')


def check_context(store, dd, X, policy=None):
    """M4b: a context donor the caller names (it may have other pipelines than the description).  Required: the scene exists in the store and has the description's pass-program key, buffer regime
    family, launch count and layer count (what the pass programs, the VA-0 table shape and the constants layout are keyed by); NOT required: the pipelines, draw count, primitive, size.  Raises
    ComposeError otherwise.  Whether the items it carries (scene block, driver tables, pass programs) are right for the description's pipelines is NOT decided here: m4b/ checks it per combination."""
    if X not in store.scenes:
        raise ComposeError('context donor %s is not a store scene' % X)
    sx = blobstore._scene_json(X)
    if blobstore.pass_program_key(sx) != blobstore.pass_program_key(dd):
        raise ComposeError('context donor %s has another pass-program key' % X)
    if len(store.scenes[X]['pipelines']) != len(blobstore.launches_of(dd)):
        raise ComposeError('context donor %s has %d launches, the description %d' % (X, len(store.scenes[X]['pipelines']), len(blobstore.launches_of(dd))))
    if (sx['targets'].get('layers') or 1) != (dd['targets'].get('layers') or 1):
        raise ComposeError('context donor %s has another layer count' % X)
    fam = lambda r: 'buf' if r in ('none', 'inline') else r
    if fam(blobstore.buffer_regime(sx)) != fam(blobstore.buffer_regime(dd, policy)):
        raise ComposeError('context donor %s has the vertex-data regime %s, the description %s' % (X, blobstore.buffer_regime(sx), blobstore.buffer_regime(dd, policy)))


DEPTH_COVERAGE_MARKERS = (('[[depth(', 'depth output'), ('discard_fragment', 'discard'), ('[[sample_mask]]', 'sample mask output'))


def depth_join_blocked(dd, k):
    """'' or the reason why launch k may not take its items from a pipeline of another depth / stencil format (answer Q20 A, H): the compiled code differs by depth format when the fragment function
    itself touches depth or coverage (depth output: r_depth_out against r_dep_d32 differ; discard, alpha to coverage, sample mask), else the corpus equality of 151 of 160 joins is the rule"""
    pn = blobstore.launches_of(dd)[k][0]
    p = [x for x in blobstore.passinfo_of(dd).get('pipelines', []) if x['name'] == pn][0]
    src = (dd.get('shaders', {}).get(p['fs_name']) or {}).get('source') or ''
    for m, what in DEPTH_COVERAGE_MARKERS:
        if m in src:
            return 'the fragment function has a ' + what
    if p.get('a2c'):
        return 'the pipeline has alpha to coverage'
    return ''


def compose(store, d, exclude=(), policy=None, generated=frozenset(), join=None, context=None, depth_free=False):
    """the Bundle the builders take their items from.  join = {launch index: scene name} forces the instance donor of a launch (the scene must have a launch with the description's key).
    context = scene name: the context donor is that scene (check_context) instead of the one with the description's key.
    depth_free: a launch whose instance key (with the depth / stencil format) the context donor lacks may be joined from a launch of the same key WITHOUT the formats (blobstore.instance_keys)."""
    dd = _dd(d)
    if context is not None:
        check_context(store, dd, context, policy)
        X, cand = context, [context]
    else:
        X, cand = select_context(store, dd, exclude, policy, generated)
    bx = store.bundle(X)
    want = blobstore.instance_keys(dd)
    want_df = blobstore.instance_keys(dd, True)
    nl = len(want)
    if len(bx.pipelines) != nl:
        raise ComposeError('the donor has %d pipeline launches, the description needs %d' % (len(bx.pipelines), nl))
    sdx = blobstore._scene_json(X)
    have = blobstore.instance_keys(sdx) if sdx is not None and sdx.get('draws') else []
    src = [None] * nl
    for k in range(nl):
        forced = (join or {}).get(k)
        if forced == X and k < len(have) and have[k] == want[k]:
            forced = None
        if forced is None and k < len(have) and have[k] == want[k]:
            continue
        got = pick_instance(store, want[k], dd, exclude, generated, only=forced)
        if got is None and depth_free:
            why = depth_join_blocked(dd, k)
            if why:
                raise ComposeError('launch %d: no join across the depth / stencil format (answer Q20 A, H): %s' % (k, why))
            got = pick_instance(store, want_df[k], dd, exclude, generated, only=forced, depth_free=True)
        if got is None:
            raise ComposeError('the blob store has no pipeline launch with the key of launch %d: %s' % (k, want[k][:240]))
        src[k] = got
    if all(s is None for s in src):
        bx.composition = Composition(X, cand, src, False)
        return bx
    return _join(store, bx, X, cand, src)


def _join(store, bx, X, cand, src):
    nl = len(src)
    bq = {}
    for s in src:
        if s is not None and s[0] not in bq:
            bq[s[0]] = store.bundle(s[0])
    xparts = [group_parts(p) for p in bx.pipelines]
    xgroup = {}
    for k, parts in enumerate(xparts):
        for l in parts.values():
            xgroup.setdefault(l, k)
    qparts = {k: group_parts(bq[s[0]].pipelines[s[1]]) for k, s in enumerate(src) if s is not None}
    # the foreign ESL blocks must not point to anything this join cannot re-place
    for k, parts in qparts.items():
        D = bq[src[k][0]]
        for pname, l in parts.items():
            for s in D.items[l].sites:
                if s.role not in JOINABLE_ROLES and not s.role.startswith('HEAP_'):
                    raise ComposeError('joined pipeline %s of %s: ESL block %s has a site into %s (answer Q20 E: U; what the gap-page pointer targets is not known, re-placing it with its pool is an untested hypothesis)' % (k, src[k][0], pname, s.role), ['pipeline join: ESL site into %s' % s.role], needs_rule=False)
                if s.role.startswith('HEAP_') and not any(it.role == s.role for it in bx.items.values()):
                    raise ComposeError('joined pipeline %d of %s: ESL block %s points into the program heap %s the context donor does not have' % (k, src[k][0], pname, s.role), ['pipeline join: program heap'], needs_rule=False)
    # ---- re-place the heap records: the context donor's chain with the replaced groups' records swapped for the joined ones
    newoff = {}                                                   # (donor scene, role, old offset) -> new offset
    for role in ('USC', 'ETAB'):
        tpl = chain_template(bx, role)
        seq, put = [], set()
        first_pass = None
        for o, sz, l in tpl:
            k = xgroup.get(l) if l is not None else None
            if k is not None and src[k] is not None:
                if k not in put:
                    put.add(k)
                    seq += _group_records(bq[src[k][0]], src[k][0], qparts[k], role)
                continue
            if l is not None and first_pass is None and k is None:
                first_pass = len(seq)
            seq.append(((X, o), sz))
            if l is None:
                seq[-1] = (None, sz)
        for k in sorted(set(qparts) - put):                       # the context donor's launch has no record of this heap (or none at all): the joined records go in before the first pass-program record
            at = first_pass if first_pass is not None else len(seq)
            recs = _group_records(bq[src[k][0]], src[k][0], qparts[k], role)
            seq[at:at] = recs
            first_pass = at + len(recs) if first_pass is not None else None
        for key, off in allocate(seq, role):
            if key is not None:
                newoff[(key[0], role, key[1])] = off
    # prefix records (device) keep their offsets
    for l, it in bx.items.items():
        if it.role in PREFIX_END and it.offset < PREFIX_END[it.role]:
            newoff[(X, it.role, it.offset)] = it.offset

    def to_new(scene, D, role, t):
        l, it = _record_at(D, role, t)
        if it is None:
            raise ComposeError('pointer to %s+0x%x of %s: no record holds it' % (role, t, scene), needs_rule=False)
        base = newoff.get((scene, role, it.offset))
        if base is None:
            raise ComposeError('pointer to record %s of %s that the joined pass does not have' % (l, scene), needs_rule=False)
        return base + (t - it.offset)

    out = blobstore.Bundle(bx.scene)
    out.passinfo, out.roles, out.addr_map, out.unreached, out.unclassified = bx.passinfo, bx.roles, bx.addr_map, bx.unreached, bx.unclassified
    out.params = {l: dict(m) for l, m in bx.params.items()}
    rename = {}                                                   # (donor scene, old local) -> new local
    pending = []                                                  # (new local, item, donor scene, donor bundle, old local)

    def rec_local(it, off):
        return '%s.%s_%x' % (it.kind, 'const' if it.role == 'ETAB' else 'code', off)

    def add(scene, D, l, newl):
        it = copy.copy(D.items[l])
        it.local = newl
        if it.role in PREFIX_END and it.offset >= PREFIX_END[it.role]:
            it.offset = newoff[(scene, it.role, D.items[l].offset)]
        pending.append((newl, it, scene, D, l))
        rename[(scene, l)] = newl
    done_foreign = set()
    for l, it in bx.items.items():
        k = xgroup.get(l)
        if k is not None and src[k] is not None:
            # the slot of a replaced group's ESL block takes the joined block of the same part; records are added below
            for pname, ql in qparts[k].items():
                if pname.endswith('_esl') and xparts[k].get(pname) == l:
                    add(src[k][0], bq[src[k][0]], ql, 'pipeline%d.%s' % (k, pname))
                    done_foreign.add((k, pname))
            continue
        newl = l
        if it.role in PREFIX_END and it.offset >= PREFIX_END[it.role]:
            newl = rec_local(it, newoff[(X, it.role, it.offset)])
        add(X, bx, l, newl)
    for k, parts in qparts.items():
        D, scene = bq[src[k][0]], src[k][0]
        for pname, ql in parts.items():
            if pname.endswith('_esl'):
                if (k, pname) not in done_foreign:
                    add(scene, D, ql, 'pipeline%d.%s' % (k, pname))
            else:
                it = D.items[ql]
                add(scene, D, ql, rec_local(it, newoff[(scene, it.role, it.offset)]))
    # ---- sites: every target into a heap record is re-resolved to the new offsets, parameter sites into our own pools stay
    for newl, it, scene, D, ol in pending:
        out.items[newl] = it
        tg = {}
        for s in it.sites:
            t = D.site_targets.get(ol, {}).get(s.offset)
            if t is None:
                continue
            if s.item is not None and s.role in PREFIX_END:
                t = to_new(scene, D, s.role, t)
            tg[s.offset] = t
        if tg:
            out.site_targets[newl] = tg
            it.sites = [blobstore.Site(x.offset, x.kind, x.role, tg.get(x.offset, x.target) if x.target is not None or x.offset in tg else None, x.item, x.item_off) for x in it.sites]
        if ol in D.params:
            out.params[newl] = dict(D.params[ol])
    # ---- the pipelines
    new_pipes = []
    for k in range(nl):
        if src[k] is None:
            p = copy.deepcopy(bx.pipelines[k])
            scene, D = X, bx
        else:
            scene, D = src[k][0], bq[src[k][0]]
            p = copy.deepcopy(D.pipelines[src[k][1]])
            p['index'] = k
        for pname in PIPE_PARTS:
            if pname in p:
                p[pname] = rename[(scene, p[pname])]
        p['items'] = sorted(p[x] for x in PIPE_PARTS if x in p)
        fr = p.get('fragment_record')
        if fr is not None and fr.get('has_cf_bindings'):
            fr['cf_binding_va_low'] = to_new(scene, D, 'USC', fr['cf_binding_va_low'])
            fr['words'] = list(fr['words'])
            fr['words'][2] = fr['cf_binding_va_low']
        new_pipes.append(p)
    out.pipelines = new_pipes
    out.composition = Composition(X, cand, src, True, moved=sum(1 for (sc, r, o), n in newoff.items() if n != o))
    return out


def _group_records(D, scene, parts, role):
    """[((scene, old offset), size)] of the records of one joined pipeline group in heap `role`, in the donor's own heap order"""
    recs = sorted(((D.items[l].offset, D.items[l].length) for pname, l in parts.items() if pname in RECORD_PARTS and D.items[l].role == role))
    return [((scene, o), sz) for o, sz in recs]


def pool_sizes(bun, rule_size=None):
    """{role: size} of the pools whose size is not layout.POOL_SIZES: the pipeline (program) heap, 0x70000 in 229 single-heap scenes and 0x3c000 in the 20 multisampled ones.  rule_size = the size the
    rule program_heap_size gives (H by answer Q19 E, census 20 of 20 / 229 of 229, tests/test_m5a_rules.py): used when the bundle has exactly one heap item (an allocation the pass maps whole; the pools
    behind it sit at the VAs that follow from hardware fact); without a rule size the size of the donor's heap item (the M3f behaviour).  Nothing when the bundle has no or several heap items"""
    heaps = [it.length for it in bun.items.values() if it.family == 'heap' and it.role.startswith('HEAP_')]
    try:
        from . import layout as L
    except ImportError:
        import layout as L
    if len(heaps) != 1:
        return {}
    size = rule_size if rule_size is not None else heaps[0]
    return {L.PIPE_HEAP: size} if size != L.POOL_SIZES[L.PIPE_HEAP] else {}
