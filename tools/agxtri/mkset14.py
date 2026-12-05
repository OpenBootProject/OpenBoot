#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Batch-3 render replay sets for `agxfw render 11 <id>` from the third macOS capture session (corpus 3, host side, static), and the survey behind them.

  mkset14.py --out <dir> [--png-dir <dir>] [name ...]      build every entry of SETS (default) or the named ones
  mkset14.py --survey [--out <file>]                       try every scene of corpus 3 without writing; one row per scene (buildable or why not)

Corpus 3 (./scratch/agxcap-m5-2026-11-21/scenes3, capture3-session-report.md): one directory for all 286 scenes (rounds 1 and 2 recaptured, the new r3_* and c3_*),
the same per-scene layout as corpus 1/2 (calls.log, d000 before-trap4, d001 after-complete, stdout.txt, rt-*.bin). Every render scene has both dumps, so no
stand-in pre-pass image is used here. Container and expectation are those of mkset12/mkset13 (AGXRPL01, AGXEXP02) with three additions:
  * full pre-pass image (AGXEXP02 descriptor flag 1, agx_rplfile.h): a target whose before-dump contents are not <= 4 aligned runs over zero (a Load / DontCare
    load on a prefilled texture, the r2_clr* family, r2_f_fbfetch, the prefilled levels of r3_rt_*) carries its whole pre-pass image; the monitor writes it at
    `render 9` and before every run and counts "still pre-pass" against it;
  * extra verdict buffer (flag 2): the occlusion visibility buffer (stdout `BUFFER visibility gpu=.. length=..`) is compared like a target (pre-pass bytes from d000,
    post from d001); it is a sub-range of the vertex pool segment, found by captured VA as every target;
  * sub-resource targets (gen_replay build(whole=True)): a target that is a view of one mip level / slice / face / plane of a bigger texture allocation (no sel9
    sub-allocation at its VA) makes the whole texture the target, so the untouched levels / slices are compared too.
