# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Task m5f: the pixel verdict of the integration image 88fd6ddaf350cc0f53085ad25609ff0c6ea1ad22 (the monitor DECODES the target's own format) and the corrected references for it.  Written before the
m5f code of tools/agxgen/m5e.py.

What the hardware run reported on that image (HANDOVER-FOR-HW.md "RESULTS integration image"): 77 sets pixel PASS; id 211 (bgra8) `got 0xff1ca854 expected 0xff54a81c` (R/B exchanged); id 231 (rgb10a2)
`got 0xffba8d52 expected 0xc7ba8d52`; 326 (rgba16f) staged unflagged; 320 without reference files.  The monitor source of that commit (agx_fbc_cmd.c colour_verdict: the colour target is picked BY NAME,
decoded with its own MTLPixelFormat, viewed with agx_fbc_to_rgba8, compared with the 4-byte-per-pixel RGBA8 <set>.rgba) explains all of it; the host harness compiles the monitor's own functions of that commit."""
import collections
import csv
import glob
import os
import random
import re
import shutil
import struct
import subprocess
import sys

import pytest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
from tools.agxgen import container as C, fbc, m5e as M, pixel as P      # noqa: E402

ALL = './scratch/agxgen/all'
SETS = ALL + '/sets'
M5E = './scratch/agxgen/m5e'
M5F = './scratch/agxgen/m5f'
RUNS = 'hw/runs'
HW = './scratch/hw-s1-wt'
IMAGE = '88fd6ddaf350cc0f53085ad25609ff0c6ea1ad22'
GCC = shutil.which('gcc') or shutil.which('clang')
S211 = 'gen_c_b08_bgra8_scissor_cull_clear'
S231 = 'gen_c_b09_rgb10a2_scissor_clear'
S326 = 'gen_c_b02_blend_f16_overlap_r2'
S320 = 'gen_sz_256x256_tl64_r2'
FOUR = [S211, S231, S326, S320]


def _has_image():
    """the integration commit is in the repository of HW (the worktree itself moves on: the sources are taken from the commit with git archive, read only)"""
    try:
        return subprocess.run(['git', '-C', HW, 'cat-file', '-e', IMAGE + '^{commit}'], capture_output=True).returncode == 0
    except OSError:
        return False


needs_all = pytest.mark.skipif(not os.path.exists(ALL + '/index.tsv'), reason='./scratch/agxgen/all not present')
needs_m5e = pytest.mark.skipif(not os.path.exists(M5E + '/index.tsv'), reason='./scratch/agxgen/m5e not generated')
needs_m5f = pytest.mark.skipif(not os.path.exists(M5F + '/index.tsv'), reason='./scratch/agxgen/m5f not generated')
needs_c = pytest.mark.skipif(not (GCC and _has_image()), reason='no C compiler, or the integration commit %s is not in %s' % (IMAGE[:8], HW))


@pytest.fixture(scope='module')
def harness(tmp_path_factory):
    top = tmp_path_factory.mktemp('h5f')
    exe = str(top / 'h')
    tar = subprocess.run(['git', '-C', HW, 'archive', IMAGE, 'openboot/src', 'win/gpu/agxkmd/core'], capture_output=True)
    assert tar.returncode == 0, tar.stderr[-300:]
    subprocess.run(['tar', '-x', '-C', str(top)], input=tar.stdout, check=True)
    S, D = str(top / 'openboot/src'), str(top / 'win/gpu/agxkmd/core')
    r = subprocess.run([GCC, '-O1', '-I' + S, '-I' + D, '-o', exe, os.path.join(os.path.dirname(__file__), 'm5f_harness.c'), D + '/agx_fbc.c', D + '/agx_fbc_view.c', S + '/agx_rplfile.c'],
                       capture_output=True, text=True)
    assert r.returncode == 0, r.stderr[-800:]
    return exe


def stick(tmp, files):
    """a directory of symlinks name.ext -> path (the stick's /agxreplay)"""
    d = tmp / ('stick%d' % len(list(tmp.glob('stick*'))))
    d.mkdir()
    for dst, src in files:
        os.symlink(src, str(d / dst))
    return d


