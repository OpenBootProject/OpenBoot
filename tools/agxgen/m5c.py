#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen m5c: pixel-verdict data for every generated set without a capture counterpart, and the offline triage of the first hardware run's JUDGE sets.

    python3 -m tools.agxgen.m5c pix   [--all ./scratch/agxgen/all]            write <name>.pix next to the set's files (its batch directory) and link it into all/sets/; write all/pixel.tsv
    python3 -m tools.agxgen.m5c judge [--logs <console.log>...] [--table <RESULTS-table.tsv>] [--out all/judge-offline.tsv]
    python3 -m tools.agxgen.m5c patch [--driver <regress.py>] [--out all/sets-pixel.patch]

`pix` adds files only (no existing file is rewritten); the set ids are not touched (setindex --pin of the same index reproduces every id, checked in tests/test_setindex.py and by the report).
"""
import argparse
import collections
import csv
import difflib
import glob
import os
import re
import sys

try:
    from . import byteband, container as C, pixel as P
except ImportError:
    import byteband
    import container as C
    import pixel as P

ALL = './scratch/agxgen/all'
ROOT = './scratch/agxgen'
UEFI = '<repo>'
RUNS = UEFI + '/hw/runs'
TABLE = 'RESULTS-table.tsv'
DRIVER = 'regress.py'


def index_rows(all_dir=ALL):
    with open(os.path.join(all_dir, 'index.tsv')) as f:
        return list(csv.DictReader(f, delimiter='\t'))


DERIVED = ('gen_t0_cc2',)       # no refrast image: its .exp is a capture dump (r2_t0) with the background recoloured; the picture is the codec decode of that .exp, every pixel exact


def derive_picture(all_dir, name):
    """<name>.mask (all exact) next to the set's files, and <name>.rgba (AGXRGB01) when it is missing, from the codec decode of its .exp (colour target 0, rgba8); an existing .rgba must equal that decode"""
    import struct
    import zlib
    try:
        from . import fbc
    except ImportError:
        import fbc
    sd = os.path.join(all_dir, 'sets')
    src = os.path.dirname(os.path.realpath('%s/%s.exp' % (sd, name)))
    t = C.Expected.read('%s/%s.exp' % (sd, name), strict=False).targets[0]
    assert t.name == 'color0' and t.fmt == 70
    img, _ = fbc.decode(t.post, t.w, t.h, t.fmt)
    if not os.path.exists('%s/%s.rgba' % (src, name)):
        with open('%s/%s.rgba' % (src, name), 'wb') as f:
            f.write(b'AGXRGB01' + struct.pack('<6I', 1, t.w, t.h, 0, 0x20, zlib.crc32(img) & 0xffffffff) + img)
    else:
        assert P.read_rgba('%s/%s.rgba' % (src, name)) == (t.w, t.h, img), 'the existing .rgba is not the decode of the .exp'
    with open('%s/%s.mask' % (src, name), 'wb') as f:
        f.write(b'AGXMSK01' + struct.pack('<3I', t.w, t.h, 0) + bytes(t.w * t.h))
    for ext in ('rgba', 'mask'):
        lk = '%s/%s.%s' % (sd, name, ext)
        if not os.path.lexists(lk):
            os.symlink('%s/%s.%s' % (src, name, ext), lk)


def pixel_rows(all_dir=ALL):
    """index rows of the sets that need pixel data: no capture counterpart, and a .rgba + .mask of their own"""
    out = []
    for r in index_rows(all_dir):
        if r['kind'] == 'capture counterpart':
            continue
        sd = os.path.join(all_dir, 'sets')
        if os.path.exists('%s/%s.rgba' % (sd, r['name'])) and os.path.exists('%s/%s.mask' % (sd, r['name'])):
            out.append(r)
    return out


# ---------------------------------------------------------------- pix
def pix_stats(sets_dir, name):
    w, h, px = P.read_rgba('%s/%s.rgba' % (sets_dir, name))
    mask = P.read_mask('%s/%s.mask' % (sets_dir, name), w, h)
    d = P.read_pix_text(P.make_pix(name, w, h, px, mask))
    exp = C.Expected.read('%s/%s.exp' % (sets_dir, name), strict=False)
    fmt = next((t.fmt for t in exp.targets if t.name == 'color0'), 70)
    ncol = max((len(x['all']) for x in d['wins']), default=0)
    over = [x for x in d['wins'] if len(x['all']) > P.MAXCLS]
    unver = sum(sum(x['all'].values()) - sum(sorted(x['all'].values(), reverse=True)[:P.MAXCLS]) for x in over)       # pixels of those windows that print as '#'
    return dict(w=w, h=h, fmt=fmt, classes=d['classes'], colours=len(d['total_all']), windows=len(d['wins']), max_win_colours=ncol, win_over=len(over), exact_unverifiable=unver)