Sub-range targets may also lie in an all-zero allocation (r3_fbc_lossy: the lossy target at +0x800 of a zero 0x20000 allocation): the segment is zero fill and the
target lies inside its mapped size.
Ids: the monitor's set table (openboot/src/agx_rplfile.c sets[]) lists the b3_* names in the order of SETS, after the b2_* sets; the id is 6 + the index in sets[].
"""
import argparse, os, re, struct, sys, zlib, collections, glob
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, '..', 'agxcap'))
import gen_replay as G          # noqa: E402
import extract_render as X      # noqa: E402
import agxfb                    # noqa: E402
import mkset12 as M             # noqa: E402
import exp3 as E3               # noqa: E402

S3 = './scratch/agxcap-m5-2026-11-21/scenes3/'
MAXSEG = 40                     # AGX_RPL_MAXSEG (win/gpu/agxkmd/core/agx_render.h)
F_PREIMG, F_EXTRA = 1, 2        # AGXEXP02 descriptor flags @0x24 (agx_rplfile.h)
DEPTH_FMTS = (250, 252, 253, 255, 260)
# (set name, scene, property, gate[, 'same']); 'same' = the pass leaves every compared target byte-identical in macOS (a Load / DontCare
# round trip): built all the same, the verdict then also passes when the GPU writes nothing, so the run reads the stamps / COMPLETED too; order = monitor ids (agx_rplfile.c sets[] b3_* must match)
SETS = [
    # gate 21: tiler under load, 256x256 targets (no vertex buffer: vs_geo makes the positions from the vertex id)
    ('b3_geo10k', 'r3_geo_10k_256', '10k small triangles, one draw, 256x256 (tiler under load; no context store in the capture)', 21),
    ('b3_geo100k', 'r3_geo_100k_256', '100k small triangles, 256x256 (the TA context-store area 0x68000 is written in the capture: H partial render)', 21),
    ('b3_geo1m', 'r3_geo_1m_256', '1M small triangles, 256x256 (context store written; H several partial renders)', 21),
    # batch-2 stand-in sets, now with the real before dump
    ('b3_r8', 'r_fmt_r8', 'target format r8 (sub-range target), real pre-pass dump', 16),
    ('b3_r16f', 'r_fmt_r16f', 'target format r16f (sub-range target), real pre-pass dump', 16),
    ('b3_cs255', 'r2_clrsz_255x255', 'clear 255x255, real pre-pass dump', 16),
    ('b3_bc1', 'r_tex_bc1', 'BC1 sampled, real pre-pass dump', 17),
    ('b3_indirect', 'r_indirect', 'indirect draw, real pre-pass dump', 18),
    ('b3_stinv', 'r_st_invert', 'stencil Invert (stencil DontCare store), real pre-pass dump', 20),
    ('b3_stinc', 'r_st_inc_eq', 'stencil IncrClamp / Equal, real pre-pass dump', 20),
    ('b3_st2side', 'r_st_twosided', 'two-sided stencil, real pre-pass dump', 20),
    ('b3_wire', 'r_wire', 'fill mode lines, real pre-pass dump', 20),
    ('b3_front', 'r2_f_front', 'front_facing built-in, real pre-pass dump', 20),
    # batch-2 refusals: load / store actions, programmable blending, sample mask, occlusion, layered, tile function
    ('b3_clrLS', 'r2_clr_L_S', 'colour load Load, store Store, no draw (prefilled target; macOS leaves it byte-identical)', 16, 'same'),
    ('b3_clrCD', 'r2_clr_C_D', 'colour load Clear, store DontCare (macOS leaves the prefilled target byte-identical)', 16, 'same'),
    ('b3_clrsLS', 'r2_clrs_L_S', 'stencil load Load, store Store (sub-range S8 target; byte-identical in macOS)', 16, 'same'),
    ('b3_clrdsLC', 'r2_clrds_LC', 'D32S8: depth load Load, stencil load Clear', 16),
    ('b3_clrdrLS', 'r2_clrdraw_L_S', 'colour load Load + a draw', 16),
    ('b3_fbfetch', 'r2_f_fbfetch', 'programmable blending (framebuffer fetch, colour load Load)', 20),
    ('b3_smask', 'r2_f_smask', '[[sample_mask]] output at 4x', 20),
    ('b3_occl', 'r_occl', 'occlusion query Counting, visibility buffer as extra verdict buffer', 20),
    ('b3_layered', 'r2_f_layered', 'layered rendering, 4 slices, instance id selects the layer', 16),
    ('b3_tilefn', 'r2_tile_fn', 'tile function (imageblock read / write)', 20),
    # gate 20: rasterisation (new r3 scenes)
    ('b3_a2c', 'r3_a2c', 'alpha-to-coverage, 4x MSAA, resolve target (the per-sample read-out is a separate compute pass: not replayed)', 20),
    ('b3_dclamp', 'r3_depthclamp', 'depth clip mode Clamp, z outside 0..1', 20),
    ('b3_scisarr', 'r3_scis_array', 'two viewports + two scissor rects, viewport_array_index by instance', 20),
    ('b3_occlbool', 'r3_occl_bool', 'occlusion Boolean, 2 draws, visibility buffer as extra verdict buffer', 20),
    ('b3_occlcnt', 'r3_occl_count', 'occlusion Counting, 2 draws, visibility buffer as extra verdict buffer', 20),
    ('b3_stincst', 'r3_st_inc_store', 'stencil IncrClamp / Equal with stencil Store (the stencil plane carries the op)', 20),
    ('b3_ms4smask', 'r3_ms4_smask', '[[sample_mask]] 0x5 at 4x, resolve target', 20),
    # gate 18: vertex pipeline
    ('b3_restart16', 'r3_restart16', 'primitive restart 0xffff in a u16 triangle strip', 18),
    ('b3_restart32', 'r3_restart32', 'primitive restart 0xffffffff in a u32 triangle strip', 18),
    ('b3_basevtx', 'r3_basevertex', 'drawIndexedPrimitives baseVertex 3', 18),
    ('b3_baseinst', 'r3_baseinst', 'drawPrimitives baseInstance 2, 2 instances', 18),
    ('b3_vattr16', 'r3_vattr16', '16 vertex attributes of 14 formats + one per-instance attribute', 18),
    ('b3_vbufmulti', 'r3_vbuf_multi', 'stage_in from 3 vertex buffers, strides 16/32/12, offsets', 18),
    # gate 19: tessellation, mesh
    ('b3_tessquad', 'r3_tess_quad', 'tessellation quad domain', 19),
    ('b3_fraceven', 'r3_tess_frac_even', 'tessellation fractional even', 19),
    ('b3_tessgpu', 'r3_tess_gpu_factors', 'tessellation factors written by a compute pass before the render (factor buffer is GPU data)', 19,
     ('post_in', ((0x10000018100, 16),))),
    ('b3_meshobj', 'r3_mesh_object', 'object shader + mesh shader, 2 mesh threadgroups', 19),
    # gate 16: formats, sub-resources, own-allocation depth / stencil, MSAA store
    ('b3_rg16un', 'r3_fmt_rg16unorm', 'target format rg16unorm', 16),
    ('b3_r16un', 'r3_fmt_r16unorm', 'target format r16unorm (sub-range target)', 16),
    ('b3_r32ui', 'r3_fmt_r32uint', 'target format r32uint (integer)', 16),
    ('b3_rgba8ui', 'r3_fmt_rgba8uint', 'target format rgba8uint (integer)', 16),
    ('b3_rgba32si', 'r3_fmt_rgba32sint', 'target format rgba32sint (integer, 16 B/px)', 16),
    ('b3_rg11b10f', 'r3_fmt_rg11b10f', 'target format rg11b10float', 16),
    ('b3_mip1', 'r3_rt_mip1', 'render into mip level 1 of a 4-level texture (the whole texture is compared)', 16),
    ('b3_slice1', 'r3_rt_slice1', 'render into slice 1 of a 2-D array (whole array compared)', 16),
    ('b3_cube3', 'r3_rt_cube3', 'render into cube face 3 (whole cube compared)', 16),
    ('b3_3d2', 'r3_rt_3d2', 'render into plane 2 of a 3-D texture (whole texture compared)', 16),
    ('b3_d16own', 'r3_d16_only', 'D16 depth-only pass, own allocation', 16),
    ('b3_s8own', 'r3_s8_only', 'S8 stencil-only pass', 16),
    ('b3_ms4sr', 'r3_ms4_sr', '4x MSAA StoreAndMultisampleResolve, resolve target (MSAA surface private)', 16),
    ('b3_ms4dep', 'r3_ms4_depth', '4x MSAA colour + D32F depth, resolve target', 16),
    # gate 17: compressed textures, framebuffer compression variants
    ('b3_etc2', 'r3_tex_etc2_rgb8', 'ETC2 RGB8 sampled', 17),
    ('b3_eacrgba8', 'r3_tex_eac_rgba8', 'ETC2 EAC RGBA8 sampled', 17),
    ('b3_bc6h', 'r3_tex_bc6h', 'BC6H sampled', 17),
    ('b3_bc7', 'r3_tex_bc7', 'BC7 sampled', 17),
    ('b3_astc8', 'r3_tex_astc_8x8', 'ASTC 8x8 sampled', 17),
    ('b3_astchdr', 'r3_tex_astc_hdr', 'ASTC HDR sampled', 17),
    ('b3_fbcoff', 'r3_fbc_off', 'uncompressed colour target (allowGPUOptimizedContents NO)', 17),
    ('b3_fbclossy', 'r3_fbc_lossy', 'lossy-compressed colour target (private storage, sub-range of a zero allocation)', 17),
]


class Refuse(Exception):
    pass


def dumps2(scene):
    lab = M.dumps(scene)
    return lab.get('d000', '').startswith('before') and lab.get('d001', '').startswith('after')


def extra_buffers(scene):
    """(name, captured VA, length) of the extra verdict buffers named in stdout.txt: the occlusion visibility buffer"""
    st = open(os.path.join(scene, 'stdout.txt')).read()
    return [('visibility', int(g, 16), int(n)) for g, n in re.findall(r'BUFFER visibility gpu=0x([0-9a-f]+) cpu=0x[0-9a-f]+ length=(\d+)', st)]


def tex_lines(scene):
    return re.findall(r'TEXTURE (\S+) (\d+)x(\d+) fmt=(\d+) samples=(\d+)', open(os.path.join(scene, 'stdout.txt')).read())


def name_of(scene, cap, va, tex, used):
    """(name, w, h, fmt, samples) of a target: agxfb's texture table, else the TEXTURE line of the same size whose kind (depth / colour) fits the allocation"""
    if va in tex:
        return tex[va][:5]
    iw = [x for x in cap.allocs + cap.subs if x[0] == va]
    iw = iw[0][4] if iw and len(iw[0][4]) > 2 else None
    w, h = (iw[1] & 0xffff, (iw[1] >> 16) & 0xffff) if iw else (0, 0)
    known = {x[0] for x in tex.values()}                         # names agxfb places by their own VA
    for nm, lw, lh, lf, ls in tex_lines(scene):
        if nm in used or nm in known or int(ls) != 1 or (iw and (int(lw), int(lh)) != (w, h)): continue
        return nm, int(lw), int(lh), int(lf), 1
    for nm, lw, lh, lf, ls in tex_lines(scene):                  # sub-resource views: the texture of the scene (one colour texture)
        if nm not in used and int(ls) == 1 and int(lf) not in DEPTH_FMTS: return nm, int(lw), int(lh), int(lf), 1
    return 'rt', 0, 0, 0, 1


