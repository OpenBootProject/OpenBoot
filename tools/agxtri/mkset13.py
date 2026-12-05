#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Batch-2 render replay sets (gates 16-20, MSAA 2x/8x) for `agxfw render 11 <id>` (host side, static), and the scene survey behind them.

  mkset13.py --out <dir> [--png-dir <dir>] [name ...]      build every entry of SETS (default) or the named ones
  mkset13.py --survey [--out <file>]                       try every captured render scene without writing; one row per scene (buildable or why not)

Same container (AGXRPL01, gen_replay.py) and expectation (AGXEXP02) as mkset12.py, plus two cases mkset12 refuses:
  * sub-range target: a render target that lies inside a bigger allocation (r_dep_d16 / r_dep_s8 / r_fmt_r8 / rg8 / r16f: +0x5000 in the 0x20000 vertex
    pool 0x10000018000, not 16 KiB aligned). gen_replay keeps the allocation as a data segment and records the target as a sub-range (captured VA, data +
    tag-plane length from the sel9 in-words). The monitor finds a target by captured VA + offset inside any segment (rnd_stage_off), so pre-pass image and
    verdict work unchanged. Checked here: the target's pre-pass bytes in the segment body equal its pre-pass image (the prefill at `render 9` leaves the
    vertex bytes of the segment as they are), and the pass changed nothing in the allocation outside the target (before vs after dump).
  * after-only scene (d000 = after-complete, no before-trap4 dump): built only when every attachment of the pass has load action Clear (scene source:
    obcap_render.h line 322/333/334 for corpus 1, the SCENE line `load=` and the RS2 table for corpus 2), so the pre-pass target content cannot reach the
    result. The pre-pass image is then a stand-in: the driver's pre-fill of a fresh texture of the same format, size and length, taken from a two-dump scene
    (`donor`), else the rule zero + raw tag over the tag plane (hardware fact); the set's .txt says so. Every other segment comes from the after dump. Evidence
    that this equals the pre-pass state (two-dump survey, batch2-prep-report.md section 2): over the 116 two-dump render scenes the pass changes no container
    segment outside the targets except (1) zero bytes of the shader heap and the ESL pool tail that the pass does not reference (code the driver adds after
    the submit) and (2) the tiler pool 0x68000 page 1 in the big-geometry scenes; after-only scenes of that kind (r2_geo_*) are refused.
