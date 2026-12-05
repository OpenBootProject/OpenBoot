# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Task m5e: in-monitor pixel verdict for the generated sets without a capture counterpart.  Written before tools/agxgen/m5e.py existed.

What the hardware run reported (RESULTS-HW.md section c): for the 49 JUDGE sets the monitor gave no pixel verdict (no flagged .exp, no .rgba / .mask on the stick); with them staged,
set 170 compared target 0 = DEPTH with the colour .rgba ("exact 3544 differ"); a depth-only set has no loadable reference.  The monitor source (OpenBoot-hwrun-build, the image 2ff80934) says:
render 12 of an .exp whose header flag @0x18 has bit 0 takes the verdict from agx_fbc_pixel_verdict(target 0 only, decoded as RGBA8, 2-D size from the .exp) against <set>.rgba under <set>.mask.
So the .exp must be flagged AND its first target must be the one the reference describes.  tools/agxgen/m5e.py transcribes that logic (file:line cited there) and writes the variants into
./scratch/agxgen/m5e/.  These tests pin the transcription, the files, and (against the first hardware run's console logs) the agreement with the offline verdict."""
import csv
import glob
import os
import shutil
import struct
import subprocess
import sys
import zlib

import pytest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
from tools.agxgen import container as C, fbc, m5e as M, pixel as P      # noqa: E402

ALL = './scratch/agxgen/all'
SETS = ALL + '/sets'
M5E = './scratch/agxgen/m5e'
RUNS = 'hw/runs'
LOGS = sorted(glob.glob(RUNS + '/reg-2611211704-*/console.log'))
needs_all = pytest.mark.skipif(not os.path.exists(ALL + '/index.tsv'), reason='./scratch/agxgen/all not present')
needs_m5e = pytest.mark.skipif(not os.path.exists(M5E + '/index.tsv'), reason='./scratch/agxgen/m5e not generated')
needs_logs = pytest.mark.skipif(len(LOGS) < 20, reason='hardware regression logs not present')


def index_rows():
    with open(ALL + '/index.tsv') as f:
        return list(csv.DictReader(f, delimiter='\t'))


def m5e_rows():
    with open(M5E + '/index.tsv') as f:
        return list(csv.DictReader(f, delimiter='\t'))


# ---------------------------------------------------------------- synthetic sets
def solid_target(name, w, h, fmt, rgba, gpu):
    px = bytes(rgba) * (w * h)
    st = fbc.encode(px, w, h, fmt)
    L = fbc.Layout(w, h, 4)
    return C.Target(gpu, st, w, h, fmt, 1, [(L.data, L.meta, fbc.RAW[4])], 0, name), px


def synth_exp(depth_first=True, flags=0):
    d, _ = solid_target('depth', 64, 64, 252, (0, 0, 0x80, 0x3f), 0x10000090000)       # float 1.0
    c, px = solid_target('color0', 64, 64, 70, (0x11, 0x22, 0x33, 0xff), 0x10000080000)
    b = bytearray(C.Expected([d, c] if depth_first else [c, d]).to_bytes())
    struct.pack_into('<I', b, 0x18, flags)
    return bytes(b), px


def synth_files(px, mask=None, w=64, h=64):
    rg = b'AGXRGB01' + struct.pack('<6I', 1, w, h, 0, 0x20, zlib.crc32(px) & 0xffffffff) + px
    mk = b'AGXMSK01' + struct.pack('<3I', w, h, 0) + (mask if mask is not None else bytes(w * h))
    return rg, mk


# ---------------------------------------------------------------- the transcription of the monitor's reader
def test_exp2_open_reads_header_flag_and_targets():
    b, _ = synth_exp(flags=1)
    e = M.exp2_open(b)
    assert e['n'] == 2 and e['flags'] == 1
    assert [t['name'] for t in e['targets']] == ['depth', 'color0']
    assert e['targets'][1]['fmt'] == 70 and e['targets'][1]['len'] == len(e['targets'][1]['post'])


def test_exp2_open_refuses_what_the_monitor_refuses():
    b, _ = synth_exp()
    with pytest.raises(M.MonitorRefusal):
        M.exp2_open(b[:-4])                                   # total_len != len
    bad = bytearray(b)
    bad[0x40 + 0x80 * 2 + 5] ^= 1                              # crc over 0x40.. covers the images
    with pytest.raises(M.MonitorRefusal):
        M.exp2_open(bytes(bad))
    bad = bytearray(b)
    struct.pack_into('<I', bad, 0xc, 9)                        # n > AGX_EXP2_MAXT (8)
    with pytest.raises(M.MonitorRefusal):
        M.exp2_open(bytes(bad))
    ok = bytearray(b)
    struct.pack_into('<I', ok, 0x18, 0xffffffff)               # the header flags are outside the crc: any value opens
    assert M.exp2_open(bytes(ok))['flags'] == 0xffffffff


def test_the_header_flag_is_outside_the_crc():
    b0, _ = synth_exp(flags=0)
    b1, _ = synth_exp(flags=1)
    assert b0[0x14:0x18] == b1[0x14:0x18] and b0[0x40:] == b1[0x40:]


def test_exp3_refuses_a_flagged_header():
    """agx_exp3_open refuses u32 @0x18 != 0 (agx_rplfile.c:854): an AGXEXP03 set cannot take the pixel flag"""
    b = bytearray(0x40 + 0x80)
    b[:8] = b'AGXEXP03'
    struct.pack_into('<IIII', b, 8, 3, 1, len(b), zlib.crc32(bytes(b[0x40:])) & 0xffffffff)
    struct.pack_into('<I', b, 0x18, 1)
    with pytest.raises(M.MonitorRefusal):
        M.exp3_header_check(bytes(b))


# ---------------------------------------------------------------- the transcription of the pixel verdict (agx_fbc_pixel_verdict)
def test_pixel_verdict_uses_target_zero_only():
    b, px = synth_exp(depth_first=True, flags=1)
    rg, mk = synth_files(px)
    v = M.pixel_verdict(b, rg, mk)
    assert v['status'] == 'FAIL' and v['target'] == 'depth'          # the hardware's set 170 case: the depth words judged against the colour picture
    assert v['exact'][1] == 4096                                       # every pixel differs
    b2, px2 = synth_exp(depth_first=False, flags=1)
    v2 = M.pixel_verdict(b2, rg, mk)
    assert v2['status'] == 'PASS' and v2['target'] == 'color0'


def test_pixel_verdict_without_flag_is_the_byte_verdict():
    b, px = synth_exp(depth_first=False, flags=0)
    assert M.pixel_verdict(b, *synth_files(px))['status'] == 'BYTE'


def test_pixel_verdict_refusals():
    b, px = synth_exp(depth_first=False, flags=1)
    rg, mk = synth_files(px)
    assert 'do not match the 64x64 target' in M.pixel_verdict(b, rg + bytes(4), mk)['why']            # size exact: 0x20 + w*h*4
    assert M.pixel_verdict(b, None, mk)['status'] == 'FAIL'                                              # no reference
    assert M.pixel_verdict(b, rg, mk[:-1])['status'] == 'FAIL'                                          # mask of the wrong size is a FAIL, not "no mask"
    assert 'no .mask' in M.pixel_verdict(b, rg, None)['why']                                            # missing mask: every pixel exact
    bad = bytearray(rg)
    bad[0x30] ^= 1                                                                                      # crc of the pixels
    assert M.pixel_verdict(b, bytes(bad), mk)['status'] == 'FAIL'


def test_pixel_verdict_limits():
    """the decoder refuses a side above 512 or above 65536 pixels (agx_fbc_cmd.c:19-20, 129): the 1080p / 4K sets have no in-monitor pixel verdict"""
    assert M.FBC_MAXDIM == 512 and M.FBC_MAXPIX == 65536
    for w, h in ((513, 64), (512, 129), (1920, 1080)):
        assert not M.target_fits(w, h)
    for w, h in ((256, 256), (512, 64), (64, 512), (255, 255), (100, 70)):
        assert M.target_fits(w, h)


def test_mask_classes_as_the_monitor_compares():
    """agx_fbv_compare_mask (agx_fbc_view.c:123-156): class 0 must be equal, 1 never required, 2 within 2 codes per byte, 3 skipped"""
    w = h = 2
    got = bytes([10, 10, 10, 255]) * 4
    exp = bytes([10, 10, 10, 255]) * 2 + bytes([12, 10, 10, 255]) + bytes([13, 10, 10, 255])
    r = M.compare_mask(got, w, h, exp, bytes([0, 0, 2, 2]))
    assert r['bad'] == [0, 0, 1, 0] and r['pass'] is False         # 2 codes ok, 3 codes not
    r = M.compare_mask(got, w, h, exp, bytes([0, 0, 2, 1]))
    assert r['pass'] is True and r['bad'] == [0, 1, 0, 0]               # the 3-code pixel is edge class now: counted, not required
    r = M.compare_mask(got, w, h, exp, bytes([0, 0, 1, 1]))
    assert r['pass'] is True and r['bad'] == [0, 2, 0, 0]
    r = M.compare_mask(got, w, h, exp, bytes([0, 0, 3, 3]))
    assert r['pass'] is True and r['n'] == [2, 0, 0, 2]


# ---------------------------------------------------------------- the generated files
@needs_all
@needs_m5e
def test_every_pixel_set_has_an_m5e_entry_with_its_own_id():
    rows = {r['name']: r for r in index_rows()}
    want = M.pixel_sets(ALL)
    got = {r['name']: r for r in m5e_rows()}
    assert set(got) == set(want) and len(want) >= 50
    for n, r in got.items():
        assert int(r['id']) == int(rows[n]['id']), n
        assert r['status'] in ('stage-now', 'needs-monitor-change')


@needs_all
@needs_m5e
def test_m5e_holds_no_rpl_or_crc_and_pins_no_id():
    for f in glob.glob(M5E + '/**/*', recursive=True):
        assert not f.endswith(('.rpl', '.crc', '.patch')), f
    from tools.agxgen import setindex as S
    cur, sup, ids, table, n = S.run('./scratch/agxgen-scratch-m5e/pin', quiet=True, pin_path=S.DEFAULT_PIN)
    moved = [r['name'] for r in index_rows() if ids.get(r['name']) != int(r['id'])]
    assert moved == []                                                           # `setindex --pin` moves 0 ids


def entry_files(r):
    d = M5E + ('/needs-monitor-change' if r['status'] == 'needs-monitor-change' else '')
    return d + '/' + r['name']


@needs_all
@needs_m5e
def test_m5e_exp_is_flagged_target_first_and_the_same_targets():
    for r in m5e_rows():
        n = r['name']
        b = open(entry_files(r) + '.exp', 'rb').read()
        e = M.exp2_open(b)                                                       # crc, magic, bounds as the monitor
        assert e['flags'] == 1, n                                                # AGX_EXP2_H_PIXELS and nothing else
        assert e['targets'][0]['name'] == r['pixel_target'], n
        old = C.Expected.read(SETS + '/' + n + '.exp', strict=False)
        new = C.Expected.from_bytes(b[:0x18] + bytes(4) + b[0x1c:])
        key = lambda t: (t.gpu, t.post, t.w, t.h, t.fmt, t.samples, tuple(t.runs), t.flags, t.name, t.pre)
        assert sorted(map(key, old.targets)) == sorted(map(key, new.targets)), n   # only the order of the descriptors changed
        assert len(b) == os.path.getsize(SETS + '/' + n + '.exp'), n               # same size: no pre-pass or data lost


@needs_all
@needs_m5e
def test_m5e_reference_files_are_what_the_monitor_loads():
    for r in m5e_rows():
        n = r['name']
        b = open(entry_files(r) + '.exp', 'rb').read()
        e = M.exp2_open(b)
        t = e['targets'][0]
        rg = open(entry_files(r) + '.rgba', 'rb').read()
        mk = open(entry_files(r) + '.mask', 'rb').read()
        assert len(rg) == 0x20 + t['w'] * t['h'] * 4, n                        # agx_fbc_cmd.c:63: exact size
        assert len(mk) == 0x14 + t['w'] * t['h'], n                            # agx_msk_open: exact
        v = M.pixel_verdict(b, rg, mk)
        assert not v['refused'], (n, v)


@needs_all
@needs_m5e
def test_stage_now_sets_pass_against_their_own_image():
    """the replayed target = our own .exp image of target 0; the monitor's decode + compare must PASS (the reference is consistent with the .exp)"""
    n_ok = 0
    for r in m5e_rows():
        if r['status'] != 'stage-now':
            continue
        b = open(entry_files(r) + '.exp', 'rb').read()
        v = M.pixel_verdict(b, open(entry_files(r) + '.rgba', 'rb').read(), open(entry_files(r) + '.mask', 'rb').read())
        assert v['status'] == 'PASS', (r['name'], v)
        assert v['target'] == 'color0'
        n_ok += 1
    assert n_ok >= 45


@needs_all
@needs_m5e
def test_needs_monitor_change_sets_are_exactly_the_non_rgba8_ones():
    """the monitor decodes target 0 as RGBA8 whatever its format (agx_fbc_cmd.c:156): bpp != 4, or a 4-byte format whose compressed records differ from the 8-bit layout
    (rgb10a2, depth32f), cannot be judged today"""
    need = {r['name'] for r in m5e_rows() if r['status'] == 'needs-monitor-change'}
    assert {'gen_c_b09_rgb10a2_scissor_clear', 'gen_c_b02_blend_f16_overlap_r2', 'gen_c_a09_depthonly_zrange_cull', 'gen_c2_g09_depthonly_96x80_three_draws_r2'} == need


@needs_all
@needs_m5e
def test_bgra8_reference_is_the_raw_byte_view():
    n = 'gen_c_b08_bgra8_scissor_cull_clear'
    w, h, px = P.read_rgba(SETS + '/' + n + '.rgba')
    w2, h2, raw = P.read_rgba(M5E + '/' + n + '.rgba')
    assert (w, h) == (w2, h2) and px != raw
    assert all(raw[4 * i:4 * i + 4] == px[4 * i + 2:4 * i + 3] + px[4 * i + 1:4 * i + 2] + px[4 * i:4 * i + 1] + px[4 * i + 3:4 * i + 4] for i in range(w * h))
    for r in m5e_rows():                                                       # every other colour set: the reference is the existing .rgba byte for byte
        if r['status'] == 'stage-now' and r['name'] != n:
            assert open(M5E + '/' + r['name'] + '.rgba', 'rb').read() == open(SETS + '/' + r['name'] + '.rgba', 'rb').read(), r['name']


@needs_all
@needs_m5e
def test_depth_reference_is_the_raw_words_under_the_depth_mask():
    for n in ('gen_c_a09_depthonly_zrange_cull', 'gen_c2_g09_depthonly_96x80_three_draws_r2'):
        w, h, px = P.read_rgba(M5E + '/needs-monitor-change/' + n + '.rgba')
        assert px == open(SETS + '/' + n + '.depth.bin', 'rb').read()
        assert open(M5E + '/needs-monitor-change/' + n + '.mask', 'rb').read() == open(SETS + '/' + n + '.depth.mask', 'rb').read()


@needs_all
@needs_m5e
def test_handover_lists_every_file():
    t = open(M5E + '/handover.md').read()
    for r in m5e_rows():
        assert r['name'] in t and str(r['id']) in t


# ---------------------------------------------------------------- the first run's hardware pictures: the in-monitor compare must agree with the offline verdict
@needs_all
@needs_m5e
@needs_logs
def test_in_monitor_compare_agrees_with_the_offline_verdict_on_the_first_run():
    stage = {r['name']: r for r in m5e_rows() if r['status'] == 'stage-now'}
    offline = P.judge_log(SETS, LOGS, names=set(stage))
    sim = M.simulate_on_logs(M5E, SETS, LOGS, names=set(stage))
    assert len(offline) >= 39 and set(sim) == set(offline)          # 39 of the 49 stage-now sets ran in the first run (the others are `_r2` / later sets)
    disagree = {n: (offline[n]['status'], sim[n]['status']) for n in offline if offline[n]['status'] != sim[n]['status']}
    assert not disagree, disagree
    assert sum(1 for s in sim.values() if s['status'] == 'PASS') >= 36 and {n for n, s in sim.items() if s['status'] == 'FAIL'} == set()


# ---------------------------------------------------------------- the real monitor code against the transcription
GCC = shutil.which('gcc') or shutil.which('clang')
HW = '<repo>'
needs_c = pytest.mark.skipif(not (GCC and os.path.exists(HW + '/openboot/src/agx_rplfile.c')), reason='no C compiler / monitor source')


@needs_all
@needs_m5e
@needs_c
def test_monitor_c_code_gives_the_same_verdicts(tmp_path):
    """tools/agxgen/tests/m5e_harness.c: the monitor's own pure functions (agx_exp2_open, agx_fbc_layout / decode / to_rgba8, agx_rgba_open, agx_msk_open, agx_fbv_compare_mask) called in the
    order of agx_fbc_pixel_verdict, one pool for all names (as the monitor keeps s->fbc.buf)"""
    exe = str(tmp_path / 'h')
    S, D = HW + '/openboot/src', HW + '/win/gpu/agxkmd/core'
    r = subprocess.run([GCC, '-O1', '-I' + S, '-I' + D, '-o', exe, os.path.join(os.path.dirname(__file__), 'm5e_harness.c'), D + '/agx_fbc.c', D + '/agx_fbc_view.c', S + '/agx_rplfile.c'],
                       capture_output=True, text=True)
    assert r.returncode == 0, r.stderr[-800:]
    d = tmp_path / 'stick'
    d.mkdir()
    names = []
    for row in m5e_rows():
        if row['status'] != 'stage-now':
            continue
        for ext in ('.exp', '.rgba', '.mask'):
            os.symlink(entry_files(row) + ext, str(d / (row['name'] + ext)))
        names.append(row['name'])
    out = subprocess.run([exe, str(d)] + names, capture_output=True, text=True, timeout=120).stdout.splitlines()
    verd = [ln for ln in out if ' pixels ' in ln]
    assert len(verd) == len(names) and all(ln.endswith('PASS; subtiles unknown 0') for ln in verd), [ln for ln in verd if 'PASS' not in ln][:3]
    for row in m5e_rows():
        if row['status'] == 'stage-now':
            b = open(entry_files(row) + '.exp', 'rb').read()
            v = M.pixel_verdict(b, open(entry_files(row) + '.rgba', 'rb').read(), open(entry_files(row) + '.mask', 'rb').read())
            line = next(ln for ln in verd if ln.startswith(row['name'] + ':'))
            assert 'exact %d (%d differ)' % (v['exact'][0], v['exact'][1]) in line, row['name']


def build_harness(tmp_path):
    exe = str(tmp_path / 'h')
    S, D = HW + '/openboot/src', HW + '/win/gpu/agxkmd/core'
    r = subprocess.run([GCC, '-O1', '-I' + S, '-I' + D, '-o', exe, os.path.join(os.path.dirname(__file__), 'm5e_harness.c'), D + '/agx_fbc.c', D + '/agx_fbc_view.c', S + '/agx_rplfile.c'],
                       capture_output=True, text=True)
    assert r.returncode == 0, r.stderr[-800:]
    return exe


@needs_all
@needs_c
def test_hardware_staged_state_reproduces_the_set_170_result(tmp_path):
    """what the hardware run staged (exp_flags.py on the batch .exp: flag set, depth first) judged against the colour .rgba: the monitor logged for set 170
    `pixels 64x64: exact 3544 (3544 differ), edge 552 (552 differ, not required) ... FAIL`.  The monitor code on the host gives the same class counts and FAIL: every pixel of the depth words
    differs from the colour picture, i.e. the verdict is of the wrong target, not a measurement"""
    exe = build_harness(tmp_path)
    n = 'gen_c_a03_depth_ge_ne_clear0'
    b = bytearray(open(SETS + '/' + n + '.exp', 'rb').read())
    struct.pack_into('<I', b, 0x18, 1)
    (tmp_path / (n + '.exp')).write_bytes(bytes(b))
    for ext in ('.rgba', '.mask'):
        shutil.copy(SETS + '/' + n + ext, str(tmp_path / (n + ext)))
    out = subprocess.run([exe, str(tmp_path), n], capture_output=True, text=True, timeout=60).stdout
    assert 't0 depth 64x64 fmt 252' in out
    assert 'exact 3544 (3544 differ), edge 552 (552 differ)' in out and 'FAIL' in out


@needs_all
@needs_m5e
def test_no_size_or_name_limit_of_the_monitor_is_exceeded():
    """task m5e item 4: every buffer the pixel path touches, against its limit (agx_fbc_cmd.c:12-21, agx_rplfile.h AGX_EXP_MAX, agx_fwboot.c rnd_read_exp path[64], agx_fbc_cmd.c path[96])"""
    names = []
    for r in m5e_rows():
        d = entry_files(r)
        names.append(r['name'])
        assert os.path.getsize(d + '.exp') <= 0x50000                                       # AGX_EXP_MAX (a bigger file must be AGXEXP03, which cannot be flagged)
        assert 0x20 <= os.path.getsize(d + '.rgba') <= M.EXP_MAX                            # EXP_MAX
        assert 0x14 <= os.path.getsize(d + '.mask') <= M.MASK_MAX                           # MASK_MAX
        assert len('/agxreplay/' + r['name'] + '.exp') < 64                                 # rnd_read_exp: char path[64]
        assert len('/agxreplay/' + r['name'] + '.rgba') < 96                                # agx_fbc_cmd.c: char path[96]
        t = M.exp2_open(open(d + '.exp', 'rb').read())['targets'][0]
        assert M.target_fits(t['w'], t['h']) and t['w'] * t['h'] * 4 <= M.OUT_MAX
    assert len(names) == len(set(names))                                                    # no two sets share a staged name
    # the pool of agx_fbc_cmd.c: OFF_EXP 0, OFF_OUT 0x40040, OFF_RGBA 0x80040, OFF_MASK 0xC0040, size OFF_MASK + 0x10040: every region holds its maximum
    assert M.EXP_MAX <= 0x40040 - 0 and M.OUT_MAX == 0x80040 - 0x40040 and M.OUT_MAX == 0xC0040 - 0x80040 and 0xC0040 + M.MASK_MAX <= 0xC0040 + 0x10040


# ---------------------------------------------------------------- depth targets: the segment hex dump route (`agxfw render 0xff0e`, AGX_DIAG=1 image) and the offline judge
def fake_seg_lines(seg, i=11, skip_zero=True):
    """the lines rnd_seg_hex (agx_fwboot.c:2721-2730) prints for a segment, 4 KiB per call, all-zero lines skipped"""
    out = []
    for o in range(0, len(seg), 32):
        ws = [int.from_bytes(seg[o + 4 * k:o + 4 * k + 4], 'little') for k in range(8)]
        if any(ws) or not skip_zero:
            out.append('agxfw render seg %d +%05x: %s' % (i, o, ' '.join('%08x' % x for x in ws)))
    return out


def test_seg_dump_commands_cover_the_planes():
    cmds = M.seg_dump_commands(0x10000090000, 16384 + 128)              # arg = len 0x1000 << 32 | va - 0x10000000000 (+ chunk offset)
    assert len(cmds) == 5 and cmds[0] == 'agxfw render 0xff0e 0x100000090000' and cmds[1] == 'agxfw render 0xff0e 0x100000091000'
    assert M.seg_dump_commands(0x10000080000, 0x1000) == ['agxfw render 0xff0e 0x100000080000']


@needs_all
@needs_m5e
def test_depth_only_sets_judged_from_the_segment_dump():
    for n in ('gen_c_a09_depthonly_zrange_cull', 'gen_c2_g09_depthonly_96x80_three_draws_r2'):
        e = C.Expected.read(SETS + '/' + n + '.exp', strict=False)
        t = e.targets[0]
        raw = open(SETS + '/' + n + '.depth.bin', 'rb').read()
        mk = P.read_mask(SETS + '/' + n + '.depth.mask', t.w, t.h)
        lines = fake_seg_lines(t.post)
        r = M.judge_seg_dump(lines, t.w, t.h, t.fmt, raw, mk)
        assert r['status'] == 'PASS' and r['exact_diff'] == 0, (n, r)
        bad = bytearray(t.post)
        bad[0] ^= 0xff                                                                    # first data byte: a changed depth word of the first pixel (exact class)
        lines = fake_seg_lines(bytes(bad))
        r = M.judge_seg_dump(lines, t.w, t.h, t.fmt, raw, mk)
        assert r['status'] == 'FAIL', (n, r)
