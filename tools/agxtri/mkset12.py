#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Gate 12 replay sets for `agxfw render 11 <id>` (host side, static): one full container + one multi-target expectation per scene.

  mkset12.py --out <dir> [--png-dir <dir>] [name ...]        (default: every entry of SETS)

For each entry of SETS (name, capture scene) it
  1. builds the replay container with tools/agxcap/gen_replay.py (build + pack + rebase self-check; --heap: the scene's own USC and pipeline heaps),
     one file <name>.rpl below the 1 MiB stick-load limit (AGX_RPLF_MAX), and its <name>.crc sidecar (8 hex digits, zlib CRC-32);
  2. writes <name>.exp (AGXEXP02, agx_rplfile.h): every render target of the pass that has a CPU mapping, with
       - its captured GPU VA (the monitor finds the target's segment by it), its length (the whole allocation = the container segment),
       - the macOS pre-pass contents as at most 4 byte runs over zero (the driver's tag-plane prefill: 0x7f / 0xff / 0x1f; checked byte for byte),
       - the macOS post-pass contents (the d001 dump), which `agxfw render 12` compares byte for byte;
  3. checks: the scene has a before-trap4 d000 and an after-complete d001; every target is its own allocation and a kind-2 segment of the same size;
     the container parses back (header, segments, sites) and the expectation parses back; each expected target that agxfb.py can decode equals the
     capture's CPU-read reference image pixel for pixel, and the decoded PNG in ./scratch/agxcap-m5-2026-11-20/decoded (when one exists);
  4. prints one summary row per set and writes <out>/INDEX.txt.
Ids: the monitor's set table (openboot/src/agx_rplfile.c, sets[]) lists the same names in the same order, after tri, tri2, trifs (ids 6..8): SETS[0] = id 9.
"""
import argparse, os, re, struct, sys, zlib, collections
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'agxcap'))
import gen_replay as G          # noqa: E402
import extract_render as X      # noqa: E402
import agxfb                    # noqa: E402

S1 = './scratch/agxcap-m5-2026-11-19/scenes/'
S2 = './scratch/agxcap-m5-2026-11-20/scenes2/'
DECODED = './scratch/agxcap-m5-2026-11-20/decoded'
# (set name, scene dir, property); order = monitor ids 9.. (agx_rplfile.c sets[] must match: test_fwboot checks the names)
SETS = [
    ('g12_rtri', S1 + 'r_tri', 'control: corpus-1 triangle (vertex buffer), base of every r_* scene'),
    ('g12_cullb', S2 + 'r2_t_cull_back_ccwfront', 'cull back, front face CCW'),
    ('g12_cullf', S2 + 'r2_t_cull_front_ccwfront', 'cull front, front face CCW'),
    ('g12_vp', S2 + 'r2_t_vp', 'viewport (8,8,48,40)'),
    ('g12_scis48', S2 + 'r2_t_scis48', 'scissor 48x48 on a 256x256 target (also: size)'),
    ('g12_depth', S1 + 'r_dep_d32', 'depth test Less + write, depth32f'),
    ('g12_depgt', S1 + 'r_depth_greater', 'depth func Greater'),
    ('g12_depnw', S1 + 'r_depth_nowrite', 'depth write disabled'),
    ('g12_vpdep', S2 + 'r2_t_vp_depth', 'viewport depth range 0.25..0.75, depth32f'),
    ('g12_deponly', S2 + 'r2_t_depthonly', 'depth only, no colour attachment, no fragment function'),
    ('g12_bias', S2 + 'r2_t_bias_slope_clamp', 'depth bias constant + slope + clamp'),
    ('g12_d32s8', S1 + 'r_dep_d32s8', 'depth32f_stencil8 attachment'),
    ('g12_stencil', S1 + 'r_st_repl_ne', 'stencil Replace, compare NotEqual'),
    ('g12_blalpha', S1 + 'r_bl_alpha', 'blend: source alpha'),
    ('g12_bladd', S1 + 'r_bl_add', 'blend: additive'),
    ('g12_texnear', S1 + 'r_tex_nearest', 'textured fragment shader, nearest'),
    ('g12_texlin', S1 + 'r_tex_linear', 'textured fragment shader, linear'),
    ('g12_flat', S2 + 'r2_f_interp_flat', 'varying: flat interpolation'),
    ('g12_noper', S2 + 'r2_f_interp_noperspective', 'varying: no-perspective interpolation'),
    ('g12_ms4', S1 + 'r_ms4', 'MSAA 4x with resolve'),
    ('g12_mrt4', S1 + 'r_mrt4', 'four colour targets (MRT)'),
    ('g12_rgba16f', S1 + 'r_fmt_rgba16f', 'target format rgba16f (8 B/px)'),
    ('g12_r32f', S1 + 'r_fmt_r32f', 'target format r32f'),
    ('g12_tri50', S1 + 'r_tri50', 'target size 50x37 (not a tile multiple)'),
    ('g12_inst', S1 + 'r_inst', 'instanced draw'),
    ('g12_idx16', S1 + 'r_idx16', 'indexed draw, u16 indices'),
    ('g12_2draw', S2 + 'r2_t_2pso_same', 'two draws (same pipeline bound twice)'),
    ('g12_vbo16', S2 + 'r2_t_vbo16', 'vertex buffer at a byte offset'),
]
MAXT, MAXRUN, DESC = 8, 4, 0x80
RPLF_MAX = 0x100000
EXP_MAX = 0x50000


def dumps(d):
    lab = {}
    for l in open(os.path.join(d, 'calls.log')):
        m = re.match(r'DUMP (d\d+) (\S+)', l)
        if m: lab[m.group(1)] = m.group(2)
    return lab


def runs_of(b):
    """nonzero byte runs (off, len, value) of b"""
    out, i = [], 0
    while i < len(b):
        if not b[i]:
            i += 1; continue
        j = i
        while j < len(b) and b[j] == b[i]: j += 1
        out.append((i, j - i, b[i])); i = j
    return out


def pre_image(n, runs):
    b = bytearray(n)
    for o, l, v in runs: b[o:o + l] = bytes([v]) * l
    return bytes(b)


def pack_exp(targets):
    """AGXEXP02 (agx_rplfile.h): header 0x40, MAXT-bounded descriptors of DESC bytes, then the post images (16-aligned)"""
    n = len(targets)
    pos = 0x40 + DESC * n
    descs, blob = b'', b''
    for t in targets:
        pos16 = (pos + len(blob) + 15) & ~15
        blob += b'\0' * (pos16 - pos - len(blob))
        d = bytearray(DESC)
        struct.pack_into('<QIIIIIIII', d, 0, t['gpu'], len(t['post']), pos16, t['w'], t['h'], t['fmt'], t['samples'], len(t['runs']), 0)
        for k, (o, l, v) in enumerate(t['runs']): struct.pack_into('<III', d, 0x28 + 12 * k, o, l, v)
        d[0x58:0x58 + 16] = t['name'].encode()[:15].ljust(16, b'\0')
        descs += bytes(d)
        blob += t['post']
    body = descs + blob
    total = 0x40 + len(body)
    h = bytearray(0x40)
    h[0:8] = b'AGXEXP02'
    struct.pack_into('<IIII', h, 8, 2, n, total, zlib.crc32(body) & 0xffffffff)
    return bytes(h) + body


def parse_exp(b):
    assert b[:8] == b'AGXEXP02'
    ver, n, total, crc = struct.unpack_from('<IIII', b, 8)
    assert ver == 2 and total == len(b) and zlib.crc32(b[0x40:]) & 0xffffffff == crc and 1 <= n <= MAXT
    out = []
    for i in range(n):
        d = b[0x40 + DESC * i:0x40 + DESC * (i + 1)]
        gpu, ln, off, w, h, fmt, smp, nrun, _ = struct.unpack_from('<QIIIIIIII', d, 0)
        runs = [struct.unpack_from('<III', d, 0x28 + 12 * k) for k in range(nrun)]
        out.append(dict(gpu=gpu, post=b[off:off + ln], w=w, h=h, fmt=fmt, samples=smp, runs=runs, name=d[0x58:0x68].rstrip(b'\0').decode()))
    return out


def png_read(path):
    """RGBA8 pixels of a PNG written by agxfb.write_png (8-bit RGBA, no interlace; filters 0..4 handled)"""
    b = open(path, 'rb').read()
    assert b[:8] == b'\x89PNG\r\n\x1a\n'
    o, idat = 8, b''
    w = h = 0
    while o < len(b):
        ln, = struct.unpack_from('>I', b, o); typ = b[o + 4:o + 8]; data = b[o + 8:o + 8 + ln]; o += 12 + ln
        if typ == b'IHDR':
            w, h, bd, ct = struct.unpack_from('>IIBB', data, 0); assert bd == 8 and ct == 6
        elif typ == b'IDAT': idat += data
    raw, stride, out, prev = zlib.decompress(idat), w * 4, bytearray(), bytearray(w * 4)
    for y in range(h):
        f = raw[y * (stride + 1)]; line = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            a = line[i - 4] if i >= 4 else 0; c = prev[i - 4] if i >= 4 else 0; up = prev[i]
            if f == 1: line[i] = (line[i] + a) & 255
            elif f == 2: line[i] = (line[i] + up) & 255
            elif f == 3: line[i] = (line[i] + (a + up) // 2) & 255
            elif f == 4:
                p = a + up - c; pa, pb, pc = abs(p - a), abs(p - up), abs(p - c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else up if pb <= pc else c)) & 255
        out += line; prev = line
    return w, h, bytes(out)


def draws(cap, rec):
    """VDM draw blocks in the control stream at user[0]: index-list 0x69c4 / indexed 0x69f2 0x69f4 (render-state-report.md section 6)"""
    u0 = struct.unpack_from('<Q', rec, 0)[0]
    b = cap.gread(u0, 0x1000) or b''
    n = collections.Counter()
    for o in range(0, len(b) - 3, 4):
        w = struct.unpack_from('<I', b, o)[0]
        if w >> 16 in (0x69c4, 0x69f2, 0x69f4): n['%04x' % (w >> 16)] += 1
    return dict(n)


def build_set(name, scene, out, png_dir=None):
    lab = dumps(scene)
    if not lab.get('d000', '').startswith('before') or not lab.get('d001', '').startswith('after'):
        raise SystemExit('%s: needs a before-trap4 d000 and an after-complete d001 dump (has %s)' % (scene, lab))
    cap, r, rec, segs, rels, _ = G.build(scene, True)
    blob = G.pack(rec, segs, rels)
    nok, nrel, bad = G.verify(segs, rec, rels)
    if nok != nrel or bad: raise SystemExit('%s: rebase self-check %d/%d, %d refused' % (scene, nok, nrel, bad))
    if len(blob) > RPLF_MAX: raise SystemExit('%s: container %d bytes > %d' % (scene, len(blob), RPLF_MAX))
    post = X.Cap(scene, ('d001',))
    tex = {t[5]: t for t in agxfb.scene_textures(scene)}
    lines = re.findall(r'TEXTURE (\S+) (\d+)x(\d+) fmt=(\d+) samples=(\d+)', open(os.path.join(scene, 'stdout.txt')).read())
    t = r['tail']; n = struct.unpack_from('<I', t, 4)[0]
    targets, checks = [], []
    for i in range(n):
        lo, hi = struct.unpack_from('<II', t, 16 + 24 * i)
        va = hi << 32 | lo
        a = cap.g2a(va)
        if not a: continue                                  # private (MSAA surface): mapped as zero fill, not compared
        seg = [s for s in segs if s['gpu'] == va]
        assert len(seg) == 1 and seg[0]['kind'] == G.K_RT and seg[0]['size'] == a[2], (scene, hex(va))
        b0, b1 = cap.cread(a[1], a[2]) or b'', post.gread(va, a[2]) or b''
        assert len(b0) == len(b1) == a[2], (scene, hex(va), len(b0), len(b1))
        runs = runs_of(b0)
        assert len(runs) <= MAXRUN and all(o % 4 == 0 and l % 4 == 0 for o, l, _ in runs) and pre_image(len(b0), runs) == b0, (scene, hex(va), runs[:6])
        if va in tex:
            nm, w, h, fmt, smp = tex[va][:5]
        else:                                               # a format agxfb does not list (depth32f_stencil8, 260): the TEXTURE line of the same size
            cand = [l for l in lines if l[0] in ('depth', 'stencil') and int(l[4]) == 1]
            nm, w, h, fmt, smp = (cand[0][0], int(cand[0][1]), int(cand[0][2]), int(cand[0][3]), 1) if cand else ('rt%d' % i, 0, 0, 0, 1)
        tg = dict(gpu=va, post=b1, w=w, h=h, fmt=fmt, samples=smp, runs=runs, name=nm, pre=b0)
        targets.append(tg)
        # picture check: the expected bytes decode to the CPU-read reference image (and the decoded PNG of the capture)
        ck = '%s: no decoder' % nm
        if va in tex and fmt in agxfb.FORMATS and smp == 1:
            lv, comp = tex[va][7], tex[va][8]
            img, L = agxfb.decode(b1, w, h, fmt, smp, levels=lv, compressed=comp)
            ref = agxfb.reference(scene, nm, fmt)
            bpp = agxfb.FORMATS[fmt][1]
            bad_ref = None if ref is None or len(ref) < w * h * bpp else sum(1 for k in range(w * h) if img[k * bpp:(k + 1) * bpp] != ref[k * bpp:(k + 1) * bpp])
            pngp = os.path.join(DECODED, '%s-%s.png' % (os.path.basename(scene.rstrip('/')), nm))
            rgba = agxfb.to_rgba8(img, w, h, fmt)
            bad_png = None
            if os.path.exists(pngp):
                pw, ph, px = png_read(pngp)
                bad_png = sum(1 for k in range(pw * ph) if px[4 * k:4 * k + 4] != rgba[4 * k:4 * k + 4]) if (pw, ph) == (w, h) else -1
            if png_dir: agxfb.write_png(os.path.join(png_dir, '%s-%s.png' % (name, nm)), rgba, w, h)
            ck = '%s %dx%d %s: ref %s, png %s' % (nm, w, h, agxfb.FORMATS[fmt][0], 'none' if bad_ref is None else '%d px differ' % bad_ref,
                                                 'none' if bad_png is None else '%d px differ' % bad_png)
            assert not bad_ref and not bad_png, (scene, ck)
        checks.append(ck)
    assert 1 <= len(targets) <= MAXT, (scene, len(targets))
    exp = pack_exp(targets)
    assert len(exp) <= EXP_MAX, (scene, len(exp))
    back = parse_exp(exp)
    assert [(x['gpu'], x['post'], x['runs']) for x in back] == [(x['gpu'], x['post'], [tuple(r) for r in x['runs']]) for x in targets]
    open(os.path.join(out, name + '.rpl'), 'wb').write(blob)
    open(os.path.join(out, name + '.crc'), 'w').write('%08x\n' % (zlib.crc32(blob) & 0xffffffff))  # 8 hex digits + newline, as agxreplay-stage.sh (the loader takes 8..16 bytes)
    open(os.path.join(out, name + '.exp'), 'wb').write(exp)
    open(os.path.join(out, name + '.txt'), 'w').write(G.listing(scene, cap, r, rec, segs, rels))
    # parse back the container (header, segment and site tables) as the loader does
    assert blob[:8] == b'AGXRPL01'
    ver, flags, nseg, nrel2, rec_off, rec_len, seg_off, rel_off, total, _ = struct.unpack_from('<10I', blob, 8)
    assert (ver, nseg, nrel2, rec_len, total) == (1, len(segs), len(rels), len(rec), len(blob))
    kinds = collections.Counter(G.KNAMES[k] for _, _, k, _ in rels)
    return dict(name=name, scene=os.path.basename(scene.rstrip('/')), rpl=len(blob), crc='%08x' % (zlib.crc32(blob) & 0xffffffff), exp=len(exp),
                expcrc='%08x' % (zlib.crc32(exp) & 0xffffffff), nseg=len(segs), nrel=len(rels), kinds=dict(kinds), targets=targets, checks=checks,
                draws=draws(cap, rec), priv=[s for s in segs if s['why'].startswith('rt private')])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', required=True); ap.add_argument('--png-dir'); ap.add_argument('name', nargs='*')
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    if a.png_dir: os.makedirs(a.png_dir, exist_ok=True)
    # the monitor's set table must list the same names in the same order (ids 9..)
    tab = re.findall(r'S1\("(g12_\w+)"\)', open(os.path.join(HERE, '..', '..', 'openboot', 'src', 'agx_rplfile.c')).read())
    if tab != [n for n, _, _ in SETS]: raise SystemExit('openboot/src/agx_rplfile.c sets[] (g12_*) differ from SETS: %s' % tab)
    rows = []
    for i, (name, scene, prop) in enumerate(SETS):
        if a.name and name not in a.name: continue
        s = build_set(name, scene, a.out, a.png_dir)
        tl = '; '.join('%s %s 0x%x B pre %s' % (t['name'], hex(t['gpu']), len(t['post']), ','.join('%x+%x=%02x' % r for r in t['runs'])) for t in s['targets'])
        row = ('id %d %s (%s, %s): rpl %d B crc %s, %d segments, %d sites %s; exp %d B crc %s, %d target(s): %s; draws %s%s; check: %s' %
               (9 + i, name, s['scene'], prop, s['rpl'], s['crc'], s['nseg'], s['nrel'], s['kinds'], s['exp'], s['expcrc'], len(s['targets']), tl, s['draws'],
                '; private zero-fill %s' % ','.join('%x+%x' % (p['gpu'], p['size']) for p in s['priv']) if s['priv'] else '', ' | '.join(s['checks'])))
        print(row)
        rows.append(row)
    if not a.name:
        open(os.path.join(a.out, 'INDEX.txt'), 'w').write('gate 12 replay sets (tools/agxtri/mkset12.py)\n' + '\n'.join(rows) + '\n')


if __name__ == '__main__':
    main()
