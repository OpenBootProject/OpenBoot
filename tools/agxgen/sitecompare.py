#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Relocation sites of the hardware-proven replay containers against the relocation sites agxgen derives (task E, second half).

    python3 -m tools.agxgen.sitecompare [--tsv PATH]

Every set of the replay directories (replay12, replay13, replay14: the .txt first line names the source scene directory) whose scene name also exists in corpus 3 is compared:
the container's sites are mapped to (role, offset) -> (target role, offset) with the SOURCE scene of the container (corpora differ, so only roles and offsets are compared, never
VAs), agxgen's sites are those of encode_pass of the corpus-3 decode of the same scene.  Only sites in ranges BOTH sides cover are compared: the container's sites inside
the ranges agxgen decodes (command, stream, records, descriptors, blobs), and agxgen's sites inside the stored data of the container's segments.  Nothing is fixed here:
the mismatches are listed (TSV: scene, set, side, where, offset, kind, target), `container_only` = the container has a site at that place and agxgen has none, `agxgen_only` the
reverse, `target_differs` = both have a site at that place but the targets differ (container target / agxgen target in `target`, kinds likewise; mostly pipeline-heap offsets that
differ between corpora when the container was made from corpus 1 or 2).  The offset of a container vdm6 site is moved by 4 to the address field of agxgen (the container
names the 8-byte word).
"""
import collections
import glob
import os
import re
import sys

try:
    from . import container as C, decode, scenecache, userblock, capture
except ImportError:
    import container as C, decode, scenecache, userblock, capture

REPLAY_DIRS = ('./scratch/agxcap-m5-2026-11-20/replay12', './scratch/agxcap-m5-2026-11-20/replay13', './scratch/agxcap-m5-2026-11-21/replay14')
DEFAULT_TSV = 'inventory/container-sites.tsv'
FIRST = re.compile(r'^(?:replay container of|set \S+ from) (\S+)')


def sets():
    """[(set name, rpl path, source scene dir)] of the replay directories that name a source scene directory"""
    out = []
    for d in REPLAY_DIRS:
        for txt in sorted(glob.glob(os.path.join(d, '*.txt'))):
            nm = os.path.splitext(os.path.basename(txt))[0]
            rpl = os.path.join(d, nm + '.rpl')
            if nm in ('INDEX', 'SURVEY') or not os.path.exists(rpl):
                continue
            with open(txt) as f:
                m = FIRST.match(f.readline())
            if m and os.path.isdir(m.group(1)):
                out.append((nm, rpl, m.group(1).rstrip('/')))
    return out


def _tgt(scene, va):
    y = scene.sym(va)
    return '%s+0x%x' % y if y else 'plain:0x%x' % va


def container_sites(rpl, src):
    """({(where role or 'command', offset, target): kind}, cover {role: [(lo, hi)]}) of a container, through the roles of its source scene"""
    c = C.Container.read(rpl, strict=False)
    sites = {}
    for r in c.relocs:
        if r.seg == -1:
            where, off = 'command', userblock.HDR_SIZE + r.off
        else:
            va = c.segments[r.seg].gpu + r.off
            y = src.sym(va)
            if y is None:
                continue
            where, off = y
        if r.kind == C.R_VDM6:
            off += 4            # the container site of a vdm6 pair is the 8-byte word, the address field of agxgen is its second word
        sites[(where, off, _tgt(src, r.target))] = C.KNAMES[r.kind]
    cover = collections.defaultdict(list)
    cover['command'].append((userblock.HDR_SIZE, userblock.HDR_SIZE + len(c.rec)))
    for s in c.segments:
        if s.body:
            a = src.alloc_at(s.gpu)
            if a is not None:
                lo = s.gpu - a.gpu + s.data_start
                cover[a.role].append((lo, lo + len(s.body)))
    return sites, cover


def agxgen_sites(scene3, p, img):
    sites = {}
    for st in img.sites:
        t = ('%s+0x%x' % (st.sym.role, st.sym.offset)) if st.sym is not None else 'plain:0x%x' % st.va
        sites[(st.where, st.offset, t)] = st.form
    ranges = collections.defaultdict(list)
    ranges['command'].append((0, len(img.command)))
    for role, off, data in img.pieces():
        ranges[role].append((off, off + len(data)))
    return sites, ranges


def _inside(ranges, where, off, width=1):
    return any(lo <= off and off + width <= hi for lo, hi in ranges.get(where, ()))


def compare(passes=None):
    """passes: optional {scene name: Pass} of the corpus-3 decodes (default: decode here).
    [(scene, set, side, where, offset, kind, target)] mismatches, and per-scene stats {(scene, set): (matched, container_only, agxgen_only, considered container)}"""
    rows, stats = [], {}
    root = scenecache.ROOTS['3']
    for nm, rpl, srcdir in sets():
        scene_name = os.path.basename(srcdir)
        d3 = os.path.join(root, scene_name)
        if not os.path.isdir(d3):
            continue
        s3 = scenecache.get(d3)
        if s3 is None:
            continue
        src = scenecache.get(srcdir) if os.path.abspath(srcdir) != os.path.abspath(d3) else s3
        if src is None:
            continue
        try:
            csites, cover = container_sites(rpl, src)
        except C.FormatError:
            continue
        p = passes[scene_name] if passes and scene_name in passes else decode.decode_pass(s3, s3.records[0])
        img = decode.encode_pass(p, decode.scene_addr_map(s3))
        asites, aranges = agxgen_sites(s3, p, img)
        cons_c = {k: v for k, v in csites.items() if _inside(aranges, k[0], k[1])}
        cons_a = {k: v for k, v in asites.items() if _inside(cover, k[0], k[1])}
        cw = {(k[0], k[1]): (k[2], v) for k, v in cons_c.items()}
        aw = {(k[0], k[1]): (k[2], v) for k, v in cons_a.items()}
        same = diff = 0
        for k in sorted(set(cw) | set(aw), key=str):
            if k in cw and k in aw:
                if cw[k][0] == aw[k][0]:
                    same += 1
                else:
                    diff += 1
                    rows.append((scene_name, nm, 'target_differs', k[0], k[1], '%s/%s' % (cw[k][1], aw[k][1]), '%s / %s' % (cw[k][0], aw[k][0])))
            elif k in cw:
                rows.append((scene_name, nm, 'container_only', k[0], k[1], cw[k][1], cw[k][0]))
            else:
                rows.append((scene_name, nm, 'agxgen_only', k[0], k[1], aw[k][1], aw[k][0]))
        stats[(scene_name, nm)] = (same, len(set(cw) - set(aw)), len(set(aw) - set(cw)), len(cw), diff)
    return rows, stats


def write_tsv(rows, path=DEFAULT_TSV):
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    with open(path, 'w') as f:
        f.write('scene\tset\tside\twhere\toffset\tkind\ttarget\n')
        for r in rows:
            f.write('\t'.join(str(x) if not isinstance(x, int) else '0x%x' % x for x in r) + '\n')


def main(argv=None):
    import argparse
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--tsv', default=DEFAULT_TSV)
    a = ap.parse_args(argv)
    rows, stats = compare()
    write_tsv(rows, a.tsv)
    kinds = collections.Counter((r[2], r[5]) for r in rows)
    print('%d sets compared, %d matched sites, %d target_differs, %d container_only, %d agxgen_only; wrote %s' % (
        len(stats), sum(v[0] for v in stats.values()), sum(v[4] for v in stats.values()), sum(v[1] for v in stats.values()), sum(v[2] for v in stats.values()), a.tsv))
    for k, n in sorted(kinds.items()):
        print('  %-15s %-6s %d' % (k[0], k[1], n))
    return 0


if __name__ == '__main__':
    sys.exit(main())