# formats agxfb has no channel model for, decoded with the model of a format of the same channel bit widths (a picture check only when it reproduces the CPU-read
# reference exactly; a mismatch says only that the substitute does not fit, so it is reported, not refused)
SUBST = {53: 55, 73: 70, 72: 70, 60: 65, 20: 25, 124: 125}


def own_alloc(cap, va):
    a = cap.g2a(va)
    return a and a[0] == va


def subst_check(scene, cap, va, b1, nm, w, h, fmt):
    iw = [x for x in cap.allocs + cap.subs if x[0] == va][0][4]
    sub = SUBST[fmt]
    try:
        img, L = agxfb.decode(b1, w, h, sub, 1, levels=max(1, (iw[2] >> 8) & 0xf), compressed=bool((iw[11] >> 34) & 1))
    except Exception as e:
        return '%s: no decoder (substitute %s failed: %s)' % (nm, agxfb.FORMATS[sub][0], type(e).__name__)
    ref = agxfb.reference(scene, nm, fmt)
    bpp = agxfb.FORMATS[sub][1]
    if ref is None or len(ref) < w * h * bpp: return '%s: no decoder (no reference)' % nm
    bad = sum(1 for k in range(w * h) if img[k * bpp:(k + 1) * bpp] != ref[k * bpp:(k + 1) * bpp])
    return '%s %dx%d fmt %d decoded with the %s channel model: ref %d px differ%s' % (nm, w, h, fmt, agxfb.FORMATS[sub][0], bad, '' if not bad else ' (substitute does not fit: byte checks only)')


