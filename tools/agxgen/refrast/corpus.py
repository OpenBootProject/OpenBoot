# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Validation of the reference rasteriser against the captured corpus-3 scenes.

Ground truth = the capture program's own CPU read-back of the render target after the pass (rt-color<i>.bin, rt-depth.bin, rt-stencil.bin in the scene directory: the
bytes of the target in its format, row major, no padding; a multisample colour target with a resolve is read back from the resolve texture).  This is the REAL GPU output; no
framebuffer-compression decoding is involved (fbc.py is not needed).

    python3 -m tools.agxgen.refrast compare r2_t0 [r_tri ...]
    python3 -m tools.agxgen.refrast compare --all [--tsv PATH]
"""
import glob
import os
import re
import sys
import time

from .. import scenedesc
from . import pixfmt
from .image import CLASS_NAMES, EXACT, EDGE, APPROX
from . import pipeline
from .pipeline import render
from .texture import Unsupported

CAPTURE_ROOT = './scratch/agxcap-m5-2026-11-21/scenes3'
SCENE_DIR = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'scenes')
DEFAULT_TSV = 'inventory/refrast-corpus.tsv'


def scene_names():
    return sorted(os.path.basename(p)[:-5] for p in glob.glob(os.path.join(SCENE_DIR, '*.json')))


def load(name):
    return scenedesc.load(os.path.join(SCENE_DIR, name + '.json'))


def capture_file(name, img_name, desc=None):
    """read-back file of an image.  A colour target that renders into a mip level / array slice / cube face / 3-D plane is read back as rt-L<level>S<slice or plane>.bin"""
    cands = []
    if desc is not None and img_name.startswith('color'):
        att = [a for a in desc.targets.color if 'color%d' % a.index == img_name]
        if att and (att[0].level or att[0].slice or att[0].depth_plane or att[0].texture.type in ('2d_array', 'cube', '3d')):
            cands.append('L%dS%d' % (att[0].level, att[0].slice or att[0].depth_plane))
    cands.append(img_name)
    for c in cands:
        p = os.path.join(CAPTURE_ROOT, name, 'rt-%s.bin' % c)
        if os.path.exists(p):
            return p
    return None


def msrd_probes(name):
    """[(x, y, [packed sample words])] of the capture log's per-sample read-out lines (`msrd px(x,y)= w0 w1 ...`, pack_float_to_unorm4x8 of each sample)"""
    out = []
    try:
        for l in open(os.path.join(CAPTURE_ROOT, name, 'stdout.txt'), errors='replace'):
            m = re.search(r'msrd px\((\d+),(\d+)\)=((?: [0-9a-f]{8})+)', l)
            if m:
                out.append((int(m.group(1)), int(m.group(2)), [int(w, 16) for w in m.group(3).split()]))
    except OSError:
        pass
    return out


def compare_msrd(img, probes):
    """compare the per-sample values of a multisample colour image with the logged read-out words (only 8-bit unorm targets; the words are R | G << 8 | B << 16 | A << 24)"""
    st = {'exact': [0, 0], 'edge': [0, 0], 'approx': [0, 0], 'undef': 0}
    mism = []
    maxerr = {'exact': 0.0, 'edge': 0.0, 'approx': 0.0}
    fm = pixfmt.FORMATS[img.fmt]
    for x, y, words in probes:
        i = y * img.width + x
        cn = CLASS_NAMES[img.conf[i]]
        for s, w in enumerate(words):
            if s >= len(img.sample_px):
                continue
            got = int.from_bytes(fm.encode(img.sample_px[s][i]), 'little')
            exp = w if img.fmt != 'bgra8_unorm' else w
            st[cn][1] += 1
            if got == exp:
                st[cn][0] += 1
            else:
                maxerr[cn] = 255.0
                mism.append((i, img.conf[i], 255.0))
    return {'stats': st, 'maxerr': maxerr, 'mism': mism, 'w': img.width, 'h': img.height}


