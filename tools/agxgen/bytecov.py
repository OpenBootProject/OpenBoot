#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen byte coverage of a built pass against a capture (M2 acceptance b): which non-zero bytes of the captured pass the built image produces.

    coverage(built, scene, rolemap) -> Coverage       the built pass encoded with the CAPTURE's address map, compared byte by byte with the before-pass dump (d000)
    report(cov) -> [str]                              per role: non-zero captured bytes, bytes reproduced, percent; every missing run with its class

Classes of a captured non-zero byte the built image does not produce:
  unreached  in a device allocation (USC heap, ETAB, constants heap, pipeline heap, VA-0 table) OUTSIDE every range that a pointer of the CAPTURE's own pass reaches (reach.py: the closure over the
             typed pointers of the capture and the relocation forms inside the opaque items it reaches; programs compiled for other variants, driver tables).  A byte INSIDE a reached range that the
             built image lacks is `missing`, in any role
  stale      in a pool of an earlier pass (scenes with a prefill pass; none for r2_t0 / r_tri)
  missing    in a pool of the pass: a genuinely missing object
  differs    the built image has another non-zero value there
The render target is compared against its documented pre-pass image (zero data, raw tag over the tag plane).
"""
import collections
import struct
import sys

try:
    from . import decode as DEC, fbc, layout as L, pack, reach as RCH, scenedesc, userblock
except ImportError:
    import fbc, pack, scenedesc, userblock
    import decode as DEC
    import layout as L
    import reach as RCH

DEVICE = (L.USC_HEAP, L.ETAB, L.CONST_TABLE, L.PIPE_HEAP, L.DRVPOOL58, L.VA0)


class Coverage(object):
    def __init__(self):
        self.roles = collections.OrderedDict()      # role -> dict(nonzero, reproduced, runs=[(offset, length, class)], extra=[(offset, length)])
        self.packed_pool = None

    def total(self):
        n = sum(r['nonzero'] for r in self.roles.values())
        k = sum(r['reproduced'] for r in self.roles.values())
        return n, k


def _runs(mask):
    out, i = [], 0
    while i < len(mask):
        if mask[i]:
            j = i
            while j < len(mask) and mask[j]:
                j += 1
            out.append((i, j - i))
            i = j
        else:
            i += 1
    return out


def classify(role, scene_is_prefill=False, reached=True):
    """class of a captured non-zero byte the built image lacks; reached = the capture's own closure reaches it (reach.py).  Only a device byte outside every reached range is `unreached`"""
    if role in DEVICE and not reached:
        return 'unreached'
    if scene_is_prefill:
        return 'stale'
    return 'missing'


def prefill_overlay(built, role, mine_b):
    """the pre-pass image the monitor writes from the .exp for a render target that is a sub-range of a device allocation (the raw tag plane of a small colour / depth / stencil target in the
    constants heap): those bytes are produced by the set, not by a pool object"""
    out = bytearray(mine_b)
    for rt in (built.rt, built.depth_rt):
        if rt is None or not rt.get('subrange') or rt['role'] != role or role != L.CONST_TABLE:
            continue
        if rt is built.depth_rt:
            runs = [(o, n, fill) for (o, n, fill) in rt['runs']]
        else:
            fmt = built.plan.fmt
            runs = [(rt['data'], rt['tag'], fmt.tag_fill)]
        for o, n, fill in runs:
            for k in range(rt['offset'] + o, min(len(out), rt['offset'] + o + n)):
                if not out[k]:
                    out[k] = fill
    return bytes(out)