def write_pix(all_dir=ALL):
    sd = os.path.join(all_dir, 'sets')
    for n in DERIVED:
        if not (os.path.lexists('%s/%s.rgba' % (sd, n)) and os.path.lexists('%s/%s.mask' % (sd, n))):
            derive_picture(all_dir, n)
    rows = pixel_rows(all_dir)
    new = 0
    out = []
    for r in rows:
        n = r['name']
        src = os.path.dirname(os.path.realpath('%s/%s.rgba' % (sd, n)))
        pp = '%s/%s.pix' % (src, n)
        if not os.path.exists(pp):
            P.write_set_pix(sd, n, src)
            new += 1
        lk = '%s/%s.pix' % (sd, n)
        if not os.path.lexists(lk):
            os.symlink(pp, lk)
        s = pix_stats(sd, n)
        out.append((r['id'], n, r['directory'], r['kind'], s))
    nplane = 0
    for r in index_rows(all_dir):
        for kind in ('depth', 'stencil'):
            n = r['name']
            if not os.path.exists('%s/%s.%s.bin' % (sd, n, kind)):
                continue
            src = os.path.dirname(os.path.realpath('%s/%s.%s.bin' % (sd, n, kind)))
            pp = '%s/%s.%s.pix' % (src, n, kind)
            if not os.path.exists(pp):
                P.write_plane_pix(sd, n, kind, src)
                new += 1
            lk = '%s/%s.%s.pix' % (sd, n, kind)
            if not os.path.lexists(lk):
                os.symlink(pp, lk)
            nplane += 1
    with open(os.path.join(all_dir, 'pixel.tsv'), 'w') as f:
        f.write('\t'.join(('id', 'name', 'directory', 'kind', 'width', 'height', 'color_fmt', 'render16_fmt_arg', 'view', 'windows', 'exact', 'edge', 'approx', 'undef', 'colours',
                           'max_colours_in_a_window', 'windows_over_63', 'pixels_printed_as_hash', 'pix')) + '\n')
        for i, n, d, k, s in out:
            arg = P.FBC_ARG.get(s['fmt'])
            view = 'rgba8 (raw legend = view)' if s['fmt'] in (70, 71) else 'bgra8 (swap R and B of the legend)' if s['fmt'] == 80 else 'needs fmt arg'
            f.write('\t'.join(str(x) for x in (i, n, d, k, s['w'], s['h'], s['fmt'], '' if arg is None else '0x%x' % (arg << 24), view, s['windows'], s['classes']['exact'], s['classes']['edge'],
                                               s['classes']['approx'], s['classes']['undef'], s['colours'], s['max_win_colours'], s['win_over'], s['exact_unverifiable'], n + '.pix')) + '\n')
    return new, len(out) + nplane


# ---------------------------------------------------------------- judge-offline
JCOLS = ('id', 'set', 'file_dir', 'target', 'hw_data_words', 'hw_eq', 'hw_pre_pass', 'hw_other', 'hw_tag_bytes', 'hw_tag_eq', 'hw_tag_other', 'exp_data_words', 'exp_tag_bytes', 'subtiles_solid',
         'subtiles_nonuniform', 'subtiles_outside', 'subtiles_uncertain', 'pred_tag_other', 'pred_tag_other_max', 'pred_words_differ_max', 'bytes_check', 'pixel_verdict', 'pixel_note', 'consistent',
         'note')


def _mask_for(sets_dir, name, t):
    """per-pixel confidence of target `t` (container.Target of the .exp) or None when no file describes it"""
    if t.samples != 1:
        return None
    if t.name == 'color0':
        p = '%s/%s.mask' % (sets_dir, name)
    elif t.fmt in (252, 250):
        p = '%s/%s.depth.mask' % (sets_dir, name)
    elif t.fmt == 253:
        p = '%s/%s.stencil.mask' % (sets_dir, name)
    else:
        return None
    return P.read_mask(p, t.w, t.h) if os.path.exists(p) else None