def m5f_rows():
    with open(M5F + '/index.tsv') as f:
        return list(csv.DictReader(f, delimiter='\t'))


def run_c(exe, d, names):
    out = subprocess.run([exe, 'verdict', str(d)] + names, capture_output=True, text=True, timeout=120).stdout.splitlines()
    return out


# ---------------------------------------------------------------- what the image converts: the per-format rule
RULES = {  # MTLPixelFormat -> (name, bytes per pixel): agx_fbc.c fd[] at the image
    10: ('r8', 1), 23: ('r16u', 2), 25: ('r16f', 2), 30: ('rg8', 2), 55: ('r32f', 4), 65: ('rg16f', 4), 70: ('rgba8', 4), 71: ('srgba8', 4), 80: ('bgra8', 4), 90: ('rgb10a2', 4),
    110: ('rgba16u', 8), 115: ('rgba16f', 8), 125: ('rgba32f', 16), 252: ('depth32f', 4), 253: ('stencil8', 1)}


@needs_c
def test_format_table_of_the_transcription_is_the_monitors(harness):
    out = subprocess.run([harness, 'fmtmap'], capture_output=True, text=True).stdout.split('\n')
    got = {int(a): int(c) for a, b, c in (ln.split() for ln in out if ln)}
    assert got == {k: v[1] for k, v in RULES.items()}
    assert {k: v for k, v in M.FBC_FORMATS.items()} == RULES


def raw_texels(mtl, n=64, seed=1):
    rnd = random.Random(seed * 1000 + mtl)
    bpp = RULES.get(mtl, ('', 4))[1]
    b = bytearray(rnd.randrange(256) for _ in range(n * bpp))
    if mtl in (25, 65, 115):                         # half floats: add the special values the conversion has branches for
        specials = [0x0000, 0x8000, 0x3c00, 0x3800, 0x7c00, 0xfc00, 0x7e00, 0x0001, 0x03ff, 0x0400, 0x3bff, 0x3555, 0xbc00, 0x7bff]
        for i, v in enumerate(specials):
            struct.pack_into('<H', b, (2 * i) % (n * bpp - 1), v)
    if mtl in (55, 125, 252):
        specials = [0, 0x80000000, 0x3f800000, 0x3f000000, 0x7f800000, 0xff800000, 0x7fc00000, 1, 0x007fffff, 0x00800000, 0x3f7fffff, 0x3b808081]
        for i, v in enumerate(specials):
            struct.pack_into('<I', b, (4 * i) % (n * bpp - 3), v)
    return bytes(b), n


@needs_c
@pytest.mark.parametrize('mtl', sorted(RULES) + [92, 93, 72, 73, 20, 53, 60, 124, 1, 250, 260])
def test_python_view_equals_the_monitors_agx_fbc_to_rgba8(harness, tmp_path, mtl):
    """every format the monitor knows, and the formats it does not (decoded and viewed as RGBA8): 64 random + special texels, byte for byte"""
    raw, n = raw_texels(mtl)
    bpp = RULES.get(mtl, ('', 4))[1]
    f = tmp_path / 'raw.bin'
    f.write_bytes(raw)
    out = subprocess.run([harness, 'view', str(mtl), '8', '8', str(f)], capture_output=True, text=True).stdout.strip()
    assert out == M.to_rgba8(mtl, raw, 8, 8).hex(), mtl
    assert len(raw) == n * bpp


