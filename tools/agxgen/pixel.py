#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen: the pixel-verdict data of a generated set and the judge that uses it (task m5c, 2026-11-21).

Why: the monitor's `agxfw render 16 0x3|window` prints, for every 64x64 window of the replayed target, the colour legend (`fbc legend <ch> <rrggbbaa> <count>`) and one character per pixel
(`fbc row <y> <chars>`); the driver (regress.py) read only the legend and compared two colour counts ("background N, triangle M over all pixels" of the set's .txt): that is the sz
verdict.  Sets with more than two colours (gradients, blends, depth tests: every m4 / m4b / m5a / m5b combination) had no such line, so a byte FAIL was `JUDGE`.  This module writes, by the same
code path as the sz counts (the refrast Image behind <name>.rgba / <name>.mask), a sidecar <name>.pix with

  * one line per 64x64 window: the histogram of ALL pixels (the rasteriser's decision at edge pixels, the sz "over all pixels" rule), the histogram of the exact-class pixels and the number of
    non-exact pixels (edge / approx / undef);
  * the rule: the window legend of the hardware must CONTAIN the exact-class histogram (every exact pixel is present with its colour; the non-exact pixels may carry any colour); the stronger
    "legend == all-pixels histogram" is reported as well (that is what the sz verdict required, and what all 15 sz sets met).

and `judge_log` reads a monitor console.log (legend + rows of every window) back into the hardware picture and compares it pixel by pixel with <name>.rgba under <name>.mask (exact pixels
equal; edge pixels reported), which needs nothing but the log the driver already writes.

    python3 -m tools.agxgen.pixel write  <sets dir> [<out dir>]       .pix for every set with .rgba + .mask
    python3 -m tools.agxgen.pixel judge  <sets dir> <console.log>...   pixel verdict of every pixel-style set found in the logs
"""
import collections
import os
import re
import struct
import sys

WINDOW = 64            # the driver's window (regress.set_cmds: render 16 0x3 | x0/8 << 8 | y0/8 << 16, windows of 64 x 64 up to 512 x 512)
MAXDIM = 512           # the monitor decodes targets of at most 512 per side
MAXCLS = 63            # AGX_FBV_MAXCLS: classes per window; further colours are `# other`
MAGIC = 'AGXPIX01'


class PixError(Exception):
    pass


# ---------------------------------------------------------------- files
def read_rgba(path):
    """AGXRGB01 -> (w, h, pixel bytes); header b'AGXRGB01' + <6I {1, w, h, 0, 0x20, crc32}"""
    import zlib
    b = open(path, 'rb').read()
    if b[:8] != b'AGXRGB01':
        raise PixError('%s: no AGXRGB01 magic' % path)
    ver, w, h, _, hdr, crc = struct.unpack_from('<6I', b, 8)
    px = b[hdr:]
    if ver != 1 or len(px) != 4 * w * h or zlib.crc32(px) & 0xffffffff != crc:
        raise PixError('%s: bad AGXRGB01 header / size / crc' % path)
    return w, h, px


def read_mask(path, w, h):
    b = open(path, 'rb').read()
    if b[:8] != b'AGXMSK01':
        raise PixError('%s: no AGXMSK01 magic' % path)
    mw, mh, _ = struct.unpack_from('<3I', b, 8)
    if (mw, mh) != (w, h) or len(b) != 20 + w * h:
        raise PixError('%s: mask size differs from the image' % path)
    return b[20:]


def windows(w, h):
    """[(x0, y0, cw, ch)] as the driver reads them (row-major over 64 x 64 windows, target limited to 512 per side)"""
    return [(x, y, min(WINDOW, w - x), min(WINDOW, h - y)) for y in range(0, min(h, MAXDIM), WINDOW) for x in range(0, min(w, MAXDIM), WINDOW)]


def _hist(px, w, x0, y0, cw, ch, mask=None, cls=None, bpp=4):
    c = collections.Counter()
    for y in range(y0, y0 + ch):
        for x in range(x0, x0 + cw):
            i = y * w + x
            if mask is None or mask[i] in cls:
                c[px[bpp * i:bpp * i + bpp].hex()] += 1
    return c


def _fmt_hist(c):
    return ' '.join('%s:%d' % (k, v) for k, v in sorted(c.items(), key=lambda kv: (-kv[1], kv[0]))) or '-'


def _parse_hist(s):
    s = s.strip()
    return collections.Counter() if s == '-' else collections.Counter({k: int(v) for k, v in (t.split(':') for t in s.split())})


def make_pix(name, w, h, px, mask, bpp=4, kind='color'):
    """the text of <name>.pix (kind color: the RGBA8 view of colour target 0) or <name>.depth.pix / <name>.stencil.pix (kind depth / stencil: the raw little-endian words of the plane, bpp bytes each):
    header, summary, one line per window"""
    n = w * h
    L = ['%s %s %d %d' % (MAGIC, name, w, h),
         'plane %s bpp %d' % (kind, bpp),
         '# pixel-verdict data (tools/agxgen/pixel.py).  Per 64x64 window of the decoded target (the windows `agxfw render 16` prints): histogram of ALL pixels of the expected picture (rasteriser decision at',
         '# non-exact pixels), histogram of the exact-class pixels (mask 0) and the count of non-exact pixels (mask 1 edge, 2 approx, 3 undefined).',
         '# RULE (legend level): per window and colour, hardware count >= exact count; the hardware legend sums to the window size, so the non-exact pixels take whatever colours remain.',
         '# RULE (picture level): every pixel with mask 0 equal to the expected picture; mask 1..3 reported only (agxgen pixel judge).  STRONG (sz level): hardware legend == all-pixels histogram.',
         'classes exact %d edge %d approx %d undef %d' % tuple(sum(1 for m in mask if m == k) for k in (0, 1, 2, 3)),
         'total all %s' % _fmt_hist(_hist(px, w, 0, 0, w, h, bpp=bpp)),
         'total exact %s' % _fmt_hist(_hist(px, w, 0, 0, w, h, mask, (0,), bpp))]
    assert len(px) == bpp * n and len(mask) == n
    for x0, y0, cw, ch in windows(w, h):
        nonex = sum(1 for y in range(y0, y0 + ch) for x in range(x0, x0 + cw) if mask[y * w + x] != 0)
        L.append('win %d %d %d %d | non-exact %d | exact %s | all %s' % (x0, y0, cw, ch, nonex, _fmt_hist(_hist(px, w, x0, y0, cw, ch, mask, (0,), bpp)), _fmt_hist(_hist(px, w, x0, y0, cw, ch, bpp=bpp))))
    return '\n'.join(L) + '\n'


def read_pix(path):
    with open(path) as f:
        return read_pix_text(f.read())


def read_pix_text(text):
    """-> dict(name, w, h, classes, total_all, total_exact, wins=[dict(x0, y0, cw, ch, nonexact, exact, all)])"""
    out = dict(wins=[], bpp=4, plane='color')
    for ln in text.splitlines():
        if ln.startswith('plane '):
            t = ln.split()
            out['plane'], out['bpp'] = t[1], int(t[3])
        elif ln.startswith(MAGIC):
            _, out['name'], w, h = ln.split()
            out['w'], out['h'] = int(w), int(h)
        elif ln.startswith('classes '):
            t = ln.split()
            out['classes'] = {t[i]: int(t[i + 1]) for i in range(1, len(t), 2)}
        elif ln.startswith('total all '):
            out['total_all'] = _parse_hist(ln[10:])
        elif ln.startswith('total exact '):
            out['total_exact'] = _parse_hist(ln[12:])
        elif ln.startswith('win '):
            a, b, c, d = (p.strip() for p in ln.split('|'))
            x0, y0, cw, ch = (int(v) for v in a.split()[1:5])
            out['wins'].append(dict(x0=x0, y0=y0, cw=cw, ch=ch, nonexact=int(b.split()[1]), exact=_parse_hist(c[6:]), all=_parse_hist(d[4:])))
    return out


def write_set_pix(sets_dir, name, out_dir=None):
    """<out_dir or sets_dir>/<name>.pix from <name>.rgba + <name>.mask; returns the path"""
    w, h, px = read_rgba(os.path.join(sets_dir, name + '.rgba'))
    mask = read_mask(os.path.join(sets_dir, name + '.mask'), w, h)
    p = os.path.join(out_dir or sets_dir, name + '.pix')
    with open(p, 'w') as f:
        f.write(make_pix(name, w, h, px, mask))
    return p


PLANES = (('depth', 'depth.bin', 'depth.mask'), ('stencil', 'stencil.bin', 'stencil.mask'))


def plane_bpp(raw, w, h):
    return len(raw) // (w * h)


def write_plane_pix(sets_dir, name, kind, out_dir=None):
    """<out_dir or sets_dir>/<name>.<kind>.pix from the raw plane <name>.<kind>.bin and <name>.<kind>.mask; None when the set has no such plane"""
    raw_p, mask_p = '%s/%s.%s.bin' % (sets_dir, name, kind), '%s/%s.%s.mask' % (sets_dir, name, kind)
    if not (os.path.exists(raw_p) and os.path.exists(mask_p)):
        return None
    mb = open(mask_p, 'rb').read()
    if mb[:8] != b'AGXMSK01':
        raise PixError('%s: no AGXMSK01 magic' % mask_p)
    w, h, _ = struct.unpack_from('<3I', mb, 8)
    raw = open(raw_p, 'rb').read()
    bpp = plane_bpp(raw, w, h)
    if bpp * w * h != len(raw) or len(mb) != 20 + w * h:
        raise PixError('%s: size does not match the mask' % raw_p)
    p = os.path.join(out_dir or sets_dir, '%s.%s.pix' % (name, kind))
    with open(p, 'w') as f:
        f.write(make_pix(name, w, h, raw, mb[20:], bpp, kind))
    return p


# ---------------------------------------------------------------- depth / stencil: the monitor has no depth-pixel path; its data / tag hex dumps (`render 16` flags 8 and 4) are the way in
_RE_DUMP = re.compile(r'^\+?agxfw fbc (data|tags) ([0-9a-f]+) ([0-9a-f]+)\s*$')


def parse_dump(lines):
    """(data plane bytes, tag plane bytes) from the `agxfw fbc data <off> <hex>` / `agxfw fbc tags <off> <hex>` lines of one `render 16` call"""
    parts = {'data': {}, 'tags': {}}
    for ln in lines:
        m = _RE_DUMP.match(ln.rstrip('\n'))
        if m:
            parts[m.group(1)][int(m.group(2), 16)] = bytes.fromhex(m.group(3))
    out = []
    for k in ('data', 'tags'):
        b = bytearray()
        for o in sorted(parts[k]):
            if o != len(b):
                raise PixError('%s dump has a gap at +%#x (lines lost)' % (k, len(b)))
            b += parts[k][o]
        out.append(bytes(b))
    return out[0], out[1]


def judge_planes(expected, mask, data, tags, w, h, fmt):
    """hardware planes (data plane + tag plane of a depth / stencil target of MTLPixelFormat `fmt`) -> decoded with fbc.decode -> compared with the raw expected words under the mask:
    exact-class pixels must be equal, the others are reported.  Returns the same dict as judge_attempt."""
    try:
        from . import fbc
    except ImportError:
        import fbc
    bpp = len(expected) // (w * h)
    st = collections.Counter()
    img, _ = fbc.decode(data, w, h, fmt, tagplane=tags, stats=st)
    r = dict(status='', exact_equal=0, exact_diff=0, edge_equal=0, edge_diff=0, nonexact_other_equal=0, nonexact_other_diff=0, first=None, unknown_records=st['unknown'], why='')
    for i in range(w * h):
        e, g = expected[bpp * i:bpp * i + bpp], img[bpp * i:bpp * i + bpp]
        m = mask[i]
        eq = e == g
        if m == 0:
            r['exact_equal' if eq else 'exact_diff'] += 1
            if not eq and r['first'] is None:
                r['first'] = (i % w, i // w, g.hex(), e.hex())
        elif m == 1:
            r['edge_equal' if eq else 'edge_diff'] += 1
        else:
            r['nonexact_other_equal' if eq else 'nonexact_other_diff'] += 1
    if st['unknown']:
        r['status'], r['why'] = ('FAIL' if r['exact_diff'] else 'UNDECIDED'), '%d compressed record(s) the decoder cannot read' % st['unknown']
    else:
        r['status'] = 'FAIL' if r['exact_diff'] else 'PASS'
        r['why'] = '%d exact-class pixels differ' % r['exact_diff'] if r['exact_diff'] else 'every exact-class pixel equal'
    return r


# ---------------------------------------------------------------- the judge: console.log -> hardware picture -> verdict
_RE_SET = re.compile(r'^\+?agxfw render tri: (\w+) target \d+ \w+')
_RE_LEG = re.compile(r'^\+?agxfw fbc legend (\S) ([0-9a-f]{8}) (\d+)')
_RE_OTH = re.compile(r'^\+?agxfw fbc legend # other (\d+)')
_RE_WIN = re.compile(r'^\+?agxfw fbc window (\d+) (\d+) (\d+) (\d+)')
_RE_ROW = re.compile(r'^\+?agxfw fbc row (\d+) (\S+)\s*$')


def parse_log(path):
    with open(path, errors='replace') as f:
        return parse_lines(f)


def parse_lines(lines):
    """{set name: [attempt, ...]}; attempt = {(x0, y0): dict(cw, ch, legend {char: rrggbbaa}, counts {char: n}, other, rows {y: chars})}; later attempts of a set follow earlier ones.
    A window belongs to the last `render tri: <set> target` line before it; the same set printed again (a re-run, `+` duplicate lines of the probe file) starts a new attempt only
    when its first window repeats."""
    res = {}
    cur = None
    leg, cnt, oth = {}, {}, 0
    win = None
    for ln in lines:
        ln = ln.rstrip('\n')
        m = _RE_SET.match(ln)
        if m:
            cur = m.group(1)
            leg, cnt, oth, win = {}, {}, 0, None
            continue
        if cur is None:
            continue
        m = _RE_LEG.match(ln)
        if m:
            if win is not None:
                leg, cnt, oth, win = {}, {}, 0, None
            leg[m.group(1)] = m.group(2)
            cnt[m.group(1)] = int(m.group(3))
            continue
        m = _RE_OTH.match(ln)
        if m:
            oth = int(m.group(1))
            continue
        m = _RE_WIN.match(ln)
        if m:
            x0, y0, cw, ch = (int(v) for v in m.groups())
            att = res.setdefault(cur, [{}])
            if (x0, y0) in att[-1]:
                att.append({})
            win = dict(cw=cw, ch=ch, legend=leg, counts=cnt, other=oth, rows={})
            att[-1][(x0, y0)] = win
            continue
        m = _RE_ROW.match(ln)
        if m and win is not None:
            win['rows'][int(m.group(1))] = m.group(2)
    return res


def view_fn(fmt_code):
    """function raw legend colour (rrggbbaa hex of the memory bytes read as rgba8, what `render 16` prints when the driver gives no format) -> the RGBA8 view the .rgba file holds (m4/run.py
    rgba_view = the monitor's agx_fbc_to_rgba8); None for a format whose raw 4 bytes are not a pixel (8 B / 16 B per pixel: the driver must pass the format to `render 16`)"""
    if fmt_code in (70, 71):
        return lambda c: c
    if fmt_code == 80:
        return lambda c: c[4:6] + c[2:4] + c[0:2] + c[6:8]
    return None          # 90 rgb10a2: without the format argument the monitor decodes the compressed records with the 8-bit channel layout, so non-solid subtiles are garbage; 115 rgba16f: 8 B / pixel


# format index the driver must put into bits 24..31 of `render 16` (AGX_FBC_* + 1) so that the monitor prints the view itself
FBC_ARG = {70: 0, 71: 5, 80: 4, 90: 15, 115: 10}


def judge_attempt(att, w, h, px, mask, pix=None, view=lambda c: c):
    """compare one attempt (windows of a log) with the expected picture.  Returns a dict: status PASS / FAIL / UNDECIDED, counts, first exact mismatch, why.
    view: legend colour -> RGBA8 view colour (view_fn); None = the legend cannot be compared with the .rgba (UNDECIDED).
    A `#` pixel (a window with more than 63 colours) is a colour that is NOT in the window's legend: it differs from the expected pixel whenever the expected colour is in the legend"""
    if view is None:
        return dict(status='UNDECIDED', why='colour format needs its format index in `render 16` (bits 24..31): the monitor decodes the compressed records with the rgba8 layout otherwise', windows=len(att), exact_equal=0, exact_diff=0, edge_equal=0,
                    edge_diff=0, unverifiable=0, first=None, legend_contains=None, legend_all_equal=None, missing_windows=0, unreadable=0, other_classes=0)
    miss_win = [(x0, y0) for x0, y0, cw, ch in windows(w, h) if (x0, y0) not in att]
    r = dict(status='', windows=len(att), missing_windows=len(miss_win), compared=0, exact_equal=0, exact_diff=0, edge_equal=0, edge_diff=0, nonexact_other_equal=0, nonexact_other_diff=0,
             unreadable=0, unverifiable=0, other_classes=0, first=None, legend_contains=True, legend_all_equal=True, why='')
    for (x0, y0), wn in sorted(att.items()):
        r['other_classes'] += wn['other']
        # legend level (no rows needed)
        if pix is not None:
            ew = next((e for e in pix['wins'] if (e['x0'], e['y0']) == (x0, y0)), None)
            if ew is not None and wn['other'] == 0:
                hw = collections.Counter({view(wn['legend'][c]): n for c, n in wn['counts'].items()})
                if any(hw[k] < n for k, n in ew['exact'].items()):
                    r['legend_contains'] = False
                if hw != ew['all']:
                    r['legend_all_equal'] = False
        for y in range(y0, y0 + wn['ch']):
            row = wn['rows'].get(y)
            if row is None or len(row) < wn['cw']:
                r['unreadable'] += wn['cw']
                continue
            for dx in range(wn['cw']):
                x = x0 + dx
                i = y * w + x
                ch = row[dx]
                col = wn['legend'].get(ch)
                e = px[4 * i:4 * i + 4].hex()
                m = mask[i]
                if col is None:
                    if ch != '#':
                        r['unreadable'] += 1
                        continue
                    if e in {view(c) for c in wn['legend'].values()}:       # the pixel's colour is not in the legend: it cannot be the expected one
                        col = '--------'
                    else:
                        if m == 0:
                            r['unverifiable'] += 1
                        continue
                else:
                    col = view(col)
                r['compared'] += 1
                eq = col == e
                if m == 0:
                    if eq:
                        r['exact_equal'] += 1
                    else:
                        r['exact_diff'] += 1
                        if r['first'] is None:
                            r['first'] = (x, y, col, e)
                elif m == 1:
                    r['edge_equal' if eq else 'edge_diff'] += 1
                else:
                    r['nonexact_other_equal' if eq else 'nonexact_other_diff'] += 1
    if not att:
        r['status'], r['why'] = 'UNDECIDED', 'no window of this set in the log'
    elif r['missing_windows'] or r['unreadable']:
        r['status'] = 'FAIL' if r['exact_diff'] else ('PARTIAL' if not r['unreadable'] else 'UNDECIDED')
        r['why'] = '%d window(s) of %d not in the log (the driver reads only the windows of a 64x64 target for sets whose name is not gen_sz_WxH), %d pixel(s) unreadable (lines lost)' % (
            r['missing_windows'], len(windows(w, h)), r['unreadable'])
        if r['exact_diff']:
            r['why'] += '; %d exact-class pixel(s) differ in what could be read' % r['exact_diff']
    else:
        r['status'] = 'FAIL' if r['exact_diff'] else 'PASS'
        r['why'] = '%d exact-class pixels differ' % r['exact_diff'] if r['exact_diff'] else 'every exact-class pixel equal'
        if r['unverifiable'] and not r['exact_diff']:
            r['why'] += ' (%d exact-class pixels in windows of more than %d colours carry a colour outside the legend: consistent, not verifiable)' % (r['unverifiable'], MAXCLS)
    return r


def color_fmt(sets_dir, name):
    """MTLPixelFormat code of colour target 0 from the set's .exp (70 when the .exp is unreadable)"""
    try:
        from . import container as C
    except ImportError:
        import container as C
    e = C.Expected.read(os.path.join(sets_dir, name + '.exp'), strict=False)
    return next((t.fmt for t in e.targets if t.name == 'color0'), 70)


def exp_target(sets_dir, name, role):
    """the container.Target of the set's .exp that holds the colour ('color0') or depth ('depth') plane"""
    try:
        from . import container as C
    except ImportError:
        import container as C
    e = C.Expected.read(os.path.join(sets_dir, name + '.exp'), strict=False)
    return next(t for t in e.targets if t.name == role)


def judge_log(sets_dir, log_paths, names=None):
    """{set: result of its LAST complete attempt (else the last attempt)}"""
    out = {}
    for lp in log_paths:
        for name, atts in parse_log(lp).items():
            if names is not None and name not in names:
                continue
            rg, mk = os.path.join(sets_dir, name + '.rgba'), os.path.join(sets_dir, name + '.mask')
            if not (os.path.exists(rg) and os.path.exists(mk)):
                continue
            w, h, px = read_rgba(rg)
            mask = read_mask(mk, w, h)
            pp = os.path.join(sets_dir, name + '.pix')
            pix = read_pix(pp) if os.path.exists(pp) else None
            view = view_fn(color_fmt(sets_dir, name))
            for att in atts:
                out[name] = judge_attempt(att, w, h, px, mask, pix, view)
    return out


def main(argv):
    if len(argv) >= 3 and argv[1] == 'write':
        sd = argv[2]
        od = argv[3] if len(argv) > 3 else None
        n = 0
        for f in sorted(os.listdir(sd)):
            if f.endswith('.rgba') and os.path.exists(os.path.join(sd, f[:-5] + '.mask')):
                write_set_pix(sd, f[:-5], od)
                n += 1
        print('%d .pix written' % n)
        return 0
    if len(argv) >= 4 and argv[1] == 'judge':
        res = judge_log(argv[2], argv[3:])
        for n, r in sorted(res.items()):
            print('%s\t%s\texact equal %d diff %d\tedge equal %d diff %d\t%s' % (n, r['status'], r['exact_equal'], r['exact_diff'], r['edge_equal'], r['edge_diff'], r['why']))
        return 0
    print(__doc__)
    return 2


if __name__ == '__main__':
    sys.exit(main(sys.argv))