def judge_set(sets_dir, name, hw, pixres):
    """list of row dicts (one per target of the set's .exp)"""
    exp = C.Expected.read('%s/%s.exp' % (sets_dir, name), strict=False)
    rows = []
    for ti, t in enumerate(exp.targets):
        h = hw.get((name, ti))
        r = dict(set=name, target='%d %s %dx%d fmt %d%s' % (ti, t.name, t.w, t.h, t.fmt, (' %dx samples' % t.samples) if t.samples != 1 else ''))
        tags = sum(l for o, l, v in t.runs)
        r['exp_tag_bytes'] = tags
        r['exp_data_words'] = (len(t.post) - tags) // 4
        if h is None:
            r.update(bytes_check='undecidable', note='no hardware line for this target in the logs')
            rows.append(r)
            continue
        r.update(hw_data_words=h['words'], hw_eq=h['eq'], hw_pre_pass=h['pre'], hw_other=h['other'], hw_tag_bytes=h['tags'], hw_tag_eq=h['teq'], hw_tag_other=h['tother'])
        notes = []
        if (h['words'], h['tags']) != (r['exp_data_words'], r['exp_tag_bytes']):
            r.update(bytes_check='no')
            notes.append('hardware compared %d data words / %d tag bytes, this .exp has %d / %d: another file was staged' % (h['words'], h['tags'], r['exp_data_words'], r['exp_tag_bytes']))
            r['note'] = '; '.join(notes)
            rows.append(r)
            continue
        mask = _mask_for(sets_dir, name, t)
        if t.fmt == 260 or t.samples != 1 or (mask is None and t.name != 'color0' and t.fmt not in (252, 250, 253)):
            why = 'depth + stencil planes in one target (2 tag runs)' if t.fmt == 260 else 'multisample target: the stored samples are not the resolved picture' if t.samples != 1 else 'no mask file'
            r.update(bytes_check='undecidable', note='prediction not derived: ' + why)
            rows.append(r)
            continue
        b = byteband.band(t, mask)
        r.update(subtiles_solid=b['solid'], subtiles_nonuniform=b['nonuniform'], subtiles_outside=b['outside'], subtiles_uncertain=b['uncertain'], pred_tag_other=b['tags_likely'],
                 pred_tag_other_max=b['tags_max'], pred_words_differ_max=b['words_max'])
        bad = []
        if h['tother'] > b['tags_max']:
            bad.append('hardware has %d tag bytes different, the picture allows at most %d' % (h['tother'], b['tags_max']))
        if h['pre'] + h['other'] > b['words_max']:
            bad.append('hardware has %d words different, the picture allows at most %d' % (h['pre'] + h['other'], b['words_max']))
        if h['tpre']:
            bad.append('%d tag bytes still pre-pass (hardware left tags unwritten)' % h['tpre'])
        r['bytes_check'] = 'no' if bad else 'yes'
        if bad:
            notes += bad
        elif h['tother'] == b['tags_likely']:
            notes.append('tag bytes differ exactly where predicted (every non-uniform subtile compressed, empty outside the image)')
        elif h['tother'] < b['tags_likely']:
            notes.append('%d tag bytes fewer than predicted: %d non-uniform subtile(s) written raw or solid' % (b['tags_likely'] - h['tother'], b['tags_likely'] - h['tother']))
        else:
            notes.append('%d tag bytes more than predicted, within the %d uncertain subtile(s)' % (h['tother'] - b['tags_likely'], b['uncertain']))
        r['note'] = '; '.join(notes)
        rows.append(r)
    return rows


def judge_offline(table=TABLE, logs=None, all_dir=ALL, out=None):
    logs = logs or sorted(glob.glob(RUNS + '/reg-2611211704-*/console.log'))
    hw = byteband.parse_hw(logs)
    sd = os.path.join(all_dir, 'sets')
    with open(table) as f:
        trows = [r for r in csv.DictReader(f, delimiter='\t') if r['verdict'] in ('JUDGE', 'FAIL')]
    res = []
    for tr in trows:
        n = tr['name']
        d = sd
        if not os.path.exists('%s/%s.exp' % (sd, n)):          # a superseded set the hardware did run: its own file in the batch directory
            cand = [p for p in glob.glob('%s/*/%s.exp' % (ROOT, n))]
            if not cand:
                continue
            d = os.path.dirname(cand[0])
        pr = P.judge_log(d, logs, names={n}).get(n)
        for r in judge_set(d, n, hw, pr):
            r['id'] = tr['id']
            r['file_dir'] = os.path.basename(d) if d != sd else 'all/sets'
            if pr is None:
                r['pixel_verdict'], r['pixel_note'] = '-', 'no .rgba / windows in the logs'
            else:
                r['pixel_verdict'], r['pixel_note'] = pr['status'], pr['why'] + (' [first exact mismatch (x,y,hardware,expected): %s]' % (pr['first'],) if pr['first'] else '')
            pv, bc = r['pixel_verdict'], r.get('bytes_check', 'undecidable')
            if bc == 'no' or pv == 'FAIL':
                r['consistent'] = 'no'
            elif bc == 'yes' and pv in ('PASS', 'PARTIAL'):
                r['consistent'] = 'yes'
            else:
                r['consistent'] = 'undecidable'
            res.append(r)
    out = out or os.path.join(all_dir, 'judge-offline.tsv')
    with open(out, 'w') as f:
        f.write('\t'.join(JCOLS) + '\n')
        for r in res:
            f.write('\t'.join(str(r.get(c, '')).replace('\t', ' ').replace('\n', ' ') for c in JCOLS) + '\n')
    return res