def test_view_rules_in_words():
    """the per-format rule the reference .rgba must follow, as texel -> RGBA8 bytes (the reference is 4 bytes per pixel for EVERY format)"""
    v = lambda mtl, raw: M.to_rgba8(mtl, bytes.fromhex(raw), 1, 1).hex()
    assert v(70, '11223344') == '11223344' and v(71, '11223344') == '11223344'
    assert v(80, '1ca854ff') == '54a81cff'                                       # bgra8: memory B G R A -> R G B A
    assert v(90, '528dbac7') == '528dbaff'                                       # rgb10a2: the first three BYTES of the word, alpha forced to 255 (default branch: 2-bit alpha and B bits 24..29 are dropped)
    assert v(90, '528dba00') == '528dbaff'
    assert v(115, '00' * 6 + '003c') == '000000ff'                               # half floats: round(clamp(v, 0, 1) * 255), NaN -> 0
    assert v(115, '003c' '0038' '0034' '003c') == 'ff8040ff'                     # 1.0, 0.5 (127.5 -> 128), 0.25 (63.75 -> 64), 1.0
    assert v(115, '00bc' '007c' '007e' '00fc') == '00ff0000'                     # -1, +inf, NaN, -inf: 0, 255, 0, 0
    assert v(252, '0000803f') == 'ffffffff' and v(252, '0000003f') == '808080ff'  # depth32f: grey of round(255 * d), alpha 255
    assert v(10, '7f') == '7f7f7fff'                                             # 1 byte: grey (default branch)
    assert v(30, '1122') == '112200ff'                                           # 2 bytes: two channels
    assert v(92, '11223344') == '11223344'                                       # a format the monitor does not know: decoded and viewed as RGBA8


# ---------------------------------------------------------------- the two failures, reproduced by the monitor's own code
@needs_c
@needs_all
@needs_m5e
def test_the_hardware_failures_of_211_and_231_reproduce_on_the_image_c_code(harness, tmp_path):
    """the m5e files (the old image's RGBA8-only convention) through the 88fd6dda functions give the very numbers of the console log"""
    files = []
    for n in (S211,):
        files += [(n + e, '%s/%s%s' % (M5E, n, e)) for e in ('.exp', '.rgba', '.mask')]
    for n in (S231, S326):
        files += [(n + e, '%s/needs-monitor-change/%s%s' % (M5E, n, e)) for e in ('.exp', '.rgba', '.mask')]
    out = run_c(harness, stick(tmp_path, files), [S211, S231, S326])
    t = '\n'.join(out)
    assert 'fmt 80: exact 3921 (3921 differ), edge 175 (175 differ)' in t
    assert 'first differing required pixel (0,0) got 0xff1ca854 expected 0xff54a81c' in t
    assert 'fmt 90: exact 3756 (3756 differ), edge 340 (340 differ)' in t
    assert 'first differing required pixel (0,0) got 0xffba8d52 expected 0xc7ba8d52' in t
    assert S326 + ': pixels 64x64: target 0 color0 fmt 115: exact 3686 (0 differ)' in t  and t.count('FAIL') == 2          # 326's m5e file was already right for this image


@needs_all
@needs_m5e
def test_211_is_a_double_swap_numerically():
    w, h, picture = P.read_rgba('%s/%s.rgba' % (SETS, S211))
    _, _, m5e_ref = P.read_rgba('%s/%s.rgba' % (M5E, S211))
    t = C.Expected.read('%s/%s.exp' % (SETS, S211), strict=True).targets[0]
    mem, _ = fbc.decode(t.post, w, h, 80, tagplane=t.post[fbc.Layout(w, h, 4).data:])
    assert mem[:4].hex() == '1ca854ff'                                           # the texel in memory: B 1c, G a8, R 54, A ff
    assert M.to_rgba8(80, mem[:4], 1, 1).hex() == '54a81cff' == picture[:4].hex()     # the monitor's view = our picture
    assert struct.unpack('<I', M.to_rgba8(80, mem[:4], 1, 1))[0] == 0xff1ca854   # "got" of the log, as the little-endian word of the view bytes
    assert struct.unpack('<I', m5e_ref[:4])[0] == 0xff54a81c                     # "expected" of the log: the m5e file, swapped once more
    assert m5e_ref != picture and M.to_rgba8(80, m5e_ref, w, h) == picture       # swapping the m5e file once more gives our picture back: a double swap