Ids: the monitor's set table (openboot/src/agx_rplfile.c sets[]) lists the b2_* names in the order of SETS, after the g12_* sets (ids 37..).
"""
import argparse, os, re, struct, sys, zlib, collections, glob
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, '..', 'agxcap'))
import gen_replay as G          # noqa: E402
import extract_render as X      # noqa: E402
import agxfb                    # noqa: E402
import mkset12 as M             # noqa: E402

S1, S2, DECODED = M.S1, M.S2, M.DECODED
FIRST_ID = 37
MAXSEG = 40                     # AGX_RPL_MAXSEG (win/gpu/agxkmd/core/agx_render.h)
# (set name, scene dir, property, gate); order = monitor ids 37.. (agx_rplfile.c sets[] b2_* must match)
SETS = [
    # gate 16: render-target formats and sizes
    ('b2_bgra8', S1 + 'r_fmt_bgra8', 'target format bgra8', 16),
    ('b2_srgb8', S1 + 'r_fmt_srgb8', 'target format rgba8 sRGB', 16),
    ('b2_rgb10a2', S1 + 'r_fmt_rgb10a2', 'target format rgb10a2', 16),
    ('b2_rgba16u', S1 + 'r_fmt_rgba16u', 'target format rgba16uint (integer)', 16),
    ('b2_rgba32f', S1 + 'r_fmt_rgba32f', 'target format rgba32f (16 B/px)', 16),
    ('b2_mrt4f16', S1 + 'r_mrt4_f16', 'four rgba16f colour targets', 16),
    ('b2_rg8', S1 + 'r_fmt_rg8', 'target format rg8 (sub-range target in the vertex pool)', 16),
    ('b2_r8', S1 + 'r_fmt_r8', 'target format r8 (sub-range target; after-only scene, Clear load)', 16),
    ('b2_r16f', S1 + 'r_fmt_r16f', 'target format r16f (sub-range target; after-only scene, Clear load)', 16),
    ('b2_d16', S1 + 'r_dep_d16', 'depth16unorm attachment (sub-range target)', 16),
    ('b2_s8', S1 + 'r_dep_s8', 'stencil8-only attachment (sub-range target; stencil store DontCare)', 16),
    ('b2_cs33', S2 + 'r2_clrsz_33x33', 'clear 33x33 (non-power-of-two, partial tiles)', 16),
    ('b2_cs31', S2 + 'r2_clrsz_31x31', 'clear 31x31 (sub-range target in the pool)', 16),
    ('b2_cs255', S2 + 'r2_clrsz_255x255', 'clear 255x255 (non-power-of-two, 4x4 tile groups; after-only scene, Clear load)', 16),
    # gate 17: compressed textures sampled in the fragment shader
    ('b2_bc3', S1 + 'r_tex_bc3', 'BC3 texture sampled in the fragment shader', 17),
    ('b2_astc', S1 + 'r_tex_astc', 'ASTC texture sampled in the fragment shader', 17),
    ('b2_bc1', S1 + 'r_tex_bc1', 'BC1 texture sampled in the fragment shader (after-only scene, Clear load)', 17),
    # gate 18: vertex pipeline
    ('b2_points', S1 + 'r_points', 'point list', 18),
    ('b2_lines', S1 + 'r_lines', 'line list', 18),
    ('b2_lstrip', S1 + 'r_lstrip', 'line strip', 18),
    ('b2_tstrip', S1 + 'r_tstrip', 'triangle strip', 18),
    ('b2_idx32', S1 + 'r_idx32', 'indexed draw, u32 indices', 18),
    ('b2_vbo256', S2 + 'r2_t_vbo256', 'vertex buffer at offset 256', 18),
    ('b2_indirect', S1 + 'r_indirect', 'indirect draw, arguments read by the VDM (after-only scene, Clear load)', 18),
    # gate 19: tessellation, mesh
    ('b2_tess', S1 + 'r_tess', 'tessellation factor 4 (VDM tessellator)', 19),
    ('b2_mesh', S1 + 'r_mesh', 'mesh shader draw, 1 threadgroup', 19),
    # gate 20: rasterisation
    ('b2_cullbcw', S2 + 'r2_t_cull_back_cwfront', 'cull back, front face CW', 20),
    ('b2_deq', S1 + 'r_depth_equal', 'depth func Equal', 20),
    ('b2_dout', S1 + 'r_depth_out', 'fragment depth output', 20),
    ('b2_discard', S1 + 'r_discard', 'discard in the fragment shader', 20),
    ('b2_blrevsub', S1 + 'r_bl_revsub', 'blend reverse subtract', 20),
    ('b2_bldual', S1 + 'r_bl_dual', 'dual-source blend', 20),
    ('b2_blmask', S1 + 'r_bl_mask', 'colour write mask', 20),
    ('b2_stinv', S1 + 'r_st_invert', 'stencil Invert (after-only scene, Clear load)', 20),
    ('b2_stinc', S1 + 'r_st_inc_eq', 'stencil IncrClamp, compare Equal (after-only scene, Clear load)', 20),
    ('b2_st2side', S1 + 'r_st_twosided', 'two-sided stencil (after-only scene, Clear load)', 20),
    ('b2_wire', S1 + 'r_wire', 'fill mode lines (after-only scene, Clear load)', 20),
    ('b2_front', S2 + 'r2_f_front', 'front_facing in the fragment shader (after-only scene, Clear load)', 20),
    # MSAA 2x / 8x (one-line additions of the gate-12 prep report)
    ('b2_ms2', S1 + 'r_ms2', 'MSAA 2x with resolve', 12),
    ('b2_ms8', S1 + 'r_ms8', 'MSAA 8x with resolve', 12),
]
# corpus 2 stencil load actions that the SCENE line does not print (obcap_render2.h lines 115, 117: sload)
R2_SLOAD = {'r2_clrs_C_S': 2, 'r2_clrs_D_S': 0, 'r2_clrs_L_S': 1, 'r2_clrds_CL': 1}


class Refuse(Exception):
    pass


def load_actions(scene):
    """{attachment: load action} (0 DontCare, 1 Load, 2 Clear) of the pass. Corpus 1 (r_*): every attachment Clear (obcap_render.h 322 colour, 333 depth,
    334 stencil). Corpus 2: the SCENE line `load=<colour>/<depth>` (obcap_render2.h 325), stencil from R2_SLOAD (default Clear, R2add)."""
    n = os.path.basename(scene.rstrip('/'))
    st = open(os.path.join(scene, 'stdout.txt')).read()
    if n.startswith('r2_'):
        m = re.search(r'SCENE \S+ prog=\d+ .* load=(\d+)/(\d+) store=(\d+)/(\d+)', st)
        if not m: return None
        return dict(colour=int(m.group(1)), depth=int(m.group(2)), stencil=R2_SLOAD.get(n, 2))
    if not re.search(r'SCENE \S+ target', st): return None      # tess / mesh / RT scenes: own code paths, no claim here
    return dict(colour=2, depth=2, stencil=2)


def store_actions(scene):
    """{attachment: store action} (0 DontCare, 1 Store) for the attachments the pass has. Corpus 1: colour Store (MSAA: resolve), depth Store (MSAA:
    DontCare), stencil DontCare (obcap_render.h 326/327, 333, 334). Corpus 2: SCENE `store=<colour>/<depth>` for the attachments named by fmt / depthfmt;
    stencil Store (R2add default; the r2_clrs_* scenes of the capture all use the S = Store variant)."""
    n = os.path.basename(scene.rstrip('/'))
    st = open(os.path.join(scene, 'stdout.txt')).read()
    if n.startswith('r2_'):
        m = re.search(r'SCENE \S+ prog=\d+ target \d+x\d+ fmt=(\d+) depthfmt=(\d+) samples=(\d+) load=\d+/\d+ store=(\d+)/(\d+)', st)
        if not m: return None
        out = {}
        if int(m.group(1)): out['colour'] = int(m.group(4))
        if int(m.group(2)) in (252, 250): out['depth'] = int(m.group(5))
        if int(m.group(2)) in (253, 260): out['depth'] = int(m.group(5)); out['stencil'] = 1
        return out
    m = re.search(r'SCENE \S+ target \d+x\d+ fmt=\d+ samples=(\d+) targets=\d+ geom=\d+ blend=\d+ ds=(\d+)', st)
    if not m: return None
    tx = re.findall(r'TEXTURE (\S+) \d+x\d+ fmt=(\d+)', st)
    out = {'colour': 1}
    for nm, f in tx:
        if nm == 'depth' and f in ('250', '252', '260'): out['depth'] = 1 if m.group(1) == '1' else 0
        if nm == 'depth' and f in ('253', '260'): out['stencil'] = 0
    return out


def two_dump(scene):
    lab = M.dumps(scene)
    if lab.get('d000', '').startswith('before') and lab.get('d001', '').startswith('after'): return 'two'
    if lab.get('d000', '').startswith('after'): return 'post'
    return None


_DONORS = None


def donors():
    """pre-pass images of fresh targets in the two-dump scenes: {(fmt bpp, w, h, length): {runs tuple: [scene, ...]}}, from the capture"""
    global _DONORS
    if _DONORS is not None: return _DONORS
    _DONORS = {}
    for d in sorted(glob.glob(S1 + 'r_*') + glob.glob(S2 + 'r2_*')):
        if two_dump(d) != 'two' or load_actions(d) is None: continue
        if re.match(r'r2_(clr_|clrdraw_|clrd_|clrs_|clrds_|clrcds|f_fbfetch)', os.path.basename(d)): continue   # prefill = 1 (obcap_render2.h 112-119, 178)
        try:
            cap = X.Cap(d)
            r = [x for x in cap.records() if x['kind'] == 'render']
            if not r: continue
            t = r[0]['tail']; n = struct.unpack_from('<I', t, 4)[0]
            for i in range(n):
                lo, hi = struct.unpack_from('<II', t, 16 + 24 * i)
                va = hi << 32 | lo
                a = cap.g2a(va)
                if not a: continue
                ln = a[2] if a[0] == va else G.sub_target_len(cap, va)
                inw = [x for x in cap.allocs + cap.subs if x[0] == va]
                if not ln or not inw or len(inw[0][4]) < 12: continue
                iw = inw[0][4]
                key = ((iw[2] >> 24) & 0xff, iw[1] & 0xffff, (iw[1] >> 16) & 0xffff, ln, iw[11] & 0xfff)
                b0 = cap.gread(va, ln) or b''
                if len(b0) != ln: continue
                _DONORS.setdefault(key, {}).setdefault(tuple(M.runs_of(b0)), []).append(os.path.basename(d))
        except BaseException:
            continue
    return _DONORS


def stand_in(cap, va, ln):
    """pre-pass stand-in for an after-only scene: (image, how)"""
    iw = [x for x in cap.allocs + cap.subs if x[0] == va][0][4]
    bpp, w, h = (iw[2] >> 24) & 0xff, iw[1] & 0xffff, (iw[1] >> 16) & 0xffff
    key = (bpp, w, h, ln, iw[11] & 0xfff)
    d = donors().get(key)
    if d and len(d) == 1:
        runs, sc = next(iter(d.items()))
        return M.pre_image(ln, runs), 'driver pre-fill of the same texture kind (bpp %d, %dx%d, 0x%x B, in-word 11 low 0x%x) in %d two-dump scene(s) (%s)' % (
            bpp, w, h, ln, key[4], len(sc), ','.join(sc[:3]))
    if d: raise Refuse('after-only: the two-dump scenes disagree on the pre-fill of this texture kind %s' % (key,))
    L = agxfb.Layout(w, h, bpp)
    if bpp not in agxfb.RAW or L.data + L.meta > ln: raise Refuse('after-only: no donor and no rule for bpp %d' % bpp)
    return M.pre_image(ln, [(L.data, L.meta, agxfb.RAW[bpp])]), 'rule (no donor): zero + raw tag 0x%02x over the tag plane +0x%x..+0x%x (hardware fact pattern, H)' % (
        agxfb.RAW[bpp], L.data, L.data + L.meta)


def build_set(name, scene, out=None, png_dir=None):
    mode = two_dump(scene)
    if mode is None: raise Refuse('no after-complete dump (%s)' % M.dumps(scene))
    la = load_actions(scene)
    try:
        cap, r, rec, segs, rels, _ = G.build(scene, True)
    except SystemExit as e:
        raise Refuse('gen_replay: %s' % e)
    nrec = len([x for x in cap.records() if x['kind'] == 'render'])
    notes = []
    if nrec > 1: raise Refuse('%d render records in the capture (one-pass replay only)' % nrec)
    if mode == 'post':
        if la is None: raise Refuse('after-only, load actions unknown (not a plain render scene)')
        bad = [k for k, v in la.items() if v != 2]
        if bad: raise Refuse('after-only and load action %s for %s: the pre-pass content reaches the result (recapture with a before-trap4 dump)' % (
            ','.join('%s=%s' % (k, ('DontCare', 'Load', 'Clear')[la[k]]) for k in bad), ','.join(bad)))
        sa = store_actions(scene) or {}
        badst = [k for k, v in sa.items() if v != 1 and k != 'stencil']
        if badst: raise Refuse('after-only and store action DontCare for %s: macOS left the pre-pass bytes there, which the capture does not have' % ','.join(badst))
        if sa.get('stencil') == 0: notes.append('stencil store action DontCare (corpus 1): the stencil plane keeps its pre-pass bytes, so the stand-in must be the real driver pre-fill; it is the donor image of a two-dump scene of the same kind (H for this scene)')
        if any(s['gpu'] == 0x68000 for s in segs) and re.search(r'prog=7', open(os.path.join(scene, 'stdout.txt')).read()):
            raise Refuse('after-only big-geometry scene: the GPU writes the tiler pool 0x68000 page 1 (two-dump survey), its pre-pass bytes are unknown')
        post = cap
    else:
        post = X.Cap(scene, ('d000', 'd001'))
    tex = {t[5]: t for t in agxfb.scene_textures(scene)}
    lines = re.findall(r'TEXTURE (\S+) (\d+)x(\d+) fmt=(\d+) samples=(\d+)', open(os.path.join(scene, 'stdout.txt')).read())
    t = r['tail']; n = struct.unpack_from('<I', t, 4)[0]
    targets, checks = [], []
    for i in range(n):
        lo, hi = struct.unpack_from('<II', t, 16 + 24 * i)
        va = hi << 32 | lo
        a = cap.g2a(va)
        if not a: continue                                  # private (MSAA surface): mapped as zero fill, not compared
        own = [s for s in segs if s['gpu'] == va and s['kind'] == G.K_RT]
        host = [s for s in segs if any(v == va for v, _ in s.get('subrt', []))]
        if own:
            seg, ln, sub = own[0], a[2], None
            if seg['size'] != a[2]: raise Refuse('target 0x%x: segment 0x%x != allocation 0x%x' % (va, seg['size'], a[2]))
        elif host:
            seg = host[0]; ln = [l for v, l in seg['subrt'] if v == va][0]; sub = va - seg['gpu'] - seg['start']
            if sub < 0 or sub + ln > len(seg['body']): raise Refuse('sub-range target 0x%x outside the segment body' % va)
        else:
            raise Refuse('target 0x%x in no target segment' % va)
        b1 = post.gread(va, ln) or b''
        if mode == 'two':
            b0 = cap.gread(va, ln) or b''
            how = 'macOS pre-pass dump (before-trap4)'
        else:
            b0, how = stand_in(cap, va, ln)
            how = 'STAND-IN (after-only scene, every load action Clear, so the pre-pass content cannot reach the result): ' + how
        if len(b0) != ln or len(b1) != ln: raise Refuse('target 0x%x: dumps %d/%d of 0x%x bytes' % (va, len(b0), len(b1), ln))
        runs = M.runs_of(b0)
        if not (len(runs) <= M.MAXRUN and all(o % 4 == 0 and l % 4 == 0 for o, l, _ in runs) and M.pre_image(ln, runs) == b0):
            raise Refuse('target 0x%x: pre-pass image is not <= 4 aligned runs over zero (%s)' % (va, runs[:5]))
        if b0 == b1: notes.append('target %s 0x%x: the pass leaves it unchanged (expected = pre-pass image)' % (va in tex and tex[va][0] or 'rt%d' % i, va))
        if sub is not None:
            body = bytearray(seg['body'])
            if mode == 'two':
                if bytes(body[sub:sub + ln]) != b0: raise Refuse('sub-range target 0x%x: body bytes differ from the pre-pass image' % va)
                a0 = cap.gread(seg['gpu'] + seg['start'], len(body)); a1 = post.gread(seg['gpu'] + seg['start'], len(body))
                outside = [k for k in range(len(body)) if a0[k] != a1[k] and not sub <= k < sub + ln]
                if outside: raise Refuse('sub-range target 0x%x: the pass also wrote %d bytes of its allocation outside the target' % (va, len(outside)))
                notes.append('target 0x%x is a sub-range of segment 0x%x (+0x%x, 0x%x bytes); the pass changes no other byte of that allocation (before vs after)' % (
                    va, seg['gpu'], va - seg['gpu'], ln))
            else:
                body[sub:sub + ln] = b0; seg['body'] = bytes(body)
                notes.append('target 0x%x is a sub-range of segment 0x%x (+0x%x, 0x%x bytes); its after-dump bytes in the segment body are replaced by the stand-in' % (
                    va, seg['gpu'], va - seg['gpu'], ln))
        if va in tex:
            nm, w, h, fmt, smp = tex[va][:5]
        else:                                               # formats agxfb does not list (d16 250, d32s8 260): the depth/stencil TEXTURE line
            cand = [l for l in lines if l[0] in ('depth', 'stencil') and int(l[4]) == 1]
            nm, w, h, fmt, smp = (cand[0][0], int(cand[0][1]), int(cand[0][2]), int(cand[0][3]), 1) if cand else ('rt%d' % i, 0, 0, 0, 1)
        targets.append(dict(gpu=va, post=b1, w=w, h=h, fmt=fmt, samples=smp, runs=runs, name=nm, pre=b0, how=how))
        ck = '%s: no decoder' % nm
        if va in tex and fmt in agxfb.FORMATS and agxfb.FORMATS[fmt][2] and smp == 1:
            lv, comp = tex[va][7], tex[va][8]
            img, L = agxfb.decode(b1, w, h, fmt, smp, levels=lv, compressed=comp)
            ref = agxfb.reference(scene, nm, fmt)
            bpp = agxfb.FORMATS[fmt][1]
            bad_ref = None if ref is None or len(ref) < w * h * bpp else sum(1 for k in range(w * h) if img[k * bpp:(k + 1) * bpp] != ref[k * bpp:(k + 1) * bpp])
            pngp = os.path.join(DECODED, '%s-%s.png' % (os.path.basename(scene.rstrip('/')), nm))
            rgba = agxfb.to_rgba8(img, w, h, fmt)
            bad_png = None
            if os.path.exists(pngp):
                pw, ph, px = M.png_read(pngp)
                bad_png = sum(1 for k in range(pw * ph) if px[4 * k:4 * k + 4] != rgba[4 * k:4 * k + 4]) if (pw, ph) == (w, h) else -1
            if png_dir: agxfb.write_png(os.path.join(png_dir, '%s-%s.png' % (name, nm)), rgba, w, h)
            ck = '%s %dx%d %s: ref %s, png %s' % (nm, w, h, agxfb.FORMATS[fmt][0], 'none' if bad_ref is None else '%d px differ' % bad_ref,
                                                 'none' if bad_png is None else '%d px differ' % bad_png)
            if bad_ref or bad_png: raise Refuse('picture check: ' + ck)
        checks.append(ck)
    if not 1 <= len(targets) <= M.MAXT: raise Refuse('%d CPU-mapped targets' % len(targets))
    if all(x['pre'] == x['post'] for x in targets): raise Refuse('the pass changes no target')
    blob = G.pack(rec, segs, rels)
    nok, nrel, bad = G.verify(segs, rec, rels)
    if nok != nrel or bad: raise Refuse('rebase self-check %d/%d, %d refused' % (nok, nrel, bad))
    if len(blob) > M.RPLF_MAX: raise Refuse('container %d bytes > %d (AGX_RPLF_MAX)' % (len(blob), M.RPLF_MAX))
    if len(segs) > MAXSEG: raise Refuse('%d segments > AGX_RPL_MAXSEG %d' % (len(segs), MAXSEG))
    exp = M.pack_exp(targets)
    if len(exp) > M.EXP_MAX: raise Refuse('expectation %d bytes > AGX_EXP_MAX 0x%x (targets %s)' % (len(exp), M.EXP_MAX, ','.join('%s 0x%x' % (x['name'], len(x['post'])) for x in targets)))
    back = M.parse_exp(exp)
    assert [(x['gpu'], x['post'], x['runs']) for x in back] == [(x['gpu'], x['post'], [tuple(r) for r in x['runs']]) for x in targets]
    assert blob[:8] == b'AGXRPL01'
    ver, flags, nseg, nrel2, rec_off, rec_len, seg_off, rel_off, total, _ = struct.unpack_from('<10I', blob, 8)
    assert (ver, nseg, nrel2, rec_len, total) == (1, len(segs), len(rels), len(rec), len(blob))
    if out:
        open(os.path.join(out, name + '.rpl'), 'wb').write(blob)
        open(os.path.join(out, name + '.crc'), 'w').write('%08x\n' % (zlib.crc32(blob) & 0xffffffff))
        open(os.path.join(out, name + '.exp'), 'wb').write(exp)
        hdr = ['set %s from %s (tools/agxtri/mkset13.py), dumps: %s' % (name, scene, 'before-trap4 d000 + after-complete d001' if mode == 'two' else
                                                                        'after-complete d000 only'),
               'load actions: %s' % la] + ['pre-pass image of target %s (0x%x, 0x%x B): %s' % (x['name'], x['gpu'], len(x['post']), x['how']) for x in targets] + notes + ['']
        open(os.path.join(out, name + '.txt'), 'w').write('\n'.join(hdr) + G.listing(scene, cap, r, rec, segs, rels))
    kinds = collections.Counter(G.KNAMES[k] for _, _, k, _ in rels)
    return dict(name=name, scene=os.path.basename(scene.rstrip('/')), mode=mode, rpl=len(blob), crc='%08x' % (zlib.crc32(blob) & 0xffffffff), exp=len(exp),
                expcrc='%08x' % (zlib.crc32(exp) & 0xffffffff), nseg=len(segs), nrel=len(rels), kinds=dict(kinds), targets=targets, checks=checks,
                draws=M.draws(cap, rec), priv=[s for s in segs if s['why'].startswith('rt private')], notes=notes)


def survey(path):
    done = set(os.path.basename(s.rstrip('/')) for _, s, _ in M.SETS)
    rows = []
    for d in sorted(glob.glob(S1 + 'r_*') + glob.glob(S2 + 'r2_*')):
        n = os.path.basename(d)
        if not os.path.exists(os.path.join(d, 'calls.log')): rows.append('%s | refused | no calls.log (capture failed)' % n); continue
        tag = 'batch1' if n in done else ''
        try:
            s = build_set(n, d)
            rows.append('%s | buildable%s | %s, rpl %d B, exp %d B, %d seg, %d sites, targets %s; %s' % (
                n, ' ' + tag if tag else '', s['mode'], s['rpl'], s['exp'], s['nseg'], s['nrel'],
                ','.join('%s %dx%d f%d 0x%x' % (x['name'], x['w'], x['h'], x['fmt'], len(x['post'])) for x in s['targets']), ' | '.join(s['checks'])))
        except Refuse as e:
            rows.append('%s | refused%s | %s' % (n, ' ' + tag if tag else '', e))
        except Exception as e:
            rows.append('%s | refused%s | error %s: %s' % (n, ' ' + tag if tag else '', type(e).__name__, str(e)[:200]))
        print(rows[-1], flush=True)
    if path: open(path, 'w').write('\n'.join(rows) + '\n')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--out'); ap.add_argument('--png-dir'); ap.add_argument('--survey', action='store_true'); ap.add_argument('name', nargs='*')
    a = ap.parse_args()
    if a.survey:
        survey(a.out); return
    if not a.out: raise SystemExit('--out <dir> needed')
    os.makedirs(a.out, exist_ok=True)
    if a.png_dir: os.makedirs(a.png_dir, exist_ok=True)
    tab = re.findall(r'S1\("(b2_\w+)"\)', open(os.path.join(HERE, '..', '..', 'openboot', 'src', 'agx_rplfile.c')).read())
    if tab != [x[0] for x in SETS]: raise SystemExit('openboot/src/agx_rplfile.c sets[] (b2_*) differ from SETS: %s' % tab)
    rows = []
    for i, (name, scene, prop, gate) in enumerate(SETS):
        if a.name and name not in a.name: continue
        s = build_set(name, scene, a.out, a.png_dir)
        tl = '; '.join('%s %s 0x%x B pre %s' % (t['name'], hex(t['gpu']), len(t['post']), ','.join('%x+%x=%02x' % r for r in t['runs'])) for t in s['targets'])
        row = ('id %d %s (%s, gate %d, %s, %s): rpl %d B crc %s, %d segments, %d sites %s; exp %d B crc %s, %d target(s): %s; draws %s%s; check: %s%s' %
               (FIRST_ID + i, name, s['scene'], gate, prop, 'two dumps' if s['mode'] == 'two' else 'AFTER-ONLY, stand-in pre-pass', s['rpl'], s['crc'], s['nseg'],
                s['nrel'], s['kinds'], s['exp'], s['expcrc'], len(s['targets']), tl, s['draws'],
                '; private zero-fill %s' % ','.join('%x+%x' % (p['gpu'], p['size']) for p in s['priv']) if s['priv'] else '', ' | '.join(s['checks']),
                '; ' + '; '.join(s['notes']) if s['notes'] else ''))
        print(row, flush=True)
        rows.append(row)
    if not a.name:
        open(os.path.join(a.out, 'INDEX.txt'), 'w').write('batch-2 replay sets (tools/agxtri/mkset13.py)\n' + '\n'.join(rows) + '\n')


if __name__ == '__main__':
    main()