def coverage(built, scene, rolemap, ignore_user=((0x810, 4),), cap_pass=None, prefix=None):
    """ignore_user: user-block byte ranges (offset, length) not compared (pass_id: a per-submission id).  cap_pass: the decoded canonical pass of the capture (decoded here when missing);
    prefix: {role: length} of a device prefix variant of the capture (blobstore bundle.unreached['variant_prefix'])"""
    cov = Coverage()
    am = L.canon_addr_map(scene, rolemap)
    bam = built.layout.addr_map()
    for r_, va_ in bam.items():                     # a pool of the earlier pass that the later pass never names (its ESL_V pool after a pass without kernels): the capture's vocabulary calls it a scratch pool, the built image keeps its layout role
        am.setdefault(r_, va_)
    pi = pack.pool_image(built, am)
    cov.packed_pool = pi
    cp = cap_pass or DEC.decode_pass(scene, canonical=True)
    csp, cptrs, cscan = RCH.capture_space(scene, rolemap, am, DEC.encode_pass(cp, am), prefix, RCH.buffer_cuts(built))
    cov.cap_space = csp
    cov.cap_reach = RCH.closure(csp, cptrs, cscan)
    cov.dangling = RCH.new_dangling(RCH.built_reach(built, pi), cov.cap_reach)
    inv = {v: k for k, v in rolemap.items()}
    # command: header + user block + trailer
    rec = scene.records[0]
    cap = struct.pack('<II', 0x10000, rec.S) + rec.header + rec.user + rec.trailer
    mine = pi.command
    mask = bytearray(len(cap))
    for i, (a, b) in enumerate(zip(cap, mine)):
        mask[i] = 1 if a else 0
    for off, n in ignore_user:
        lo = userblock.HDR_SIZE + off
        mask[lo:lo + n] = bytes(n)
    nz = sum(mask)
    ok = sum(1 for i in range(len(cap)) if mask[i] and cap[i] == mine[i])
    miss = [(o, n, 'differs') for o, n in _runs([1 if mask[i] and cap[i] != mine[i] else 0 for i in range(len(cap))])]
    cov.roles['command'] = dict(nonzero=nz, reproduced=ok, runs=miss, extra=[])
    for a in sorted(scene.allocs, key=lambda a: a.gpu):
        role = rolemap[a.role]
        data = scene.read(a.gpu, a.size) or b''
        if role not in pi.pools and role.startswith('SCRATCH'):
            alias = [r_ for r_ in pi.pools if bam.get(r_) == a.gpu]
            if alias:
                role = alias[0]
        if role.startswith('X_') and getattr(built.plan, 'ms_only', False):      # the 1x texture the harness created and did not attach (description: spare_resolve): the capture's vocabulary calls the allocation X_<va>, the layout RT_COLOR0
            alias = [r_ for r_ in bam if r_.startswith('RT_COLOR') and bam.get(r_) == a.gpu]
            if alias:
                role = alias[0]
        if role.startswith('RT_'):
            isz = built.depth_rt is not None and role == built.depth_rt['role']
            rtd = built.depth_rt if isz else built.rt
            d, t = fbc.prefill(rtd['width'], rtd['height'], 70 if isz else scenedesc.FORMATS.get(rtd['format'], 70))          # zero data, the raw tag of the format (depth planes: 4-byte, 0x7f)
            if not rtd.get('compressed', True):
                t = b''
            lay_ = getattr(built.plan, 'layers', 1)
            if lay_ > 1 and not isz:                  # rule layered_target: every slice's data zero, the raw tag plane of every slice after all the slices
                d, t = bytes(len(d) * lay_), bytes(t) * lay_
            mine_b = (bytes(d) + bytes(t))[:len(data)]
            mine_b += bytes(len(data) - len(mine_b))
            pre = getattr(built, 'pre_images', None) or {}
            if role in pre:                           # a pass after an earlier pass (prefill.py): the target holds what the earlier pass left in it
                mine_b = (bytes(pre[role]) + bytes(len(data)))[:len(data)]
            if isz and built.plan.zls is not None and built.plan.zls[2] is not None:       # stencil plane: zero data, raw tag 0x1f (1 byte per pixel)
                z = built.plan.zls
                mine_b = bytearray(mine_b)
                mine_b[z[2] + z[3]:z[2] + z[3] + z[4]] = bytes([0x1f]) * z[4]
                mine_b = bytes(mine_b)
        else:
            mine_b = bytes(pi.pools[role]) if role in pi.pools else bytes(len(data))
            mine_b = prefill_overlay(built, role, mine_b) if role in DEVICE else mine_b
        nz = ok = 0
        extra = []
        cls = collections.defaultdict(bytearray)
        e = bytearray(len(data))
        rv = cov.cap_reach.ranges.get(role, ())
        for i in range(min(len(data), len(mine_b))):
            c, b = data[i], mine_b[i]
            if c:
                nz += 1
                if b == c:
                    ok += 1
                else:
                    k = 'differs' if b else classify(role, False, RCH.inside(rv, i))      # a byte the builder wrote as zero where the capture is non-zero differs as well
                    if k != 'differs' and role in pi.written and i < len(pi.written[role]) and pi.written[role][i]:
                        k = 'differs'
                    cls[k] = cls[k] or bytearray(len(data))
                    cls[k][i] = 1
            elif b:
                e[i] = 1
        runs = sorted((o, n, k) for k, mk in cls.items() for o, n in _runs(mk))
        if nz or any(e):
            cov.roles[role] = dict(nonzero=nz, reproduced=ok, runs=runs, extra=_runs(e))
    return cov


def report(cov):
    lines = ['%-14s %9s %10s %7s' % ('role', 'nonzero', 'reproduced', 'percent')]
    for role, r in cov.roles.items():
        if r['nonzero'] or r['extra']:
            lines.append('%-14s %9d %10d %6.1f%%' % (role, r['nonzero'], r['reproduced'], 100.0 * r['reproduced'] / r['nonzero'] if r['nonzero'] else 100.0))
    n, k = cov.total()
    lines.append('%-14s %9d %10d %6.1f%%' % ('total', n, k, 100.0 * k / n if n else 100.0))
    byclass = collections.Counter()
    for role, r in cov.roles.items():
        for o, n_, c in r['runs']:
            byclass[(role, c)] += n_
    lines.append('')
    lines.append('captured non-zero bytes not produced, by role and class:')
    for (role, c), n_ in sorted(byclass.items()):
        lines.append('  %-14s %-10s %6d bytes' % (role, c, n_))
    for role, r in cov.roles.items():
        for o, n_, c in r['runs']:
            if c != 'unreached' or n_ < 0:
                lines.append('  %s+0x%x len 0x%x %s' % (role, o, n_, c))
        for o, n_ in r['extra']:
            lines.append('  %s+0x%x len 0x%x EXTRA: built non-zero, capture zero' % (role, o, n_))
    return lines