@needs_all
def test_231_alpha_is_the_monitors_conversion_not_the_rasteriser():
    """0xc7 = the raw 32-bit texel's top byte: 2-bit alpha 3 (0xc0) | the B bits 24..29 (0x07); the monitor's view forces alpha 0xff, so the reference must carry 0xff"""
    w, h, picture = P.read_rgba('%s/%s.rgba' % (SETS, S231))
    t = C.Expected.read('%s/%s.exp' % (SETS, S231), strict=True).targets[0]
    words, _ = fbc.decode(t.post, w, h, 90, tagplane=t.post[fbc.Layout(w, h, 4).data:])
    W = struct.unpack('<%dI' % (w * h), words)
    assert collections.Counter(x >> 30 for x in W) == {3: w * h}                 # the pass writes alpha 3 everywhere (and our reference has it)
    assert W[0] == 0xc7ba8d52 and (W[0] >> 24) == 0xc7 and (W[0] >> 30) == 3
    view = M.to_rgba8(90, words, w, h)
    assert view == picture                                                       # the batch .rgba of the set IS the monitor's view of our picture (low 24 bits | 0xff000000)
    assert all(x == (v & 0xffffff | 0xff000000) for x, v in zip(struct.unpack('<%dI' % (w * h), view), W))
    assert struct.unpack('<I', view[:4])[0] == 0xffba8d52                        # "got" of the log


@needs_all
def test_231_line_25_8_is_the_8_bit_layout_decode_of_the_compressed_subtiles():
    """`render 16` decodes as `rgba8` (log: `fbc planes 64 64 rgba8`), the hardware wrote 37 compressed subtiles (our image: 37 raw subtiles = the same 1184 pixels, bounding box x 8..55 y 8..51 =
    the log's box); with the 8-bit record layout the 10-bit records decode to garbage there.  FINDING for the line; whether the 10-bit decode of those records equals our picture is NOT in the log."""
    t = C.Expected.read('%s/%s.exp' % (SETS, S231), strict=True).targets[0]
    L = fbc.Layout(64, 64, 4)
    tp = t.post[L.data:]
    raw = set()
    for ty in range(L.nty):
        for tx in range(L.ntx):
            for k, tg in enumerate(L.tags(tp, tx, ty)):
                if tg == 0x7f:
                    raw |= {(tx * 16 + fbc.POS256[k * 32 + i][0], ty * 16 + fbc.POS256[k * 32 + i][1]) for i in range(32)}
    assert len(raw) == 37 * 32 and (25, 8) in raw
    assert (min(x for x, y in raw), max(x for x, y in raw), min(y for x, y in raw), max(y for x, y in raw)) == (8, 55, 8, 51)
    mk = P.read_mask('%s/%s.mask' % (SETS, S231), 64, 64)
    assert mk[8 * 64 + 25] == 0                                                  # (25,8) is an exact-class pixel, not an edge pixel
    log = RUNS + '/reg-gi-pix-6/console.log'
    if not os.path.exists(log):
        pytest.skip('hardware log not present')
    text = open(log, errors='replace').read()
    assert 'agxfw fbc planes 64 64 rgba8 1 16384 128' in text                    # render 16 decoded the rgb10a2 target as rgba8
    assert 'subtiles 91 solid, 0 raw, 37 compressed, 0 empty, 0 undecodable' in text
    assert 'tag bytes 128: 91 = expected, 0 still pre-pass, 37 other' in text    # the 37 subtiles whose tag the hardware wrote differently from our raw 0x7f
    assert '3161 equal, 935 differ; first differing pixel (25,8) got 0xc7ba9052 expected 0xc7ba8d52; box x 8..55 y 8..51' in text
    assert 935 <= len(raw)                                                       # every differing pixel lies in those subtiles
    assert 0xc7ba9052 - 0xc7ba8d52 == 3 << 8                                     # the 3 codes sit in byte 1 of the raw word: bits 8..15 straddle R[9:8] and G[5:0], a field boundary of the 10-bit layout