def pack_exp(targets):
    """AGXEXP02 with the batch-3 flags: descriptors, then the post images, then the full pre-pass images (16-aligned)"""
    n = len(targets)
    pos = 0x40 + M.DESC * n
    blob = b''
    offs = []
    for t in targets:
        blob += b'\0' * (-(pos + len(blob)) % 16); po = pos + len(blob); blob += t['post']
        offs.append([po, 0])
    for i, t in enumerate(targets):
        if t['flags'] & F_PREIMG:
            blob += b'\0' * (-(pos + len(blob)) % 16); offs[i][1] = pos + len(blob); blob += t['pre']
    descs = b''
    for t, (po, pr) in zip(targets, offs):
        d = bytearray(M.DESC)
        runs = [] if t['flags'] & F_PREIMG else t['runs']
        struct.pack_into('<QIIIIIIII', d, 0, t['gpu'], len(t['post']), po, t['w'], t['h'], t['fmt'], t['samples'], len(runs), t['flags'])
        for k, (o, l, v) in enumerate(runs): struct.pack_into('<III', d, 0x28 + 12 * k, o, l, v)
        d[0x58:0x58 + 16] = t['name'].encode()[:15].ljust(16, b'\0')
        struct.pack_into('<I', d, 0x68, pr)
        descs += bytes(d)
    body = descs + blob
    h = bytearray(0x40)
    h[0:8] = b'AGXEXP02'
    struct.pack_into('<IIII', h, 8, 2, n, 0x40 + len(body), zlib.crc32(body) & 0xffffffff)
    return bytes(h) + body


def parse_exp(b):
    """as the monitor parses it (agx_exp2_open): {gpu, post, pre image (bytes), runs, flags, name}"""
    assert b[:8] == b'AGXEXP02'
    ver, n, total, crc = struct.unpack_from('<IIII', b, 8)
    assert ver == 2 and total == len(b) and zlib.crc32(b[0x40:]) & 0xffffffff == crc and 1 <= n <= M.MAXT
    out = []
    for i in range(n):
        d = b[0x40 + M.DESC * i:0x40 + M.DESC * (i + 1)]
        gpu, ln, off, w, h, fmt, smp, nrun, fl = struct.unpack_from('<QIIIIIIII', d, 0)
        runs = [struct.unpack_from('<III', d, 0x28 + 12 * k) for k in range(nrun)]
        pr = struct.unpack_from('<I', d, 0x68)[0]
        assert not (fl & F_PREIMG) or (nrun == 0 and 0x40 + M.DESC * n <= pr and pr + ln <= len(b))
        pre = b[pr:pr + ln] if fl & F_PREIMG else M.pre_image(ln, runs)
        out.append(dict(gpu=gpu, post=b[off:off + ln], pre=pre, runs=runs, flags=fl, w=w, h=h, fmt=fmt, name=d[0x58:0x68].rstrip(b'\0').decode()))
    return out


