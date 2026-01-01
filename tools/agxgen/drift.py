#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen hand-over drift check: every CURRENT set of the index (./scratch/agxgen/all/index.tsv) is rebuilt with the code of this tree and compared with its files on disk.

    python3 -m tools.agxgen.drift [--index ./scratch/agxgen/all/index.tsv] [--only name,name] [--root ./scratch/agxgen]

A hand-over file the hardware run runs must be what the code builds (m5b-report.md: eight m4 sets were written before two deliberate rule corrections and never rewritten, so for a day
the code and the files disagreed unnoticed).  Compared per set: every file of the set except the .txt / .json listings (.rpl .crc .exp, .rgba .mask .depth.* .stencil.* where the batch writes them); the .txt / .json listings carry wording
that changes with the code (notes) and are not compared.  A set that cannot be rebuilt by this tool is listed with the reason (REBUILDERS), never skipped silently.

rebuild_files(row, tmp, store) -> {extension: bytes} or raises Unrebuildable(reason);  drift(rows, root) -> [(name, directory, [differing file extensions], first differing .rpl offset)]
"""
import argparse
import glob
import os
import re
import sys
import tempfile

try:
    from . import blobstore, gensets, scoreboard as SB
except ImportError:
    import blobstore
    import gensets
    import scoreboard as SB

ROOT = './scratch/agxgen'
INDEX = ROOT + '/all/index.tsv'
# rows this tool cannot rebuild: the m2 variants were made by the first (M2) driver, which is not in the tree; their description is not stored
UNREBUILDABLE = {
    'gen_t0_cc': 'm2 variant (clear colour override of r2_t0): written by the M2 driver, no description file in the batch directory',
    'gen_t0_vp': 'm2 variant (viewport override of r2_t0): written by the M2 driver, no description file in the batch directory',
    'gen_t0_cc2': 'm2 variant (second clear colour override of r2_t0): written by the M2 driver, no description file in the batch directory',
    'gen_t0_dev': 'm2 variant (device-mode copy of r2_t0): written by the M2 driver, no description file in the batch directory',
    'gen_rtri_dev': 'm2 variant (device-mode copy of r_tri): written by the M2 driver, no description file in the batch directory',
}


class Unrebuildable(Exception):
    pass


def read_index(path=INDEX):
    with open(path) as f:
        head = f.readline().rstrip('\n').split('\t')
        return [dict(zip(head, line.rstrip('\n').split('\t'))) for line in f if line.strip()]


def _read_files(base):
    out = {}
    for p in glob.glob(glob.escape(base) + '.*'):
        e = p[len(base) + 1:]
        if e not in ('txt', 'json', 'exp.codec') and not e.endswith('pix'):          # .pix: pixel-verdict data written by m5c from .rgba / .mask, checked in test_pixel
            out[e] = open(p, 'rb').read()
    return out


def _counterpart_table():
    """{gen name: (scene, proven, desc)}"""
    return {gensets.gen_name(p): (sc, p, t) for p, sc, t in reversed(gensets.proven_index())}


def rebuild_files(row, tmp, store=None, counterparts=None):
    """files of one index row as the code builds them today"""
    name, d = row['name'], row['directory']
    store = store or blobstore.Store().load()
    if name in UNREBUILDABLE:
        raise Unrebuildable(UNREBUILDABLE[name])
    if d == 'm4' or (d in ('m5a', 'm5b', 'm5c', 'm5d') and name.startswith('gen_c_')):
        try:
            from .m4 import run as M4RUN
        except ImportError:
            from m4 import run as M4RUN
        suffix = (re.search(r'_r\d+$', name) or [''])[0] if d != 'm4' else ''
        M4RUN.write_combo(re.sub(r'_r\d+$', '', name)[len('gen_c_'):], tmp, check=False, suffix=suffix)
        return _read_files(os.path.join(tmp, name))
    if d == 'm4b' or (d in ('m5a', 'm5b', 'm5c', 'm5d') and name.startswith('gen_c2_')):
        try:
            from .m4b import run as M4BRUN
        except ImportError:
            from m4b import run as M4BRUN
        suffix = (re.search(r'_r\d+$', name) or [''])[0] if d != 'm4b' else ''
        M4BRUN.write_spec(re.sub(r'_r\d+$', '', name)[len('gen_c2_'):], tmp, check=False, suffix=suffix)
        return _read_files(os.path.join(tmp, name))
    if name.startswith('gen_sz_'):
        try:
            from . import sz
        except ImportError:
            import sz
        sp = sz.SPECS.get(name)
        if sp is None:
            try:
                from . import m5a
            except ImportError:
                import m5a
            sp = m5a.specs().get(name)
        if sp is None:
            raise Unrebuildable('no size-ladder spec for ' + name)
        sz.write_set(sz.make(sp, store), tmp)
        return _read_files(os.path.join(tmp, name))
    ct = counterparts or _counterpart_table()
    base = name if name in ct else re.sub(r'_r\d+$', '', name)
    if base in ct:
        scene, proven, text = ct[base]
        g = gensets.one(scene, proven, text, store, tmp, write=True, name=name)
        if not g['files']:
            raise Unrebuildable('gensets.one wrote no files: %s' % (g['hold'] or g['compared_why']))
        return _read_files(os.path.join(tmp, name))
    if name in ('gen_t0', 'gen_rtri'):
        raise Unrebuildable('m2 control set: built by the M2 driver from the captured containers')
    raise Unrebuildable('no rebuild path for kind %r in %s' % (row.get('kind'), d))


def first_diff(a, b):
    n = min(len(a), len(b))
    for i in range(n):
        if a[i] != b[i]:
            return i
    return n if len(a) != len(b) else None


def compare(row, root=ROOT, store=None, counterparts=None):
    """(status, detail): 'same' | 'drift' | 'unrebuildable'; detail = [extensions] / reason"""
    with tempfile.TemporaryDirectory(prefix='agxgen-drift-') as tmp:
        try:
            new = rebuild_files(row, tmp, store, counterparts)
        except Unrebuildable as e:
            return 'unrebuildable', str(e)
        disk = _read_files(os.path.join(root, row['directory'], row['name']))
        bad = [e for e in sorted(disk) if new.get(e) != disk[e]]
        missing = [e for e in ('rpl', 'crc', 'exp') if e in disk and e not in new]
        if bad or missing:
            return 'drift', bad + ['missing:' + e for e in missing] + (['rpl@%#x' % first_diff(new['rpl'], disk['rpl'])] if 'rpl' in bad else [])
        return 'same', []


# ---------------------------------------------------------------- the s1 / s2 batches (render sets with compiler-made code): not rows of all/index.tsv, registered here so that the drift test covers them
BATCH_CODE_DIRS = {'s1': './scratch/agx3c-build/s1', 's2': './scratch/agx3c-build/s2'}
BATCH_EXTS = ('.rpl', '.crc', '.exp')
BATCH_PIXEL_EXTS = ('.exp', '.rgba', '.mask')


def batch_names(batch, root=ROOT):
    """set names of a batch in the order of its sets-rows.txt ([] when the batch is not written)"""
    p = os.path.join(root, batch, 'sets-rows.txt')
    if not os.path.exists(p):
        return []
    return [l.split('\t')[1] for l in open(p).read().splitlines() if l.strip()]


def batch_rebuild(batch, scratch, code_dir=None):
    """build the batch into `scratch` with this tree's code (s1b.run / s2b.run without publishing); returns the scratch directory"""
    code_dir = code_dir or BATCH_CODE_DIRS[batch]
    if not os.path.isdir(code_dir):
        raise Unrebuildable('compiler delivery directory %s missing' % code_dir)
    try:
        from .refrast import shaders as RS
    except ImportError:
        from refrast import shaders as RS
    saved = {n: dict(e) for n, e in RS.REGISTRY.items()}              # the batch builders register their evaluators (fs_s1_*, fs_s2_*): leave the registry as it was
    try:
        if batch == 's1':
            try:
                from . import s1b
            except ImportError:
                import s1b
            s1b.run(code_dir, None, scratch)
        elif batch == 's2':
            try:
                from . import s2b
            except ImportError:
                import s2b
            s2b.run(code_dir, None, scratch)
        else:
            raise Unrebuildable('no batch %r' % batch)
    finally:
        RS.REGISTRY.clear()
        RS.REGISTRY.update(saved)
    return scratch