# ---------------------------------------------------------------- the transcription of the image's verdict
@needs_all
@needs_m5e
def test_new_convention_verdict_of_the_old_m5e_files_matches_the_hardware():
    """pixel_verdict(convention=88fd6dda) on the m5e files reproduces the three hardware outcomes: 211 and 231 FAIL with the logged first pixels, 326 PASS"""
    def v(n, d):
        b, rg, mk = (open('%s/%s%s' % (d, n, e), 'rb').read() for e in ('.exp', '.rgba', '.mask'))
        return M.pixel_verdict(b, rg, mk, convention=M.CONV_NEW)
    r = v(S211, M5E)
    assert r['status'] == 'FAIL' and r['exact'] == [3921, 3921] and r['edge'] == [175, 175] and struct.unpack('<I', bytes.fromhex(r['first'][2]))[0] == 0xff1ca854
    assert struct.unpack('<I', bytes.fromhex(r['first'][3]))[0] == 0xff54a81c
    r = v(S231, M5E + '/needs-monitor-change')
    assert r['status'] == 'FAIL' and r['exact'] == [3756, 3756] and r['edge'] == [340, 340] and struct.unpack('<I', bytes.fromhex(r['first'][2]))[0] == 0xffba8d52
    r = v(S326, M5E + '/needs-monitor-change')
    assert r['status'] == 'PASS' and r['exact'] == [3686, 0]
    r = M.pixel_verdict(*(open('%s/%s%s' % (M5E, S211, e), 'rb').read() for e in ('.exp', '.rgba', '.mask')))      # the default is still the old image: the m5e file passes there
    assert r['status'] == 'PASS'


# ---------------------------------------------------------------- the generator
@needs_all
@needs_m5e
def test_old_convention_build_reproduces_m5e_byte_for_byte(tmp_path):
    rows = M.build(ALL, str(tmp_path))                                            # default convention = the one m5e was written for
    assert len(rows) == 53
    for f in sorted(glob.glob(M5E + '/**/*', recursive=True)):
        if os.path.isdir(f):
            continue
        g = str(tmp_path) + f[len(M5E):]
        assert os.path.exists(g), f
        assert open(f, 'rb').read() == open(g, 'rb').read(), f


@needs_all
@needs_m5e
def test_delta_for_the_image_is_exactly_the_four_sets():
    assert sorted(M.delta_sets(ALL, M5E, convention=M.CONV_NEW)) == sorted(FOUR)


@needs_all
@needs_m5e
def test_new_convention_build_equals_the_delivered_m5f(tmp_path):
    rows = M.build(ALL, str(tmp_path), convention=M.CONV_NEW, only=FOUR)
    assert sorted(r['name'] for r in rows) == sorted(FOUR)
    assert os.path.exists(M5F + '/index.tsv') and os.path.exists(M5F + '/handover.md')
    for n in FOUR:
        for e in ('.exp', '.rgba', '.mask'):
            assert open('%s/%s%s' % (tmp_path, n, e), 'rb').read() == open('%s/%s%s' % (M5F, n, e), 'rb').read(), n + e


@needs_all
@needs_m5e
def test_new_convention_for_all_other_pixel_sets_changes_nothing(tmp_path):
    """every stage-now set of m5e other than 211: the new reference equals the m5e file byte for byte, so the files staged for them stay valid on the new image"""
    rows = M.build(ALL, str(tmp_path), convention=M.CONV_NEW)
    by = {r['name']: r for r in rows}
    n_same = 0
    for r in csv.DictReader(open(M5E + '/index.tsv'), delimiter='\t'):
        n = r['name']
        if r['status'] != 'stage-now' or n == S211:
            continue
        for e in ('.exp', '.rgba', '.mask'):
            assert open('%s/%s%s' % (tmp_path, n, e), 'rb').read() == open('%s/%s%s' % (M5E, n, e), 'rb').read(), n + e
        n_same += 1
    assert n_same == 48 and by[S211]['status'] == 'stage-now'


