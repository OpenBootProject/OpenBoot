#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen comparison of a generated replay container with a hardware-proven one (M2 acceptance 4): segment by segment, byte by byte, site by site, every difference classified.

    compare(gen, proven, scene, written) -> Comparison
    report(cmp) -> [str]
    python3 -m tools.agxgen.cmpset <gen.rpl> <proven.rpl> <corpus-3 scene dir>

`gen` / `proven` are container.Container objects built at the SAME segment VAs (the generated set uses macOS's pool VAs; the proven set of r_tri is from corpus 1 whose pool VAs are the
same), `scene` the corpus-3 capture of the same scene (the third witness), `written` {role-less: VA -> mask} the bytes the builder produced (pack.PoolImage.written by segment).
The user block and the relocation sites are compared as well.

Byte classes (per segment, over the mapped size; the proven set stores whole 4 KiB pages, the generated one the written bytes only):
  same           generated == proven
  corpus         generated == corpus-3 capture != proven: the proven set came from corpus 1, whose content differs here (shader placement in the heaps, scene data, ids)
  unreached      proven == capture != generated and the builder wrote nothing there: content no pointer of the pass names (page-granular copies of the old tool, driver tables,
                 programs compiled for other variants)
  both_unreached proven != capture != generated, not written by the builder (differs between corpora and is unreached)
  wrong          the builder wrote the byte and it is neither the proven nor the captured one (must be 0)
  omitted        proven == capture != generated and the builder wrote the byte (must be 0)
