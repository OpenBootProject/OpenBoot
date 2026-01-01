# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Task m5c: the pixel-verdict data of the generated sets (<name>.pix), the judge that reads a monitor console.log back into a picture, and the byte-count band predicted from the picture.
Written before tools/agxgen/pixel.py, byteband.py and m5c.py existed.

What the first hardware regression run showed: the size ladder (sz) was judged by two colour counts ("background N, triangle M over all pixels" in the set's .txt); the 48 m4 / m4b
combinations carry more than two colours, had no such line, and ended as JUDGE.  Every set without a capture counterpart must carry data the monitor's output can be judged with, derived from
the same image + mask files as the sz counts."""
import collections
import csv
import glob
import os
import struct
import sys
import zlib

import pytest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
from tools.agxgen import byteband, container as C, fbc, pixel as P       # noqa: E402

ALL = './scratch/agxgen/all'
SETS = ALL + '/sets'
RUNS = 'hw/runs'
LOGS = sorted(glob.glob(RUNS + '/reg-2611211704-*/console.log'))
needs_all = pytest.mark.skipif(not os.path.exists(ALL + '/index.tsv'), reason='./scratch/agxgen/all not present')
needs_logs = pytest.mark.skipif(len(LOGS) < 20, reason='hardware regression logs not present')


def index_rows():
    with open(ALL + '/index.tsv') as f:
        return list(csv.DictReader(f, delimiter='\t'))


def no_counterpart():
    return [r for r in index_rows() if r['kind'] != 'capture counterpart']


# ---------------------------------------------------------------- the data: a synthetic image
def synth(w=16, h=8):
    """left half colour A, right half B, one edge-class pixel in the middle whose colour is B in the picture"""
    px = bytearray()
    for y in range(h):
        for x in range(w):
            px += b'\x11\x22\x33\x44' if x < w // 2 else b'\xff\x80\x40\xff'
    mask = bytearray(w * h)
    mask[3 * w + w // 2] = 1
    return w, h, bytes(px), bytes(mask)


def test_pix_text_roundtrip():
    w, h, px, mask = synth()
    t = P.make_pix('gen_x', w, h, px, mask)
    open('/tmp/_pix_rt.pix', 'w').write(t)
    d = P.read_pix('/tmp/_pix_rt.pix')
    os.unlink('/tmp/_pix_rt.pix')
    assert (d['name'], d['w'], d['h']) == ('gen_x', 16, 8)
    assert d['classes'] == {'exact': 127, 'edge': 1, 'approx': 0, 'undef': 0}
    assert d['total_all'] == {'11223344': 64, 'ff8040ff': 64}
    assert d['total_exact'] == {'11223344': 64, 'ff8040ff': 63}
    assert len(d['wins']) == 1 and d['wins'][0]['nonexact'] == 1


def test_windows_tile_the_image():
    for w, h in ((64, 64), (96, 80), (100, 70), (192, 192), (512, 64), (255, 255)):
        cover = collections.Counter()
        for x0, y0, cw, ch in P.windows(w, h):
            assert cw <= 64 and ch <= 64
            for y in range(y0, y0 + ch):
                for x in range(x0, x0 + cw):
                    cover[(x, y)] += 1
        assert len(cover) == w * h and set(cover.values()) == {1}


# ---------------------------------------------------------------- the judge
def fake_log(name, w, h, px, flips=None, hashes=(), maxcls=63):
    """console.log lines of the driver's render 16 windows for picture px with the pixels in `flips` {(x, y): rrggbbaa} changed; `hashes`: pixels printed as '#' (not in the legend)"""
    flips = flips or {}
    L = ['agxfw render tri: %s target 0 color0 %dx%d fmt 70: data words 1: 1 = expected, 0 still pre-pass, 0 other; tag bytes 1: 1 = expected, 0 still pre-pass, 0 other; FAIL' % (name, w, h)]
    chars = '.abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789'
    for x0, y0, cw, ch in P.windows(w, h):
        img = {}
        for y in range(y0, y0 + ch):
            for x in range(x0, x0 + cw):
                img[(x, y)] = flips.get((x, y), px[4 * (y * w + x):4 * (y * w + x) + 4].hex())
        cnt = collections.Counter(v for k, v in img.items() if k not in hashes)
        order = sorted(cnt, key=lambda c: -cnt[c])
        leg = {c: chars[i] for i, c in enumerate(order)}
        for c in order:
            L.append('agxfw fbc legend %s %s %d' % (leg[c], c, cnt[c]))
        L.append('agxfw fbc window %d %d %d %d' % (x0, y0, cw, ch))
        for y in range(y0, y0 + ch):
            L.append('agxfw fbc row %d %s' % (y, ''.join('#' if (x, y) in hashes else leg[img[(x, y)]] for x in range(x0, x0 + cw))))
    return L


def judge_synth(flips=(), hashes=(), view=lambda c: c):
    w, h, px, mask = synth()
    att = P.parse_lines(fake_log('gen_x', w, h, px, dict(flips), set(hashes)))['gen_x'][-1]
    return P.judge_attempt(att, w, h, px, mask, None, view)


def test_judge_picture_equal_is_pass():
    r = judge_synth()
    assert r['status'] == 'PASS' and r['exact_diff'] == 0 and r['exact_equal'] == 127 and r['edge_equal'] == 1


def test_judge_exact_pixel_differs_is_fail():
    r = judge_synth(flips={(1, 1): '000000ff'})
    assert r['status'] == 'FAIL' and r['exact_diff'] == 1 and r['first'][:2] == (1, 1)


def test_judge_edge_pixel_may_differ():
    r = judge_synth(flips={(8, 3): '11223344'})
    assert r['status'] == 'PASS' and r['edge_diff'] == 1 and r['exact_diff'] == 0


def test_judge_hash_pixel_is_a_colour_outside_the_legend():
    # '#' where the expected colour is in the legend: cannot be right; where it is not in the legend: unverifiable only
    r = judge_synth(hashes=[(1, 1)])
    assert r['status'] == 'FAIL' and r['exact_diff'] == 1
    w, h, px, mask = synth()
    att = P.parse_lines(fake_log('gen_x', w, h, px, {(1, 1): 'deadbeef'}, {(1, 1)}))['gen_x'][-1]
    r = P.judge_attempt(att, w, h, px, mask)
    assert r['exact_diff'] == 1          # expected 11223344 is in the legend (other pixels carry it) and the hardware pixel is outside it


def test_judge_bgra_view():
    swap = P.view_fn(80)
    assert swap('1ca854ff') == '54a81cff'
    w, h, px, mask = synth()
    log = fake_log('gen_x', w, h, bytes(px[i ^ 0] for i in range(len(px))))
    # hardware prints raw memory bytes: swap the picture's red / blue
    raw = bytearray(px)
    for i in range(0, len(raw), 4):
        raw[i], raw[i + 2] = raw[i + 2], raw[i]
    att = P.parse_lines(fake_log('gen_x', w, h, bytes(raw)))['gen_x'][-1]
    assert P.judge_attempt(att, w, h, px, mask, None, swap)['status'] == 'PASS'
    assert P.judge_attempt(att, w, h, px, mask, None, lambda c: c)['status'] == 'FAIL'
    assert log


def test_judge_format_without_view_is_undecided():
    assert P.view_fn(90) is None and P.view_fn(115) is None
    r = judge_synth(view=None)
    assert r['status'] == 'UNDECIDED' and 'format index' in r['why']


def test_judge_missing_window_is_partial_not_pass():
    w, h, px, mask = 128, 64, b'\x00\x00\x00\xff' * (128 * 64), bytes(128 * 64)
    lines = fake_log('gen_x', w, h, px)
    cut = [i for i, ln in enumerate(lines) if ln.startswith('agxfw fbc window 64 0')][0]
    att = P.parse_lines(lines[:cut - 1])['gen_x'][-1]            # drop the second window (its legend line precedes the window line)
    r = P.judge_attempt(att, w, h, px, mask)
    assert r['status'] == 'PARTIAL' and r['missing_windows'] == 1


def test_legend_rule_contains_exact_histogram():
    w, h, px, mask = synth()
    pix = P.read_pix_text(P.make_pix('gen_x', w, h, px, mask))
    att = P.parse_lines(fake_log('gen_x', w, h, px, {(8, 3): '11223344'}))['gen_x'][-1]
    r = P.judge_attempt(att, w, h, px, mask, pix)
    assert r['legend_contains'] is True and r['legend_all_equal'] is False
    att = P.parse_lines(fake_log('gen_x', w, h, px, {(1, 1): '11223344', (2, 1): '000000ff'}))['gen_x'][-1]
    assert P.judge_attempt(att, w, h, px, mask, pix)['legend_contains'] is False


# ---------------------------------------------------------------- byte-count band
def exp_target(w, h, pixels_fn, fmt=70):
    bpp = fbc.FORMATS[fmt][1]
    img = b''.join(pixels_fn(x, y) for y in range(h) for x in range(w))
    post = fbc.encode(img, w, h, fmt)
    L = fbc.Layout(w, h, bpp)
    return C.Target(0x1000, post, w, h, fmt, 1, [(L.data, L.meta, 0x7f)], 0, 'color0')


def test_band_uniform_picture_has_no_deviating_subtile():
    t = exp_target(64, 64, lambda x, y: b'\x01\x02\x03\x04')
    b = byteband.band(t)
    assert (b['nonuniform'], b['outside'], b['tags_likely'], b['tags_max'], b['words_max']) == (0, 0, 0, 0, 0)


def test_band_one_nonuniform_subtile():
    t = exp_target(64, 64, lambda x, y: b'\xff\xff\xff\xff' if (x, y) == (3, 1) else b'\x00\x00\x00\xff')
    b = byteband.band(t)
    assert b['nonuniform'] == 1 and b['tags_likely'] == 1 and b['tags_max'] == 1
    assert 0 < b['words_max'] <= 256        # at most the rest of one 16x16 tile (256 words)


def test_band_outside_subtiles_are_empty_in_hardware():
    t = exp_target(20, 20, lambda x, y: b'\x00\x00\x00\xff', 70)
    b = byteband.band(t)
    assert b['outside'] > 0 and b['tags_likely'] == b['outside']


def test_band_uncertain_uniform_subtile_counts_only_in_max():
    t = exp_target(64, 64, lambda x, y: b'\x00\x00\x00\xff')
    mask = bytearray(64 * 64)
    mask[5 * 64 + 5] = 1
    b = byteband.band(t, bytes(mask))
    assert b['tags_likely'] == 0 and b['tags_max'] == 1 and b['words_max'] >= 1


# ---------------------------------------------------------------- the data of the real sets
@needs_all
def test_every_set_without_capture_counterpart_has_pixel_data():
    rows = no_counterpart()
    assert len(rows) >= 76
    lacking = []
    for r in rows:
        n = r['name']
        if not (os.path.exists('%s/%s.rgba' % (SETS, n)) and os.path.exists('%s/%s.mask' % (SETS, n))):
            lacking.append(n)          # byte-style sets: gen_t0_cc, gen_t0_vp (variants of a capture dump), the two m2 bisect sets and the two depth-only FAIL sets have no picture of their own
            continue
        assert os.path.exists('%s/%s.pix' % (SETS, n)), n
    assert sorted(lacking) == sorted(['gen_t0_cc', 'gen_t0_vp', 'gen_t0_dev', 'gen_rtri_dev', 'gen_c_a09_depthonly_zrange_cull', 'gen_c2_g09_depthonly_96x80_three_draws_r2'])


@needs_all
def test_pix_files_are_consistent_with_rgba_and_mask():
    n_checked = 0
    for r in no_counterpart():
        n = r['name']
        pp = '%s/%s.pix' % (SETS, n)
        if not os.path.exists(pp):
            continue
        w, h, px = P.read_rgba('%s/%s.rgba' % (SETS, n))
        mask = P.read_mask('%s/%s.mask' % (SETS, n), w, h)
        d = P.read_pix(pp)
        assert (d['w'], d['h']) == (w, h) and d['name'] == n
        assert sum(d['classes'].values()) == w * h
        assert d['classes'] == {k: mask.count(i) for i, k in enumerate(('exact', 'edge', 'approx', 'undef'))}
        assert d['total_all'] == collections.Counter(px[i:i + 4].hex() for i in range(0, len(px), 4))
        assert d['total_exact'] == collections.Counter(px[4 * i:4 * i + 4].hex() for i in range(w * h) if mask[i] == 0)
        assert [(x['x0'], x['y0'], x['cw'], x['ch']) for x in d['wins']] == P.windows(w, h)
        assert sum(sum(x['all'].values()) for x in d['wins']) == w * h
        assert sum(x['nonexact'] for x in d['wins']) == w * h - d['classes']['exact']
        # the file is what the generator writes (no hand-made numbers)
        assert open(pp).read() == P.make_pix(n, w, h, px, mask), n
        # sz: the two-colour counts of the set's .txt are the same numbers as this data
        if r['kind'] == 'size ladder':
            import re
            m = re.search(r'background (\d+), triangle (\d+) over all pixels', open('%s/%s.txt' % (SETS, n)).read())
            if m:
                assert sorted(d['total_all'].values()) == sorted([int(m.group(1)), int(m.group(2))]) or int(m.group(2)) == 0
        n_checked += 1
    assert n_checked >= 70


# ---------------------------------------------------------------- against the real hardware run
@needs_all
@needs_logs
def test_sz_hardware_pictures_pass_the_judge():
    res = P.judge_log(SETS, LOGS)
    sz = {n: r for n, r in res.items() if n.startswith('gen_sz_')}
    assert len(sz) >= 15
    assert all(r['status'] == 'PASS' for r in sz.values()), {n: r['why'] for n, r in sz.items() if r['status'] != 'PASS'}
    assert all(r['legend_all_equal'] for r in sz.values())            # the sz verdict (counts over all pixels) is the strong form of the rule


@needs_all
@needs_logs
def test_tag_prediction_equals_hardware_on_the_sz_ladder():
    hw = byteband.parse_hw(LOGS)
    n = 0
    for (name, ti), h in hw.items():
        if not name.startswith('gen_sz_') or name == 'gen_sz_64x64':          # the control's .exp is the capture's own dump
            continue
        e = C.Expected.read('%s/%s.exp' % (SETS, name), strict=False)
        w, hh, px = P.read_rgba('%s/%s.rgba' % (SETS, name))
        b = byteband.band(e.targets[ti], P.read_mask('%s/%s.mask' % (SETS, name), w, hh))
        assert h['tother'] == b['tags_likely'], name
        assert h['pre'] + h['other'] <= b['words_max'], name
        n += 1
    assert n >= 14


# ---------------------------------------------------------------- the offline triage table and the index
TABLE = 'RESULTS-table.tsv'


@needs_all
@needs_logs
@pytest.mark.skipif(not os.path.exists(TABLE), reason='hardware results table not present')
def test_judge_offline_covers_every_judge_set_and_is_reproducible(tmp_path):
    from tools.agxgen import m5c
    out = str(tmp_path / 'j.tsv')
    res = m5c.judge_offline(TABLE, LOGS, ALL, out)
    with open(TABLE) as f:
        want = {r['name'] for r in csv.DictReader(f, delimiter='\t') if r['verdict'] in ('JUDGE', 'FAIL')}
    assert len(want) == 51
    assert {r['set'] for r in res} == want
    assert open(out).read() == open(ALL + '/judge-offline.tsv').read()
    assert {r['consistent'] for r in res} <= {'yes', 'no', 'undecidable'}
    # nothing is judged consistent that the pixels contradict
    assert all(r['consistent'] == 'no' for r in res if r['pixel_verdict'] == 'FAIL')
    # a set whose picture has no deviating subtile would have to be byte-exact: none of the JUDGE sets is one
    assert not [r for r in res if r.get('pred_words_differ_max') == 0 and r['hw_pre_pass'] not in ('', 0, '0')]


@needs_all
def test_setindex_pin_moves_no_id_and_lists_the_pix_files(tmp_path):
    import subprocess
    out = str(tmp_path)
    subprocess.run([sys.executable, '-m', 'tools.agxgen.setindex', '--out', out, '--pin', ALL + '/index.tsv'], cwd=ROOT, check=True, capture_output=True)
    assert open(out + '/index.tsv').read() == open(ALL + '/index.tsv').read()           # same ids, same rows
    assert open(out + '/sets.patch').read() == open(ALL + '/sets.patch').read()
    assert sorted(os.listdir(out + '/sets')) == sorted(os.listdir(SETS))                # the .pix links are what setindex itself produces


# ---------------------------------------------------------------- depth / stencil planes (depthfail-report.md: depth-only sets have no .rgba, so they were `bytes` style and could never pass)
def planes(name):
    """[(kind, depth.bin path, depth.mask path, w, h, bytes per pixel)] of the planes a set carries (raw little-endian words, one per pixel, no header)"""
    out = []
    e = C.Expected.read('%s/%s.exp' % (SETS, name), strict=False)
    for t in e.targets:
        if t.name == 'depth' and t.fmt in (252, 250) and os.path.exists('%s/%s.depth.bin' % (SETS, name)):
            out.append(('depth', t.w, t.h, 4 if t.fmt == 252 else 2))
        if t.name == 'depth' and t.fmt == 253 and os.path.exists('%s/%s.stencil.bin' % (SETS, name)):
            out.append(('stencil', t.w, t.h, 1))
    if any(t.fmt == 260 for t in e.targets):
        for k, b in (('depth', 4), ('stencil', 1)):
            if os.path.exists('%s/%s.%s.bin' % (SETS, name, k)):
                out.append((k, e.targets[0].w, e.targets[0].h, b))
    return out


@needs_all
def test_every_set_with_a_depth_or_stencil_image_has_plane_pixel_data():
    n = 0
    for r in index_rows():
        name = r['name']
        for kind in ('depth', 'stencil'):
            b = '%s/%s.%s.bin' % (SETS, name, kind)
            if not os.path.exists(b):
                continue
            pp = '%s/%s.%s.pix' % (SETS, name, kind)
            assert os.path.exists(pp), pp
            d = P.read_pix(pp)
            raw = open(b, 'rb').read()
            mask = open('%s/%s.%s.mask' % (SETS, name, kind), 'rb').read()[20:]
            assert d['bpp'] * d['w'] * d['h'] == len(raw) and len(mask) == d['w'] * d['h']
            assert d['total_all'] == collections.Counter(raw[i:i + d['bpp']].hex() for i in range(0, len(raw), d['bpp']))
            assert d['classes']['exact'] == mask.count(0)
            assert open(pp).read() == P.make_pix(name, d['w'], d['h'], raw, mask, d['bpp'], kind)
            n += 1
    assert n >= 22


@needs_all
def test_depth_only_sets_get_the_pixel_style():
    sty = {r['name']: r['verdict_style'] for r in index_rows()}
    for n in ('gen_c_a09_depthonly_zrange_cull', 'gen_c2_g09_depthonly_96x80_three_draws_r2'):
        assert 'depth' in sty[n] and sty[n].startswith('pixels'), (n, sty[n])


def test_judge_planes_ignores_edge_subtiles_and_flags_exact_differences():
    from tools.agxgen import fbc as F
    w, h = 64, 64
    words = [struct.pack('<f', 1.0 if x < 20 else 0.5) for y in range(h) for x in range(w)]
    img = b''.join(words)
    mask = bytearray(w * h)
    for y in range(h):
        mask[y * w + 19] = mask[y * w + 20] = 1
    storage = F.encode(img, w, h, 252)
    L = F.Layout(w, h, 4)
    ok = P.judge_planes(img, bytes(mask), storage[:L.data], storage[L.data:L.data + L.meta], w, h, 252)
    assert ok['status'] == 'PASS' and ok['exact_diff'] == 0
    bad = bytearray(img)
    bad[4 * (5 * w + 3):4 * (5 * w + 3) + 4] = struct.pack('<f', 0.25)
    st2 = F.encode(bytes(bad), w, h, 252)
    r = P.judge_planes(img, bytes(mask), st2[:L.data], st2[L.data:L.data + L.meta], w, h, 252)
    assert r['status'] == 'FAIL' and r['exact_diff'] == 1 and r['first'][:2] == (3, 5)
    edge = bytearray(img)
    edge[4 * (5 * w + 19):4 * (5 * w + 19) + 4] = struct.pack('<f', 0.25)       # an edge-class pixel may differ
    st3 = F.encode(bytes(edge), w, h, 252)
    r = P.judge_planes(img, bytes(mask), st3[:L.data], st3[L.data:L.data + L.meta], w, h, 252)
    assert r['status'] == 'PASS' and r['edge_diff'] == 1


def test_parse_dump_lines_roundtrip():
    data = bytes(range(64)) * 2
    tags = bytes([3, 0x7f] * 8)
    lines = ['agxfw fbc data %x %s' % (o, data[o:o + 32].hex()) for o in range(0, len(data), 32)] + ['agxfw fbc tags %x %s' % (o, tags[o:o + 32].hex()) for o in range(0, len(tags), 32)]
    d, t = P.parse_dump(lines)
    assert (d, t) == (data, tags)


@needs_all
def test_g09_r2_has_no_float32_tie_pixels():
    raw = open(SETS + '/gen_c2_g09_depthonly_96x80_three_draws_r2.depth.bin', 'rb').read()
    words = collections.Counter(struct.unpack_from('<I', raw, i)[0] for i in range(0, len(raw), 4))
    assert 0x3ee66667 not in words and 0x3f199999 not in words and words[0x3ee66666] > 0
    assert open(SETS + '/gen_c2_g09_depthonly_96x80_three_draws_r2.rpl', 'rb').read() == open('./scratch/agxgen/m4b/gen_c2_g09_depthonly_96x80_three_draws.rpl', 'rb').read()


@needs_all
def test_captured_hardware_depth_records_decode_without_unknown_records():
    # the monitor-side decode of a hardware dump relies on fbc.decode: every record of the captured depth targets (hardware after-pass dumps) must decode
    from tools.agxgen import fbc as F
    n = 0
    for name in ('gen_depth', 'gen_deponly', 'gen_bias', 'gen_depgt'):
        p = '%s/%s.exp' % (SETS, name)
        if not os.path.exists(p):
            continue
        for t in C.Expected.read(p, strict=False).targets:
            if t.fmt == 252:
                st = collections.Counter()
                F.decode(t.post, t.w, t.h, 252, stats=st)
                assert st['unknown'] == 0 and st['comp'] > 0, (name, st)
                n += 1
    assert n >= 3


@needs_all
def test_depth_only_dump_round_trip_judges_pass_on_our_own_planes():
    from tools.agxgen import fbc as F
    for name in ('gen_c_a09_depthonly_zrange_cull', 'gen_c2_g09_depthonly_96x80_three_draws_r2'):
        t = P.exp_target(SETS, name, 'depth')
        L = F.Layout(t.w, t.h, 4)
        data, tags = t.post[:L.data], t.post[L.data:L.data + L.meta]
        lines = ['agxfw fbc tags %x %s' % (o, tags[o:o + 32].hex()) for o in range(0, len(tags), 32)] + ['agxfw fbc data %x %s' % (o, data[o:o + 32].hex()) for o in range(0, len(data), 32)]
        d, g = P.parse_dump(lines)
        raw = open('%s/%s.depth.bin' % (SETS, name), 'rb').read()
        mk = P.read_mask('%s/%s.depth.mask' % (SETS, name), t.w, t.h)
        r = P.judge_planes(raw, mk, d, g, t.w, t.h, t.fmt)
        assert r['status'] == 'PASS' and r['exact_diff'] == 0, (name, r)