def _chan_error(img, got_b, exp_b, i):
    """max channel error between pixel i of the rasteriser (decoded value) and of the capture, in integer storage units for the normalised / integer formats, absolute for floats"""
    bpp = img.bpp()
    gb, eb = got_b[i * bpp:(i + 1) * bpp], exp_b[i * bpp:(i + 1) * bpp]
    if img.kind == 'color':
        fm = pixfmt.FORMATS[img.fmt]
        a, b = fm.decode(gb), fm.decode(eb)
        scale = ((1 << fm.bits) - 1 if fm.kind == 'unorm' else (1 << (fm.bits - 1)) - 1 if fm.kind == 'snorm' else 1) if not fm.packed else 1023
        err = 0.0
        for k in range(4):
            if a[k] != b[k]:
                x = abs(a[k] - b[k])
                err = max(err, x if x != x else x * scale)
        return err
    if img.kind == 'depth':
        if img.fmt == 'depth16_unorm':
            return abs(int.from_bytes(gb, 'little') - int.from_bytes(eb, 'little'))
        import struct
        return abs(struct.unpack('<f', gb)[0] - struct.unpack('<f', eb)[0])
    return abs(gb[0] - eb[0])


def compare_image(img, cap_bytes):
    """-> dict of statistics; classes: exact / edge / approx / undef"""
    bpp = img.bpp()
    n = img.width * img.height
    got = img.to_bytes()
    st = {c: [0, 0] for c in ('exact', 'edge', 'approx')}
    st['undef'] = 0
    maxerr = {'exact': 0.0, 'edge': 0.0, 'approx': 0.0}
    mism = []
    mask = img.mask_bytes()
    if got == cap_bytes:                     # fast path: nothing differs
        for cn, k in (('exact', 0), ('edge', 1), ('approx', 2)):
            st[cn] = [mask.count(k), mask.count(k)]
        st['undef'] = mask.count(3)
        return {'stats': st, 'maxerr': maxerr, 'mism': mism, 'w': img.width, 'h': img.height}
    for i in range(n):
        m = mask[i]
        if m == 3:
            st['undef'] += 1
            continue
        cn = CLASS_NAMES[m]
        st[cn][1] += 1
        if got[i * bpp:(i + 1) * bpp] == cap_bytes[i * bpp:(i + 1) * bpp]:
            st[cn][0] += 1
        else:
            e = _chan_error(img, got, cap_bytes, i)
            maxerr[cn] = max(maxerr[cn], e)
            mism.append((i, m, e))
    return {'stats': st, 'maxerr': maxerr, 'mism': mism, 'w': img.width, 'h': img.height}


def ascii_diff(img, res, limit=64):
    """small ASCII map: '.' equal exact, ',' equal edge, 'x' mismatch edge, 'X' mismatch exact, 'a' / 'A' approx, ' ' undefined"""
    w, h = img.width, img.height
    if w > limit or h > limit:
        return ''
    mm = {i: (m, e) for i, m, e in res['mism']}
    mask = img.mask_bytes()
    rows = []
    for y in range(h):
        row = []
        for x in range(w):
            i = y * w + x
            m = mask[i]
            if m == 3:
                row.append(' ')
            elif i in mm:
                row.append({0: 'X', 1: 'x', 2: 'A'}[m])
            else:
                row.append({0: '.', 1: ',', 2: 'a'}[m])
        rows.append(''.join(row))
    return '\n'.join(rows)


def compare_scene(name, want_maps=False):
    """-> dict(scene, status, features, images {img name: result}, seconds).  status: OK (every exact-class pixel equal) | EXACT_MISMATCH | UNSUPPORTED | NO_CAPTURE | NOT_COMPARABLE"""
    r = {'scene': name, 'status': None, 'missing': '', 'images': {}, 'secs': 0.0}
    t0 = time.time()
    try:
        desc = load(name)
        out = render(desc)
    except Unsupported as e:
        r.update(status='UNSUPPORTED', missing=e.feature + ((': ' + e.detail) if e.detail else ''))
        r['secs'] = time.time() - t0
        return r
    r['secs'] = time.time() - t0
    nbad = 0
    ncmp = 0
    skipped = []
    for iname, img in out.items():
        cap = capture_file(name, iname, desc)
        if not img.resolved:
            pr = msrd_probes(name) if (iname.startswith('color') and getattr(img, 'sample_px', None) and img.fmt == 'rgba8_unorm') else []
            if pr:
                res = compare_msrd(img, pr)
                r['images'][iname + '.msrd'] = res
                ncmp += 1
                if res['stats']['exact'][0] != res['stats']['exact'][1]:
                    nbad += 1
                skipped.append('%s: multisample surface stored without resolve: compared at the %d probe pixels of the capture log only' % (iname, len(pr)))
            else:
                skipped.append('%s: multisample surface stored without resolve and no per-sample probes' % iname)
            continue
        if cap is None:
            skipped.append('%s: no read-back file in the capture' % iname)
            continue
        data = open(cap, 'rb').read()
        if len(data) != img.width * img.height * img.bpp():
            skipped.append('%s: read-back has %d bytes, expected %d' % (iname, len(data), img.width * img.height * img.bpp()))
            continue
        res = compare_image(img, data)
        res['image'] = img
        r['images'][iname] = res
        ncmp += 1
        if res['stats']['exact'][0] != res['stats']['exact'][1]:
            nbad += 1
    r['skipped'] = skipped
    if ncmp == 0:
        r['status'] = 'NOT_COMPARABLE'
        r['missing'] = '; '.join(skipped)
    else:
        r['status'] = 'EXACT_MISMATCH' if nbad else 'OK'
    return r