@needs_all
@needs_m5f
def test_m5f_files_pass_against_our_own_picture_python_and_monitor_c(tmp_path, request):
    exe = request.getfixturevalue('harness') if GCC and _has_image() else None
    files = []
    for n in FOUR:
        r = next(r for r in m5f_rows() if r['name'] == n)
        assert r['self_verdict'] == 'PASS', r
        b, rg, mk = (open('%s/%s%s' % (M5F, n, e), 'rb').read() for e in ('.exp', '.rgba', '.mask'))
        v = M.pixel_verdict(b, rg, mk, convention=M.CONV_NEW)
        assert v['status'] == 'PASS' and v['target'] == 'color0', (n, v)
        e = M.exp2_open(b)
        assert e['flags'] == 1 and e['n'] == 1
        files += [(n + x, '%s/%s%s' % (M5F, n, x)) for x in ('.exp', '.rgba', '.mask')]
    assert M.pixel_verdict(*(open('%s/%s%s' % (M5F, S211, e), 'rb').read() for e in ('.exp', '.rgba', '.mask')))['status'] == 'FAIL'     # the m5f 211 file is for the NEW image only
    if exe:
        out = '\n'.join(run_c(exe, stick(tmp_path, files), FOUR))
        assert out.count('PASS') == 4 and 'FAIL' not in out, out
        assert S320 + ': pixels 256x256: target 0 color0 fmt 70' in out