def build_set(name, scene, out=None, png_dir=None, same=False, post_in=(), exp3=False):
    if not os.path.exists(os.path.join(scene, 'calls.log')): raise Refuse('no calls.log (capture failed)')
    if not dumps2(scene): raise Refuse('needs a before-trap4 d000 and an after-complete d001 dump (has %s)' % M.dumps(scene))
    try:
        cap, r, rec, segs, rels, _ = G.build(scene, True, whole=True)
    except SystemExit as e:
        raise Refuse('gen_replay: %s' % e)
    nrec = len([x for x in cap.records() if x['kind'] == 'render'])
    if nrec > 1: raise Refuse('%d render records in the capture (one-pass replay only)' % nrec)
    post = X.Cap(scene, ('d000', 'd001'))
    pin_notes = []
    for va, ln in post_in:                          # input written by an earlier pass of the same command buffer that is not replayed (r3_tess_gpu_factors:
        b1 = post.gread(va, ln) or b''              # the compute pass writes the factors after d000): replay its after-complete (d001) bytes
        si = [i for i, s in enumerate(segs) if s['gpu'] <= va and va + ln <= s['gpu'] + s['size']]
        if len(b1) != ln or not si: raise Refuse('post_in 0x%x+0x%x: not in d001 / in no segment' % (va, ln))
        seg = segs[si[0]]
        o = va - seg['gpu'] - seg['start']
        if o < 0 or seg['kind'] != 0: raise Refuse('post_in 0x%x: not inside the data body of segment 0x%x' % (va, seg['gpu']))
        body = bytearray(seg['body']) + bytes(max(0, o + ln - len(seg['body'])))
        body[o:o + ln] = b1
        seg['body'] = bytes(body)
        pin_notes.append('input 0x%x+0x%x replayed from the after-complete dump (written by a pass that is not replayed): %s' % (va, ln, b1.hex()))
    tex = {t[5]: t for t in agxfb.scene_textures(scene)}
    extras = extra_buffers(scene)
    xva = {va for _, va, _ in extras}
    t = r['tail']; n = struct.unpack_from('<I', t, 4)[0]
    targets, checks, notes, used = [], [], list(pin_notes), set()
    by_seg = collections.defaultdict(list)          # segment index -> [(sub offset, len)] of every compared range inside it (for the outside check)

    def seg_holding(va, ln):
        for i, s in enumerate(segs):
            if s['gpu'] <= va and va + ln <= s['gpu'] + s['size']: return i
        return None

    ranges = []                                     # (va, len, name, w, h, fmt, samples, flags, why)
    for i in range(n):
        lo, hi = struct.unpack_from('<II', t, 16 + 24 * i)
        va = hi << 32 | lo
        if va in xva: continue                      # the visibility buffer is listed in the r3_occl_* trailers: compared as an extra buffer with its real length
        a = cap.g2a(va)
        if not a: continue                          # private (MSAA surface): mapped as zero fill, not compared
        own = [s for s in segs if s['gpu'] == va and s['kind'] == G.K_RT]
        whole = [s for s in segs if s['gpu'] == a[0] and s['kind'] == G.K_RT and a[0] != va]
        host = [s for s in segs if any(v == va for v, _ in s.get('subrt', []))]
        nm, w, h, fmt, smp = name_of(scene, cap, va, tex, used)
        used.add(nm)
        if own:
            if own[0]['size'] != a[2]: raise Refuse('target 0x%x: segment 0x%x != allocation 0x%x' % (va, own[0]['size'], a[2]))
            ranges.append((va, a[2], nm, w, h, fmt, smp, 0, 'own allocation'))
        elif whole:
            ranges.append((a[0], a[2], nm, w, h, fmt, smp, 0, 'sub-resource view at +0x%x of the texture allocation 0x%x: the whole allocation (0x%x B) is compared' % (va - a[0], a[0], a[2])))
        elif host:
            ln = [l for v, l in host[0]['subrt'] if v == va][0]
            ranges.append((va, ln, nm, w, h, fmt, smp, 0, 'sub-range +0x%x of segment 0x%x' % (va - host[0]['gpu'], host[0]['gpu'])))
        else:
            raise Refuse('target 0x%x in no target segment' % va)
    for nm, va, ln in extras:
        ln4 = (ln + 3) & ~3
        ranges.append((va, ln4, nm, 0, 0, 0, 0, F_EXTRA, 'extra verdict buffer (stdout BUFFER visibility, %d B)' % ln))
    for va, ln, nm, w, h, fmt, smp, fl, why in ranges:
        si = seg_holding(va, ln)
        if si is None: raise Refuse('%s 0x%x+0x%x lies in no replay segment' % (nm, va, ln))
        seg = segs[si]
        b0, b1 = cap.gread(va, ln) or b'', post.gread(va, ln) or b''
        if len(b0) != ln or len(b1) != ln: raise Refuse('%s 0x%x: dumps %d/%d of 0x%x bytes' % (nm, va, len(b0), len(b1), ln))
        if seg['kind'] != G.K_RT:                   # a range inside a data / zero segment: the container body must hold its pre-pass bytes (zero past the body)
            o = va - seg['gpu']
            view = bytes(seg['start']) + seg['body']
            view += bytes(max(0, o + ln - len(view)))
            if view[o:o + ln] != b0: raise Refuse('%s 0x%x: the replayed segment bytes differ from the pre-pass dump' % (nm, va))
            by_seg[si].append((va - seg['gpu'], ln))
        runs = M.runs_of(b0)
        flags = fl
        if not (len(runs) <= M.MAXRUN and all(o % 4 == 0 and l % 4 == 0 for o, l, _ in runs) and M.pre_image(ln, runs) == b0):
            flags |= F_PREIMG; runs = []
        if b0 == b1: notes.append('%s 0x%x: the pass leaves it unchanged (expected = pre-pass image)' % (nm, va))
        targets.append(dict(gpu=va, post=b1, pre=b0, w=w, h=h, fmt=fmt, samples=smp or 1, runs=runs, name=nm, flags=flags,
                            how='%s; pre-pass: %s' % (why, 'FULL IMAGE (flag 1: no runs over zero)' if flags & F_PREIMG else 'runs %s' % ','.join('%x+%x=%02x' % q for q in runs))))
        ck = '%s: no decoder' % nm
        if va in tex and fmt in agxfb.FORMATS and agxfb.FORMATS[fmt][2] and smp == 1 and not fl:
            lv, comp = tex[va][7], tex[va][8]
            img, L = agxfb.decode(b1, w, h, fmt, smp, levels=lv, compressed=comp)
            ref = agxfb.reference(scene, nm, fmt)
            bpp = agxfb.FORMATS[fmt][1]
            bad = None if ref is None or len(ref) < w * h * bpp else sum(1 for k in range(w * h) if img[k * bpp:(k + 1) * bpp] != ref[k * bpp:(k + 1) * bpp])
            if png_dir: agxfb.write_png(os.path.join(png_dir, '%s-%s.png' % (name, nm)), agxfb.to_rgba8(img, w, h, fmt), w, h)
            ck = '%s %dx%d %s: ref %s' % (nm, w, h, agxfb.FORMATS[fmt][0], 'none' if bad is None else '%d px differ' % bad)
            if bad: raise Refuse('picture check: ' + ck)
        elif fmt in SUBST and not fl and smp == 1 and own_alloc(cap, va):
            ck = subst_check(scene, cap, va, b1, nm, w, h, fmt)
        elif fl & F_EXTRA:
            ref = os.path.join(scene, 'visibility.bin')
            if os.path.exists(ref):
                rb = open(ref, 'rb').read()
                ck = '%s: equals visibility.bin (CPU read after the pass): %s' % (nm, b1[:len(rb)] == rb[:ln])
                if b1[:len(rb)] != rb[:ln]: raise Refuse('extra buffer check: ' + ck)
        checks.append(ck)
    for si, rs in by_seg.items():                   # the pass writes no byte of a host allocation outside the compared ranges
        seg = segs[si]
        a = cap.g2a(seg['gpu'])
        a0, a1 = cap.gread(seg['gpu'], a[2]) or b'', post.gread(seg['gpu'], a[2]) or b''
        outside = [k for k in range(min(len(a0), len(a1))) if a0[k] != a1[k] and not any(o <= k < o + l for o, l in rs)]
        if outside: raise Refuse('segment 0x%x: the pass also wrote %d bytes outside the compared ranges (+0x%x..)' % (seg['gpu'], len(outside), outside[0]))
        notes.append('segment 0x%x holds compared range(s) %s; the pass changes no other byte of that allocation (before vs after)' % (
            seg['gpu'], ','.join('+%x+%x' % q for q in rs)))
    if not 1 <= len(targets) <= M.MAXT: raise Refuse('%d compared targets (CPU-mapped)' % len(targets))
    if all(x['pre'] == x['post'] for x in targets) and not same: raise Refuse('the pass changes no compared target (byte-identical before and after)')
    blob = G.pack(rec, segs, rels)
    nok, nrel, bad = G.verify(segs, rec, rels)
    if nok != nrel or bad: raise Refuse('rebase self-check %d/%d, %d refused' % (nok, nrel, bad))
    if len(blob) > M.RPLF_MAX: raise Refuse('container %d bytes > %d (AGX_RPLF_MAX)' % (len(blob), M.RPLF_MAX))
    if len(segs) > MAXSEG: raise Refuse('%d segments > AGX_RPL_MAXSEG %d' % (len(segs), MAXSEG))
    if exp3:                                        # AGXEXP03 (mkset15.py): chunk checksums, no size limit but the container's
        try:
            exp, e3info = E3.pack_exp3(targets)
            back3 = E3.parse_exp3(exp)
        except ValueError as e:
            raise Refuse('AGXEXP03: %s' % e)
        assert [(x['gpu'], x['len']) for x in back3] == [(x['gpu'], len(x['post'])) for x in targets]
        notes.append('expectation AGXEXP03: %s' % '; '.join('%s: %d chunks of 64 KiB%s, %d dead data words' % (i['name'], i['chunks'], ' + tag plane 0x%x B' % i['tag_len'] if i['tag_len'] else '', i['dead_words']) for i in e3info))
    else:
        exp = pack_exp(targets)
        if len(exp) > M.EXP_MAX: raise Refuse('expectation %d bytes > AGX_EXP_MAX 0x%x (targets %s)' % (len(exp), M.EXP_MAX, ','.join('%s 0x%x' % (x['name'], len(x['post'])) for x in targets)))
        back = parse_exp(exp)
        assert [(x['gpu'], x['post'], x['pre'], x['flags']) for x in back] == [(x['gpu'], x['post'], x['pre'], x['flags']) for x in targets]
    assert blob[:8] == b'AGXRPL01'
    ver, flags, nseg, nrel2, rec_off, rec_len, seg_off, rel_off, total, _ = struct.unpack_from('<10I', blob, 8)
    assert (ver, nseg, nrel2, rec_len, total) == (1, len(segs), len(rels), len(rec), len(blob))
    stage = sum((s['size'] + 0x3fff) & ~0x3fff for s in segs)
    if out:
        open(os.path.join(out, name + '.rpl'), 'wb').write(blob)
        open(os.path.join(out, name + '.crc'), 'w').write('%08x\n' % (zlib.crc32(blob) & 0xffffffff))
        open(os.path.join(out, name + '.exp'), 'wb').write(exp)
        hdr = ['set %s from %s (tools/agxtri/mkset14.py), dumps: before-trap4 d000 + after-complete d001' % (name, scene)] + [
            'compared %s (0x%x, 0x%x B, flags %d): %s' % (x['name'], x['gpu'], len(x['post']), x['flags'], x['how']) for x in targets] + notes + ['']
        open(os.path.join(out, name + '.txt'), 'w').write('\n'.join(hdr) + G.listing(scene, cap, r, rec, segs, rels))
    kinds = collections.Counter(G.KNAMES[k] for _, _, k, _ in rels)
    return dict(name=name, scene=os.path.basename(scene.rstrip('/')), rpl=len(blob), crc='%08x' % (zlib.crc32(blob) & 0xffffffff), exp=len(exp),
                expcrc='%08x' % (zlib.crc32(exp) & 0xffffffff), nseg=len(segs), nrel=len(rels), kinds=dict(kinds), targets=targets, checks=checks,
                draws=M.draws(cap, rec), priv=[s for s in segs if s['why'].startswith('rt private')], notes=notes, stage=stage)