# ---------------------------------------------------------------- driver patch
def driver_patch(driver=DRIVER, out=None):
    """sets-pixel.patch: the three edits of the driver (regress.py) that give every pixel-style set a verdict from the console.log it already writes; made on a copy, the driver is not touched"""
    src = open(driver).read()
    new = src
    new = new.replace("""def size_of(name):
    m = re.match(r'gen_sz_(\\d+)x(\\d+)', name)
    return (int(m.group(1)), int(m.group(2))) if m else (64, 64)
""", """def size_of(name):
    m = re.match(r'gen_sz_(\\d+)x(\\d+)', name)
    if m:
        return (int(m.group(1)), int(m.group(2)))
    pix = os.path.join(GEN_PIX, name + '.pix')                    # agxgen m5c: <name>.pix line 1 = AGXPIX01 <name> <w> <h>
    if os.path.exists(pix):
        with open(pix) as fh:
            t = fh.readline().split()
        return (int(t[2]), int(t[3]))
    return (64, 64)


def fmt_arg(name):
    \"\"\"bits 24..31 of `render 16`: the format index (AGX_FBC_* + 1) of a colour target the monitor must decode as such: bgra8 4, rgb10a2 15, rgba16f 10 (agxgen all/pixel.tsv column render16_fmt_arg); 0 = rgba8\"\"\"
    try:
        with open(os.path.join(GEN_PIX, '..', 'pixel.tsv')) as fh:
            for ln in fh:
                t = ln.rstrip('\\n').split('\\t')
                if t[1] == name and t[7]:
                    return int(t[7], 16)
    except OSError:
        pass
    return 0
""")
    new = new.replace("""        for yy in range(0, min(h, 512), 64):
            for xx in range(0, min(w, 512), 64):
                c.append('agxfw render 16 0x%x' % (3 | (xx // 8) << 8 | (yy // 8) << 16))""", """        if depth_only(tbl[i]['name']):          # agxgen m5c: no colour target: dump the depth planes (flags 4 | 8, format DEPTH32F + 1 = 13): `fbc tags` / `fbc data` hex lines
            c.append('agxfw render 16 0x%x' % (0xc | 13 << 24))
        else:
            for yy in range(0, min(h, 512), 64):
                for xx in range(0, min(w, 512), 64):
                    c.append('agxfw render 16 0x%x' % (3 | (xx // 8) << 8 | (yy // 8) << 16 | fmt_arg(tbl[i]['name'])))""")
    new = new.replace("""def fmt_arg(name):""", """def depth_only(name):
    \"\"\"a set with a depth plane picture and no colour picture (agxgen all/sets/<name>.depth.pix without <name>.rgba)\"\"\"
    return os.path.exists(os.path.join(GEN_PIX, name + '.depth.pix')) and not os.path.exists(os.path.join(GEN_PIX, name + '.rgba'))


def fmt_arg(name):""")
    new = new.replace("""GEN_ROOT = './scratch/agxgen/'""", """GEN_PIX = './scratch/agxgen/all/sets'                                 # agxgen m5c: <name>.pix next to <name>.txt
GEN_ROOT = './scratch/agxgen/'""")
    new = new.replace("""        a['notes'].append('byte FAIL on a pixel-judged set; no expected counts%s: judge by hand' % ('' if lg else ' / no legend read'))
        return 'JUDGE', 'BYTE_FAIL_UNJUDGED'""", """        pj = pixel_judge(a, tbl[i]['name'], gen_dir)               # agxgen m5c: window legends + rows of the console.log against <name>.rgba under <name>.mask
        if pj is not None and pj['status'] in ('PASS', 'FAIL'):
            a['notes'].append('byte FAIL as announced; pixel judge %s: %s' % (pj['status'], pj['why']))
            return pj['status'], '' if pj['status'] == 'PASS' else 'PIXEL_MISMATCH'
        a['notes'].append('byte FAIL on a pixel-judged set; pixel judge %s: judge by hand' % (pj['status'] + ' (' + pj['why'][:120] + ')' if pj else 'no data'))
        return 'JUDGE', 'BYTE_FAIL_UNJUDGED'""")
    new = new.replace("""def judge(a, i, tbl, gen_dir):""", """def pixel_judge(a, name, gen_dir):
    \"\"\"agxgen tools/agxgen/pixel.py on the lines of this set's segment; None when the module or the .rgba / .mask is not there\"\"\"
    try:
        sys.path.insert(0, os.environ.get('AGXGEN_ROOT', '~/the generator tree'))
        from tools.agxgen import pixel as PX
        d = gen_dir or GEN_PIX
        if depth_only(name):
            e = PX.exp_target(d, name, 'depth')
            data, tags = PX.parse_dump(a.get('seg_lines', []))
            raw = open(os.path.join(d, name + '.depth.bin'), 'rb').read()
            mk = PX.read_mask(os.path.join(d, name + '.depth.mask'), e.w, e.h)
            return PX.judge_planes(raw, mk, data, tags, e.w, e.h, e.fmt)
        w, h, px = PX.read_rgba(os.path.join(d, name + '.rgba'))
        mask = PX.read_mask(os.path.join(d, name + '.mask'), w, h)
        atts = PX.parse_lines(['agxfw render tri: %s target 0 x' % name] + a.get('seg_lines', []))
        if name not in atts:
            return None
        pp = os.path.join(d, name + '.pix')
        return PX.judge_attempt(atts[name][-1], w, h, px, mask, PX.read_pix(pp) if os.path.exists(pp) else None, PX.view_fn(PX.color_fmt(d, name)))
    except Exception as e:                                         # noqa: BLE001
        return {'status': 'UNDECIDED', 'why': 'pixel judge failed: %s' % e}


def judge(a, i, tbl, gen_dir):""")
    new = new.replace("""    a = {'codes': [], 'notes': [], 'completed': '', 'stamps': '', 'readout': '', 'counts': '', 'vraw': '', 'legend': None, 'pix': None, 'r17': None}""", """    a = {'codes': [], 'notes': [], 'completed': '', 'stamps': '', 'readout': '', 'counts': '', 'vraw': '', 'legend': None, 'pix': None, 'r17': None, 'seg_lines': ls}""")
    if 'import sys' not in new.split('\n\n')[0] and not re.search(r'^import sys', new, re.M):
        new = new.replace('\nimport os', '\nimport os\nimport sys', 1)
    diff = ''.join(difflib.unified_diff(src.splitlines(True), new.splitlines(True), 'a/regress.py', 'b/regress.py'))
    out = out or os.path.join(ALL, 'sets-pixel.patch')
    with open(out, 'w') as f:
        f.write('# sets-pixel.patch (agxgen m5c): driver edits so that every pixel-style set gets a verdict from the console.log (window legend + rows against <name>.rgba under <name>.mask).\n'
                '# Against of the hardware run (it was not touched).  patch -p1 --dry-run first.  See m5c-report.md.\n')
        f.write(diff)
    return diff


def main(argv):
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest='cmd', required=True)
    a = sub.add_parser('pix')
    a.add_argument('--all', default=ALL)
    b = sub.add_parser('judge')
    b.add_argument('--logs', nargs='*')
    b.add_argument('--table', default=TABLE)
    b.add_argument('--all', default=ALL)
    b.add_argument('--out')
    c = sub.add_parser('patch')
    c.add_argument('--driver', default=DRIVER)
    c.add_argument('--out')
    o = ap.parse_args(argv[1:])
    if o.cmd == 'pix':
        new, n = write_pix(o.all)
        print('%d sets, %d .pix newly written' % (n, new))
    elif o.cmd == 'judge':
        res = judge_offline(o.table, o.logs, o.all, o.out)
        print(collections.Counter(r['consistent'] for r in res))
    else:
        d = driver_patch(o.driver, o.out)
        print('%d lines of patch' % d.count('\n'))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