@needs_all
@needs_m5f
def test_m5f_references_are_the_monitor_view_of_our_picture():
    """our own picture, texel by texel: the reference of each colour set equals agx_fbc_to_rgba8 of the decoded .exp target on every exact / approx pixel"""
    for n in (S211, S231, S326):
        t = C.Expected.read('%s/%s.exp' % (M5F, n), strict=False).targets[0]
        w, h = t.w, t.h
        bpp = RULES[t.fmt][1]
        img, _ = fbc.decode(t.post, w, h, t.fmt, tagplane=t.post[fbc.Layout(w, h, bpp).data:])
        view = M.to_rgba8(t.fmt, img, w, h)
        _, _, ref = P.read_rgba('%s/%s.rgba' % (M5F, n))
        mk = P.read_mask('%s/%s.mask' % (M5F, n), w, h)
        for i in range(w * h):
            if mk[i] & 3 in (0, 2):
                assert view[4 * i:4 * i + 4] == ref[4 * i:4 * i + 4], (n, i % w, i // w)


@needs_all
@needs_m5f
def test_m5f_holds_only_the_four_sets_no_rpl_and_pins_no_id():
    names = sorted({os.path.basename(f).split('.')[0] for f in glob.glob(M5F + '/gen_*')})
    assert names == sorted(FOUR)
    for f in glob.glob(M5F + '/**/*', recursive=True):
        assert not f.endswith(('.rpl', '.crc', '.patch')), f
    rows = {r['name']: r for r in csv.DictReader(open(ALL + '/index.tsv'), delimiter='\t')}
    for r in m5f_rows():
        assert int(r['id']) == int(rows[r['name']]['id'])
    assert sorted(int(r['id']) for r in m5f_rows()) == [211, 231, 320, 326]
    from tools.agxgen import setindex as S
    cur, sup, ids, table, n = S.run('./scratch/agxgen-scratch-m5f/pin', quiet=True, pin_path=S.DEFAULT_PIN)
    assert [r for r in rows if ids.get(r) != int(rows[r]['id'])] == []


@needs_all
@needs_m5f
def test_handover_names_the_image_and_every_file():
    t = open(M5F + '/handover.md').read()
    assert IMAGE in t and '2ff80934' in t                                          # the image the files are for, and the one m5e's 211 file remains valid for
    for r in m5f_rows():
        assert r['name'] in t and ('| %s |' % r['id']) in t
        for e in ('.exp', '.rgba', '.mask'):
            assert 'm5f/%s%s' % (r['name'], e) in t


# ---------------------------------------------------------------- the hardware pictures of the integration run
def pix_log(n):
    for lp in sorted(glob.glob(RUNS + '/reg-gi-pix*/console.log')):
        if n in P.parse_log(lp):
            return lp
    return None


@needs_all
@needs_m5f
def test_hardware_picture_of_211_equals_the_m5f_reference():
    lp = pix_log(S211)
    if lp is None:
        pytest.skip('hardware log not present')
    res = M.simulate_on_logs(M5F, SETS, [lp], names={S211}, convention=M.CONV_NEW)
    assert res[S211]['status'] == 'PASS' and res[S211]['bad'] == {} and res[S211]['seen'] == 4096, res
    old = M.simulate_on_logs(M5E, SETS, [lp], names={S211}, convention=M.CONV_NEW)         # the m5e file against the same hardware picture: FAIL, as logged
    assert old[S211]['status'] == 'FAIL'


@needs_all
@needs_m5f
def test_hardware_picture_of_320_is_consistent_with_the_m5f_reference():
    lp = pix_log(S320)
    if lp is None:
        pytest.skip('hardware log not present')
    res = M.simulate_on_logs(M5F, SETS, [lp], names={S320}, convention=M.CONV_NEW)
    assert res[S320]['status'] in ('PASS', 'PARTIAL') and res[S320]['bad'] == {}, res
    assert res[S320]['seen'] >= 60000, res


@needs_all
def test_231_and_326_have_no_readable_hardware_picture():
    """render 16 printed the windows with the rgba8 interpretation: not a picture of an rgb10a2 / rgba16f target (326: a window of half-float words)"""
    lp = pix_log(S231)
    if lp is None:
        pytest.skip('hardware log not present')
    assert P.view_fn(90) is None and P.view_fn(115) is None
    lp = pix_log(S326)
    assert lp is not None
    leg = P.parse_log(lp)[S326][0][(0, 0)]['legend']
    assert len(leg) == 63 and '34003800' in leg.values()                         # 326's window is the 8-bytes-per-pixel target read as 4-byte texels (half-float words as 'colours'): not our picture
    res = M.simulate_on_logs(M5F, SETS, [lp], names={S326}, convention=M.CONV_NEW)
    assert S326 not in res                                                       # no view for rgba16f: simulate_on_logs leaves it out rather than invent a verdict


def test_a_lost_row_is_unread_not_a_wrong_pixel():
    """simulate_on_logs: a pixel of a row the log lost is `unread` (PARTIAL), only a `#` pixel whose expected colour is in the legend counts as wrong (the set 325 of the integration run: 63x? rows lost, hardware pixel PASS)"""
    att = {(0, 0): dict(cw=4, ch=2, legend={'a': '11223344'}, counts={'a': 8}, other=0, rows={0: 'aaaa'})}       # row 1 lost
    pic = M.hardware_picture(att, 4, 2)
    assert sorted(pic) == [(0, 0), (1, 0), (2, 0), (3, 0)] and set(pic.values()) == {'11223344'}
    att[(0, 0)]['rows'][1] = 'aa#a'
    assert M.hardware_picture(att, 4, 2)[(2, 1)] is None


@needs_all
@needs_m5e
@needs_m5f
def test_staged_files_plus_m5f_agree_with_every_hardware_picture_of_the_integration_run(tmp_path):
    """the files of the integration run's stick (m5e, the m5f ones over them) against the pictures of all reg-gi-pix* logs (colour sets with a readable view): no simulated FAIL, and every set the hardware
    judged pixel PASS is PASS / PARTIAL here; 211 (hardware FAIL with the m5e file) is PASS with the m5f file"""
    logs = sorted(glob.glob(RUNS + '/reg-gi-pix*/console.log'))
    tsv = 'gen-integ-hw.tsv'
    if len(logs) < 14 or not os.path.exists(tsv):
        pytest.skip('hardware logs not present')
    for src in (M5E, M5E + '/needs-monitor-change', M5F):
        for f in glob.glob(src + '/gen_*'):
            shutil.copy(f, str(tmp_path / os.path.basename(f)))
    hw = {r['name']: r['category'] for r in csv.DictReader(open(tsv), delimiter='\t')}
    res = M.simulate_on_logs(str(tmp_path), SETS, logs, convention=M.CONV_NEW)
    assert len(res) >= 49
    for n, r in res.items():
        assert r['status'] in ('PASS', 'PARTIAL'), (n, r)
        if hw.get(n, '').startswith('pixel PASS'):
            assert r['status'] in ('PASS', 'PARTIAL'), n
    assert res[S211]['status'] == 'PASS' and hw[S211] == 'FAIL' and res[S320]['status'] == 'PASS'