def survey(path, only=None):
    done = {x[1] for x in SETS}
    same = {x[1] for x in SETS if 'same' in x[4:]}
    rows = []
    for d in sorted(glob.glob(S3 + '*/')):
        n = os.path.basename(d.rstrip('/'))
        if only and n not in only: continue
        if n.startswith('c'):
            rows.append('%s | compute | compute scene (c2/c3): the compute replay path, not a render set' % n); print(rows[-1], flush=True); continue
        tag = ' built' if n in done else ''
        try:
            s = build_set(n, d.rstrip('/'), same=n in same)
            if n in same: tag += ' (byte-identical before and after: built as a Load / DontCare round trip)'
            rows.append('%s | buildable%s | rpl %d B, exp %d B, stage %d B, %d seg, %d sites, compared %s; %s%s' % (
                n, tag, s['rpl'], s['exp'], s['stage'], s['nseg'], s['nrel'],
                ','.join('%s %dx%d f%d 0x%x%s' % (x['name'], x['w'], x['h'], x['fmt'], len(x['post']), ' IMG' if x['flags'] & F_PREIMG else '') for x in s['targets']),
                ' | '.join(s['checks']), '; private zero-fill ' + ','.join('%x+%x' % (p['gpu'], p['size']) for p in s['priv']) if s['priv'] else ''))
        except Refuse as e:
            rows.append('%s | refused%s | %s' % (n, tag, e))
        except Exception as e:
            rows.append('%s | refused%s | error %s: %s' % (n, tag, type(e).__name__, str(e)[:200]))
        print(rows[-1], flush=True)
    if path: open(path, 'w').write('\n'.join(rows) + '\n')