def summarize(r):
    ex = [0, 0]
    ed = [0, 0]
    ap = [0, 0]
    me = 0.0
    for res in r['images'].values():
        for k, acc in (('exact', ex), ('edge', ed), ('approx', ap)):
            acc[0] += res['stats'][k][0]
            acc[1] += res['stats'][k][1]
        me = max(me, *res['maxerr'].values())
    return ex, ed, ap, me


TSV_HEAD = 'scene\tstatus\texact_equal\texact_total\tedge_equal\tedge_total\tapprox_equal\tapprox_total\tmax_error\tmissing_feature\n'


def tsv_row(r):
    if r['images']:
        ex, ed, ap, me = summarize(r)
        return '%s\t%s\t%d\t%d\t%d\t%d\t%d\t%d\t%g\t%s\n' % (r['scene'], r['status'], ex[0], ex[1], ed[0], ed[1], ap[0], ap[1], me, r.get('missing', ''))
    return '%s\t%s\t\t\t\t\t\t\t\t%s\n' % (r['scene'], r['status'], r.get('missing', ''))


def main(argv=None):
    import argparse
    ap = argparse.ArgumentParser(prog='refrast compare')
    ap.add_argument('scenes', nargs='*')
    ap.add_argument('--all', action='store_true')
    ap.add_argument('--tsv', nargs='?', const=DEFAULT_TSV, default=None, help='write the table (default path: the inventory directory)')
    ap.add_argument('--max-fragments', type=int, help='raise the work cap on covered + band pixels (default %d; the 2048x2048 procedural scenes need 1.5M .. 5M and a minute each)' % pipeline.MAX_FRAGMENTS)
    ap.add_argument('--max-vertices', type=int, help='raise the work cap on vertices of a draw (default %d)' % pipeline.MAX_VERTICES)
    ap.add_argument('--maps', action='store_true', help='print the ASCII diff map of every image with mismatches')
    a = ap.parse_args(argv)
    if a.max_fragments:
        pipeline.MAX_FRAGMENTS = a.max_fragments
    if a.max_vertices:
        pipeline.MAX_VERTICES = a.max_vertices
    names = scene_names() if a.all else a.scenes
    if not names:
        ap.error('give scene names or --all')
    rows = []
    results = []
    for n in names:
        r = compare_scene(n)
        results.append(r)
        if r['images']:
            ex, ed, apx, me = summarize(r)
            print('%-28s %-14s exact %d/%d  edge %d/%d  approx %d/%d  maxerr %g  (%.1fs)' % (n, r['status'], ex[0], ex[1], ed[0], ed[1], apx[0], apx[1], me, r['secs']))
            if a.maps or len(names) == 1:
                for iname, res in r['images'].items():
                    if res['mism'] and 'image' in res:
                        print('  %s: mismatch map (X exact, x edge, A approx; . , a equal)' % iname)
                        print('\n'.join('    ' + l for l in ascii_diff(res['image'], res).split('\n')))
        else:
            print('%-28s %-14s %s' % (n, r['status'], r['missing']))
        rows.append(tsv_row(r))
    st = {}
    for r in results:
        st[r['status']] = st.get(r['status'], 0) + 1
    print('summary: ' + ', '.join('%s %d' % kv for kv in sorted(st.items())))
    if a.tsv:
        with open(a.tsv, 'w') as f:
            f.write(TSV_HEAD)
            f.writelines(rows)
        print('wrote', a.tsv)
    return 0 if not st.get('EXACT_MISMATCH') else 1


if __name__ == '__main__':
    sys.exit(main())