def batch_compare(batch, scratch, root=ROOT):
    """[(set name, status, detail)] comparing every file of every set of the batch on disk (.rpl .crc .exp and pixel/.exp .rgba .mask) with the rebuild in `scratch`.  s1 keeps its spike pair
    under scratch/spike"""
    out = []
    for name in batch_names(batch, root):
        bad = []
        for ext in BATCH_EXTS:
            disk = os.path.join(root, batch, name + ext)
            new = [p for p in (os.path.join(scratch, name + ext), os.path.join(scratch, 'spike', name + ext)) if os.path.exists(p)]
            if not os.path.exists(disk) or not new:
                bad.append('missing:' + ext)
            elif open(disk, 'rb').read() != open(new[0], 'rb').read():
                bad.append(ext)
        for ext in BATCH_PIXEL_EXTS:
            disk = os.path.join(root, batch, 'pixel', name + ext)
            new = [p for p in (os.path.join(scratch, 'pixel', name + ext), os.path.join(scratch, 'spike', 'pixel', name + ext)) if os.path.exists(p)]
            if os.path.exists(disk) and new and open(disk, 'rb').read() != open(new[0], 'rb').read():
                bad.append('pixel/' + ext)
            elif os.path.exists(disk) and not new:
                bad.append('pixel/missing:' + ext)
        out.append((name, 'drift' if bad else 'same', bad))
    return out


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('--index', default=INDEX)
    ap.add_argument('--root', default=ROOT)
    ap.add_argument('--only', default='')
    a = ap.parse_args(argv)
    store = blobstore.Store().load()
    ct = _counterpart_table()
    only = set(filter(None, a.only.split(',')))
    res = {}
    for row in read_index(a.index):
        if only and row['name'] not in only:
            continue
        try:
            st, det = compare(row, a.root, store, ct)
        except Exception as e:
            st, det = 'error', '%s: %s' % (type(e).__name__, str(e)[:120])
        res[row['name']] = (row['directory'], st, det)
        if st != 'same':
            print('%-8s %-45s %-14s %s' % (row['directory'], row['name'], st, det))
    from collections import Counter
    print(Counter(v[1] for v in res.values()))
    return 0


if __name__ == '__main__':
    sys.exit(main())