def table_ids():
    """{name: id} of the monitor's set table (agx_rplfile.c sets[]: id = agx_rplf_count() + 1 + index, agx_rplf_count() = 5 single containers)"""
    src = open(os.path.join(HERE, '..', '..', 'openboot', 'src', 'agx_rplfile.c')).read()
    body = src[src.index('static const char sets1[]'):]
    body = body[:body.index('#undef S1')]
    names = ['tri', 'tri2', 'trifs'] + re.findall(r'S1\("(\w+)"\)', body)  # the three merged-piece rows are sets3[], every other set is an S1() row
    return {nm: 6 + i for i, nm in enumerate(names)}, names


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--out'); ap.add_argument('--png-dir'); ap.add_argument('--survey', action='store_true'); ap.add_argument('name', nargs='*')
    a = ap.parse_args()
    if a.survey:
        survey(a.out); return
    if not a.out: raise SystemExit('--out <dir> needed')
    os.makedirs(a.out, exist_ok=True)
    if a.png_dir: os.makedirs(a.png_dir, exist_ok=True)
    ids, names = table_ids()
    b3 = [x for x in names if x.startswith('b3_')]
    if b3 != [x[0] for x in SETS]: raise SystemExit('openboot/src/agx_rplfile.c sets[] (b3_*) differ from SETS: %s' % b3)
    rows = []
    for e in SETS:
        name, scene, prop, gate = e[:4]
        if a.name and name not in a.name: continue
        opt = dict(x for x in e[4:] if isinstance(x, tuple))
        s = build_set(name, S3 + scene, a.out, a.png_dir, same='same' in e[4:], post_in=opt.get('post_in', ()))
        tl = '; '.join('%s %s 0x%x B flags %d pre %s' % (t['name'], hex(t['gpu']), len(t['post']), t['flags'], 'IMAGE' if t['flags'] & F_PREIMG else
                                                         ','.join('%x+%x=%02x' % q for q in t['runs'])) for t in s['targets'])
        row = ('id %d %s (%s, gate %d, %s): rpl %d B crc %s, %d segments, %d sites %s, stage %d B; exp %d B crc %s, %d target(s): %s; draws %s%s; check: %s%s' %
               (ids[name], name, s['scene'], gate, prop, s['rpl'], s['crc'], s['nseg'], s['nrel'], s['kinds'], s['stage'], s['exp'], s['expcrc'], len(s['targets']), tl,
                s['draws'], '; private zero-fill %s' % ','.join('%x+%x' % (p['gpu'], p['size']) for p in s['priv']) if s['priv'] else '', ' | '.join(s['checks']),
                '; ' + '; '.join(s['notes']) if s['notes'] else ''))
        print(row, flush=True)
        rows.append(row)
    if not a.name:
        open(os.path.join(a.out, 'INDEX.txt'), 'w').write('batch-3 replay sets (tools/agxtri/mkset14.py)\n' + '\n'.join(rows) + '\n')


if __name__ == '__main__':
    main()