"""
import collections
import sys

try:
    from . import container as C, reach as RCH, scenecache
    from .gen import agx3_user_pack as U
except ImportError:
    import container as C, scenecache
    import reach as RCH
    from gen import agx3_user_pack as U


class Comparison(object):
    def __init__(self):
        self.segments = []         # dict(index, gpu, size, kind_gen, kind_proven, counts Counter, runs {class: [(off, len)]})
        self.user = []             # (field, generated, proven)
        self.sites = None          # dict(both, proven_only, gen_only) lists


def _full(seg):
    b = bytearray(seg.size)
    b[seg.data_start:seg.data_start + len(seg.body)] = seg.body
    return bytes(b)


def _runs(idx):
    out, i = [], 0
    idx = sorted(idx)
    while i < len(idx):
        j = i
        while j + 1 < len(idx) and idx[j + 1] == idx[j] + 1:
            j += 1
        out.append((idx[i], idx[j] - idx[i] + 1))
        i = j + 1
    return out


USER_ROLE_ANCHORS = (('stream_va', 'STREAM'), ('ctxsw_base_va', 'CTXSW'), ('scissor_array_va', 'SCISSOR'), ('depth_bias_array_va', 'DEPTHBIAS'), ('d5_fragment_data_va', 'BIND'),
                     ('eot_a_va', 'ESL_F'), ('background_args_va', 'ESL_F'), ('vertex_buffer_va', 'CONST_TABLE'))


def role_pairs(gen, segroles, proven, allow_extra=False, unmatched=None):
    """[(generated segment index, proven segment index)] paired by ROLE, for containers whose pools sit at different VAs (corpus 1 / 2 against corpus 3: the pools sit 0x4000 closer after a
    render target whose allocation is not 0x8000).  The proven user block names the segment of STREAM, CTXSW, SCISSOR, DEPTHBIAS, BIND, ESL_F and CONST_TABLE (USER_ROLE_ANCHORS); the other
    segments are paired in order between the anchors; sizes and kinds of every pair must be equal (else ValueError).  Pairing is by role, not by VA and not by position alone: an anchor that
    does not agree with the position raises."""
    ub = U.UserBlock.unpack(proven.rec)
    anchors = {}
    for fld, role in USER_ROLE_ANCHORS:
        va = getattr(ub, fld)
        if not isinstance(va, int) or va == 0:
            continue
        j = proven.seg_of(va)
        if j is None or role not in segroles:
            continue
        anchors.setdefault(role, j)
    anchor_j = {segroles.index(r): j for r, j in anchors.items()}

    def same(g, p):
        # a kind-3 heap (USC / pipeline heap) is a whole allocation whose size differs between corpora (the pipeline heap of corpus 3 is 0x70000, the proven corpus-1/2 sets map 0x3c000), and a zero-fill pool (the depth-bias pool is 0xc0000 here and 0x10000 in the corpus-1/2 sets) has no content to compare: paired by kind
        return p.kind == g.kind and (p.size == g.size or g.kind in (C.K_HEAP, C.K_ZERO))
    # alignment: the longest order-preserving matching of generated to proven segments between the anchors (a plain greedy scan paired the VA-0 table of a TA clear with the 0x10000-byte scissor pool and
    # lost every later segment)
    bounds = sorted(anchor_j.items())
    if any(b[1] <= a[1] for a, b in zip(bounds, bounds[1:])):
        raise ValueError('the proven user block names its anchor pools in another order than the generated set has them')
    for i_, j_ in bounds:
        if not same(gen.segments[i_], proven.segments[j_]):
            raise ValueError('segment %d (%s): the proven user block names segment %d for it, but size / kind differ' % (i_, segroles[i_], j_))
    cuts_g = [-1] + [i for i, _ in bounds] + [len(gen.segments)]
    cuts_p = [-1] + [j for _, j in bounds] + [len(proven.segments)]
    pairs = []
    for k in range(len(cuts_g) - 1):
        gi = list(range(cuts_g[k] + 1, cuts_g[k + 1]))
        pj = list(range(cuts_p[k] + 1, cuts_p[k + 1]))
        n, m = len(gi), len(pj)
        best = [[0] * (m + 1) for _ in range(n + 1)]
        for a in range(n - 1, -1, -1):
            for b in range(m - 1, -1, -1):
                best[a][b] = max(best[a + 1][b], best[a][b + 1], best[a + 1][b + 1] + 1 if same(gen.segments[gi[a]], proven.segments[pj[b]]) else 0)
        a = b = 0
        while a < n and b < m:
            if same(gen.segments[gi[a]], proven.segments[pj[b]]) and best[a][b] == best[a + 1][b + 1] + 1:
                pairs.append((gi[a], pj[b]))
                a += 1
                b += 1
            elif best[a + 1][b] >= best[a][b + 1]:
                a += 1
            else:
                b += 1
        if k < len(cuts_g) - 2:
            pairs.append((cuts_g[k + 1], cuts_p[k + 1]))                # the anchor itself
    pairs.sort()
    paired_g = {a for a, b in pairs}
    extra_gen = []
    for i, g in enumerate(gen.segments):
        if i in paired_g:
            continue
        if allow_extra and i not in anchor_j:
            extra_gen.append(i)                            # a pool the generated layout maps and the proven set neither maps nor points at (a zero-fill pool, the VA-0 table of a TA clear): listed, compared against nothing
            continue
        raise ValueError('segment %d (%s, %#x bytes, kind %d) has no counterpart in the proven set' % (i, segroles[i] if i < len(segroles) else '?', g.size, g.kind))
    if unmatched is not None:
        unmatched['gen'] = extra_gen
        unmatched['proven'] = [j for j in range(len(proven.segments)) if j not in {b for a, b in pairs}]
    for role, j in anchors.items():
        i = segroles.index(role)
        if (i, j) not in pairs:
            raise ValueError('role %s: the proven user block puts it in segment %d, the generated set has it in segment %d' % (role, j, i))
    return pairs, sorted(anchors)


def compare(gen, proven, scene, written, pairs=None, address_bytes=None, cuts=None):
    """written: {segment gpu: bytearray mask of builder-written bytes (0/1), length = mapped size or more}.  pairs: [(generated index, proven index)] (role_pairs) when the pools are at different VAs;
    the third witness (the capture) is then read at the GENERATED segment's VA (the generated set sits at the capture's layout), the relocation sites are compared by role-paired indices.
    address_bytes: {generated segment index: set of byte offsets} inside pointer words (relocation sites of the generated container and the sites the container cannot hold): with `pairs`, a byte that
    differs there is class `address` (the pool VAs differ between the layouts, so every pointer differs by construction), not `wrong`"""
    cmp = Comparison()
    if pairs is None:
        if [(s.gpu, s.size) for s in gen.segments] != [(s.gpu, s.size) for s in proven.segments]:
            raise ValueError('the containers do not have the same segments (gpu, size)')
        pairs = [(i, i) for i in range(len(gen.segments))]
    pmap = {j: i for i, j in pairs}
    for i, (g, p) in [(i, (gen.segments[i], proven.segments[j])) for i, j in pairs]:
        gb, pb = _full(g), _full(p)
        cb = scene.read(g.gpu, g.size) or bytes(g.size)
        cb = cb + bytes(g.size - len(cb))
        w = written.get(g.gpu) or bytes(g.size)
        cls = collections.defaultdict(list)
        common = min(g.size, p.size)                       # paired kind-3 heaps may differ in size: bytes beyond the common size are listed (`tail`), not compared
        tail = sum(1 for k in range(common, g.size) if gb[k]) + sum(1 for k in range(common, p.size) if pb[k])
        for k in range(common):
            a, b, c = gb[k], pb[k], cb[k]
            if a == b:
                continue
            if address_bytes is not None and k in address_bytes.get(i, ()):
                cls['address'].append(k)
                continue
            if a == c:
                cls['corpus'].append(k)
            elif b == c:
                cls['omitted' if w[k] else 'unreached'].append(k)
            elif address_bytes is not None and k in address_bytes.get(i, ()):
                cls['address'].append(k)
            else:
                cls['wrong' if w[k] else 'both_unreached'].append(k)
        cnt = {k: len(v) for k, v in cls.items()}
        if tail:
            cnt['tail'] = tail
        cmp.segments.append(dict(index=i, gpu=g.gpu, size=g.size, size_proven=p.size, kind_gen=g.kind, kind_proven=p.kind, counts=cnt,
                                 runs={k: _runs(v) for k, v in cls.items()}, body_gen=len(g.body), body_proven=len(p.body)))
    ug, up = U.UserBlock.unpack(gen.rec), U.UserBlock.unpack(proven.rec)
    for f in U.UserBlock.fields():
        x, y = getattr(ug, f['name']), getattr(up, f['name'])
        if f['kind'] == 'struct':
            for j, (xi, yi) in enumerate(zip(x if f['count'] else [x], y if f['count'] else [y])):
                if xi != yi:
                    cmp.user.append((f['name'] + '[%d]' % j, xi, yi))
        elif x != y:
            cmp.user.append((f['name'], x, y))

    def key(c, r, rec, m=None):
        t = c.seg_of(r.target)
        sg = r.seg if (m is None or r.seg < 0) else m.get(r.seg, r.seg)
        return (sg, r.off, C.KNAMES[r.kind], t if m is None or t is None else m.get(t, 1000 + t), r.target - c.segments[t].gpu if t is not None else r.target)         # a proven target segment without a generated counterpart is 1000 + its index
    gs, ps = {key(gen, r, 0) for r in gen.relocs}, {key(proven, r, 0, pmap) for r in proven.relocs}
    cmp.sites = dict(both=sorted(gs & ps), proven_only=sorted(ps - gs), gen_only=sorted(gs - ps))
    cmp.pairs = pairs
    cmp.proven_reach = RCH.container_reach(proven, cuts=cuts)
    cmp.site_classes = classify_sites(gen, proven, pairs, cmp.sites, cmp.proven_reach)
    cmp.unmatched_proven = [(j, p.gpu, p.size, p.kind, sum(1 for x in p.body if x)) for j, p in enumerate(proven.segments) if j not in pmap]
    cmp.unmatched_gen = [(i, g.gpu, g.size, g.kind, sum(1 for x in g.body if x)) for i, g in enumerate(gen.segments) if i not in {a for a, b in pairs}]
    return cmp


SITE_CLASSES = ('value agrees: no relocation record on the other side',          # the same pointer value is in both containers, only one has a record for it (an address field the old value search could not find, or a table word the store copies)
                'corpus code placement',                                          # both have a site at that place, the targets are code / constant records at other offsets of the same heap (corpus 1/2 placement vs the capture's)
                'false q64 at user +0x640 / +0x648',                             # hardware fact: the old value search took the flag bytes for 64-bit addresses (pattern 0x100 in the high word)
                'in content no pointer of the proven set reaches',                # the old tool relocated every address-shaped word of the pages it copied; this one sits in driver content that no pointer of the pass names
                'pointer into a gap page',                                        # an ESL operand naming memory no allocation holds (the proven set maps the page as a gap segment, kind 4; the generated set leaves it unmapped)
                'u32 word equal: the low half of a 40-bit address that the other container resolved into another pool',      # the old value search resolved a 32-bit word against the low pools; both containers hold the same word
                'small word of the earlier pass typed as a VA-0 address')                                                    # M3e: a stale word (4 = a block count of the earlier pass's clear descriptor) that an address-typed field of the later pass's D0 object decodes as VA-0 + 4; the proven set holds the same word without a record


def _seg_bytes(c, i):
    sg = c.segments[i]
    b = bytearray(sg.size)
    b[sg.data_start:sg.data_start + len(sg.body)] = sg.body
    return bytes(b)


def _value(c, seg, off, kind, buf_map=None):
    """(segment index, offset in it) the pointer word at (seg, off) of container c names, or None"""
    try:
        if seg < 0:
            buf, o = c.rec, off
        else:
            sg = c.segments[seg]
            buf = bytearray(sg.size)
            buf[sg.data_start:sg.data_start + len(sg.body)] = sg.body
            o = off
        va = C.GET[kind](buf, o)
    except Exception:
        return None
    t = c.seg_of(va)
    return None if t is None else (t, va - c.segments[t].gpu)


def classify_sites(gen, proven, pairs, sites, proven_reach=None):
    """[(side, site key, class or None)] for every proven-only / gen-only site: the class is one of SITE_CLASSES or None (unexplained: the set is held).  Site keys are in generated segment indices.
    A proven-only site is explained when the GENERATED container holds the same pointer value there (the target seg / offset read from its bytes maps to the proven target); a gen-only site when the
    PROVEN container does; a site present on both sides with other targets in one heap is the corpus code placement"""
    pm = {i: j for i, j in pairs}                  # gen index -> proven index
    ip = {j: i for i, j in pairs}
    kind_of = {n: k for k, n in enumerate(C.KNAMES)}
    both_at = {(k[0], k[1]): k for k in sites['both']}
    out = []
    for side, other, lst in (('proven_only', gen, sites['proven_only']), ('gen_only', proven, sites['gen_only'])):
        for key in lst:
            sg, off, kn, tseg, toff = key
            k = kind_of[kn]
            if side == 'proven_only' and sg == -1 and off in (0x640, 0x648) and kn == 'q64':
                out.append((side, key, 'false q64 at user +0x640 / +0x648'))
                continue
            if kn == 'u32' and sg >= 0 and (sg in pm if side == 'gen_only' else True):
                gi = sg
                pj_ = pm.get(sg)
                if pj_ is not None:
                    gb_, pb_ = _seg_bytes(gen, gi), _seg_bytes(proven, pj_)
                    if gb_[off:off + 4] == pb_[off:off + 4]:
                        out.append((side, key, 'u32 word equal: the low half of a 40-bit address that the other container resolved into another pool'))
                        continue
            if side == 'proven_only' and proven_reach is not None and sg >= 0 and sg in pm:
                R_p, roles_p = proven_reach
                if roles_p[pm[sg]] in RCH.DEVICE and not RCH.inside(R_p.ranges.get(roles_p[pm[sg]], ()), off):
                    out.append((side, key, 'in content no pointer of the proven set reaches'))
                    continue
            if side == 'proven_only' and proven_reach is not None:
                if tseg >= 1000 and tseg - 1000 < len(proven.segments) and proven.segments[tseg - 1000].kind == C.K_GAP:
                    out.append((side, key, 'pointer into a gap page'))
                    continue
            if side == 'gen_only' and kn == 'q64' and tseg == 0 and toff < 0x100 and sg >= 0:
                out.append((side, key, 'small word of the earlier pass typed as a VA-0 address'))
                continue
            oseg = sg if side == 'proven_only' else (-1 if sg == -1 else pm.get(sg))       # the site in the other container
            if oseg is None:
                out.append((side, key, None))
                continue
            v = _value(other, oseg, off, k)
            if v is not None:
                vt = v[0] if side == 'proven_only' else ip.get(v[0], v[0])        # other container's segment index -> generated index space
                if side == 'proven_only':
                    vt = v[0]                                                   # the generated container is indexed by generated indices already
                if (vt, v[1]) == (tseg, toff):
                    out.append((side, key, 'value agrees: no relocation record on the other side'))
                    continue
            if (sg, off) in {(k_[0], k_[1]) for k_ in (sites['gen_only'] if side == 'proven_only' else sites['proven_only'])} and kn in ('shdr', 'esl', 'jmp'):
                out.append((side, key, 'corpus code placement'))
                continue
            out.append((side, key, None))
    return out


def report(cmp):
    L = []
    L.append('segment  gpu            kind(gen/proven)  body(gen/proven)   ' + '  '.join('%s' % c for c in ('corpus', 'unreached', 'both_unreached', 'wrong', 'omitted', 'address')))
    tot = collections.Counter()
    for s in cmp.segments:
        c = s['counts']
        tot.update(c)
        L.append('%-8d %-14x %d/%d               %#x/%#x       %s' % (s['index'], s['gpu'], s['kind_gen'], s['kind_proven'], s['body_gen'], s['body_proven'],
                                                                    '  '.join(str(c.get(k, 0)) for k in ('corpus', 'unreached', 'both_unreached', 'wrong', 'omitted'))))
    L.append('total differing bytes by class: %s' % dict(tot))
    L.append('user block fields that differ: %d' % len(cmp.user))
    for f, a, b in cmp.user:
        L.append('  %-28s generated %s  proven %s' % (f, a, b))
    st = cmp.sites
    L.append('relocation sites: %d in both, %d only in the proven set, %d only in the generated set' % (len(st['both']), len(st['proven_only']), len(st['gen_only'])))
    for k in st['proven_only']:
        L.append('  proven only: seg %d +0x%x %s -> seg %s +0x%x' % k)
    for k in st['gen_only']:
        L.append('  generated only: seg %d +0x%x %s -> seg %s +0x%x' % k)
    return L


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if len(argv) != 3:
        print(__doc__)
        return 2
    try:
        from . import pack
    except ImportError:
        import pack
    gen = C.Container.read(argv[0], strict=False)
    proven = C.Container.read(argv[1], strict=False)
    scene = scenecache.load(argv[2])
    print('\n'.join(report(compare(gen, proven, scene, {}))))
    return 0


if __name__ == '__main__':
    sys.exit(main())
