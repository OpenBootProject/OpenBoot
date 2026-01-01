#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen m5e: the in-monitor pixel verdict for the generated sets without a capture counterpart (m4, m4b, m5a..m5d, gen_t0_cc2).

What the monitor does (OpenBoot-hwrun-build, image 2ff80934; file:line below are of that tree, agx_rplfile.c / agx_fbc_cmd.c / agx_fbc_view.c are identical at its HEAD 1571192f):

  * `agxfw render 12` (agx_fwboot.c rnd_tri_verdict2, :3620) compares every target of the .exp bytewise (lines `render tri: <set> target N <name> ...`).  If the header flag u32 @0x18 of the AGXEXP02
    file has bit 0 (AGX_EXP2_H_PIXELS, agx_rplfile.h) the byte lines are information only and the verdict is agx_fbc_pixel_verdict() of TARGET 0 of the file alone (agx_fwboot.c:3667-3673:
    `t = &s->rplf_x2.t[0]`).  There is no target selector and no per-target flag.
  * agx_fbc_pixel_verdict (agx_fbc_cmd.c:121-170): the target must be at most 512 per side and 65536 pixels; <set>.rgba (AGXRGB01) must be exactly 0x20 + w*h*4 bytes for the .exp's w x h of target 0
    (:63); <set>.mask (AGXMSK01, 0x14 + w*h) is read when its size is in 0x14..0x14+65536 and must then validate (else FAIL); no .mask = every pixel exact; the target bytes are decoded as
    an RGBA8 compressed surface (:156, agx_fbc_layout(AGX_FBC_RGBA8)) whatever the target's MTLPixelFormat, viewed with agx_fbc_to_rgba8(RGBA8) = unchanged bytes, and compared by
    agx_fbc_view.c agx_fbv_compare_mask (:123-156).  PASS = no class 0 / class 2 pixel differs.
  * So a pixel verdict exists today for a target 0 that is a colour target of 4 bytes per pixel whose compressed records use the 8-bit-channel layout: rgba8 (70), srgba8 (71), bgra8 (80, the
    reference is then the RAW byte view = R and B swapped relative to the picture).  rgb10a2 (90), rgba16f (115), depth32f (252) decode as garbage in their compressed subtiles; those sets
    need the monitor change described in m5e-report.md (use the .exp's format in the decode).

The .exp of a variant here = the existing .exp with (1) the descriptor of the pixel target first (the order of descriptors is free: every descriptor carries its captured VA and its data offset,
agx_fwboot.c rnd_stage_off finds a target by VA; the byte verdict and the pre-pass prefill loop over all targets), (2) header flag bit 0, (3) the file crc recomputed (it covers bytes 0x40..).
.rpl / .crc are not touched.  Written files: <name>.exp .rgba .mask next to each other (m5e/ = stage now; m5e/needs-monitor-change/ = after the monitor change).

    python3 -m tools.agxgen.m5e build [--all ./scratch/agxgen/all] [--out ./scratch/agxgen/m5e]
    python3 -m tools.agxgen.m5e build --image 88fd6dda --delta [--out ./scratch/agxgen/m5f]     (m5f: the integration image, only the files that differ from what m5e staged)
    python3 -m tools.agxgen.m5e simulate [--out ...] <console.log>...
"""
import argparse
import collections
import csv
import os
import struct
import sys
import zlib

try:
    from . import container as C, fbc, pixel as P
except ImportError:                                           # run as a script from the directory
    import container as C, fbc, pixel as P

FBC_MAXDIM = 512          # agx_fbc_cmd.c:12
FBC_MAXPIX = 65536        # agx_fbc_cmd.c:13
EXP_MAX = 0x20 + FBC_MAXPIX * 4      # agx_fbc_cmd.c:16: largest .rgba
MASK_MAX = 0x14 + FBC_MAXPIX         # agx_fbc_cmd.c:20
OUT_MAX = 0x40000                    # agx_fbc_cmd.c:17: decoded texels
EXP2_MAXT = 8             # agx_rplfile.h AGX_EXP2_MAXT
EXP2_RUNS = 4
H_PIXELS = 1              # agx_rplfile.h AGX_EXP2_H_PIXELS
RGBA8_OK = (70, 71, 80)   # MTLPixelFormat of the colour targets the monitor's RGBA8 decode reads correctly (80 through the raw reference)
CLASS_NAMES = ('exact', 'edge', 'approx', 'undef')

# ---------------------------------------------------------------- the monitor conventions (the image the files are written for)
# CONV_OLD: image 2ff80934 (m5e).  agx_fbc_pixel_verdict judges TARGET 0 only and decodes it as a compressed RGBA8 surface whatever its MTLPixelFormat, viewed unchanged: the reference carries the
#           raw bytes of the replayed target (bgra8: R/B swapped relative to the picture; rgb10a2: raw 32-bit words); formats it cannot decode need a monitor change.
# CONV_NEW: integration image 88fd6ddaf350cc0f53085ad25609ff0c6ea1ad22 (m5f).  agx_fbc_pixel_verdict_set / colour_verdict (openboot/src/agx_fbc_cmd.c): the colour target is picked BY NAME
#           (agx_exp2_pick_colour: "color0", else "colorN", else unnamed; depth formats 250..262 never), decoded with its OWN format (agx_fbc_fmt_from_mtl; unknown -> RGBA8) and viewed with
#           agx_fbc_to_rgba8 into 4 bytes per pixel RGBA8: the reference is that VIEW (for rgba8 / srgba8 the bytes; bgra8 -> R, G, B, A; rgb10a2 -> the first three bytes of the 32-bit word and
#           alpha 0xff; rgba16f -> round(clamp(v, 0, 1) * 255) per channel).  With no colour target a depth32f target is judged against <set>.depth.bin under <set>.depth.mask.
CONV_OLD = '2ff80934'
CONV_NEW = '88fd6dda'
CONVENTIONS = {CONV_OLD: 'image 2ff80934: target 0 decoded as RGBA8, raw bytes', CONV_NEW: 'image 88fd6ddaf350cc0f53085ad25609ff0c6ea1ad22: colour target by name, own format, agx_fbc_to_rgba8 view'}
IMAGE_COMMIT = {CONV_OLD: '2ff80934', CONV_NEW: '88fd6ddaf350cc0f53085ad25609ff0c6ea1ad22'}
DEPTH_ULPS = 84           # agx_fbc_view.h AGX_FBV_DEPTH_ULPS

# agx_fbc.c fd[] (the formats the monitor decodes): MTLPixelFormat -> (name, bytes per pixel).  Any other code is decoded and viewed as RGBA8 (colour_verdict: fmt < 0 -> AGX_FBC_RGBA8).
FBC_FORMATS = {10: ('r8', 1), 23: ('r16u', 2), 25: ('r16f', 2), 30: ('rg8', 2), 55: ('r32f', 4), 65: ('rg16f', 4), 70: ('rgba8', 4), 71: ('srgba8', 4), 80: ('bgra8', 4), 90: ('rgb10a2', 4),
               110: ('rgba16u', 8), 115: ('rgba16f', 8), 125: ('rgba32f', 16), 252: ('depth32f', 4), 253: ('stencil8', 1)}


def view_code(mtl):
    """the MTLPixelFormat the monitor decodes a colour target with (colour_verdict: unknown formats as RGBA8)"""
    return mtl if mtl in FBC_FORMATS else 70


def _f16_to_f32(h):
    """agx_fbc.c f16_to_f32: IEEE half -> the bits of the single"""
    sg = (h & 0x8000) << 16
    e, m = (h >> 10) & 0x1f, h & 0x3ff
    if e == 0x1f:
        return sg | 0x7f800000 | m << 13
    if e == 0:
        if m == 0:
            return sg
        e = 1
        while not m & 0x400:
            m <<= 1
            e -= 1
        m &= 0x3ff
        return sg | ((e + 112) & 0xff) << 23 | m << 13
    return sg | (e + 112) << 23 | m << 13


def _f32_to_u8(b):
    """agx_fbc.c f32_to_u8: round(clamp(v, 0, 1) * 255) of the IEEE single b, NaN -> 0, +inf -> 255, round half up"""
    e, m = (b >> 23) & 0xff, b & 0x7fffff
    if b & 0x80000000:
        return 0
    if e == 0xff:
        return 0 if m else 255
    if e >= 127:
        return 255
    t = (m | 0x800000 if e else m) * 255
    s = 150 - e if e else 149
    if s >= 40:
        return 0
    return (t + (1 << (s - 1))) >> s


def to_rgba8(mtl, raw, w, h):
    """agx_fbc_to_rgba8 (agx_fbc.c) of w*h raw texels of MTLPixelFormat mtl (a format the monitor does not know: RGBA8): the 4-byte-per-pixel view the reference .rgba must hold on the integration image"""
    code = view_code(mtl)
    bpp = FBC_FORMATS.get(code, ('rgba8', 4))[1]
    out = bytearray(4 * w * h)
    u16 = lambda p, o: p[o] | p[o + 1] << 8
    u32 = lambda p, o: p[o] | p[o + 1] << 8 | p[o + 2] << 16 | p[o + 3] << 24
    for i in range(w * h):
        p = raw[i * bpp:(i + 1) * bpp]
        q = 4 * i
        if code in (70, 71):
            out[q:q + 4] = p[:4]
        elif code == 80:
            out[q:q + 4] = bytes((p[2], p[1], p[0], p[3]))
        elif code in (55, 252):
            out[q:q + 3] = bytes([_f32_to_u8(u32(p, 0))]) * 3
            out[q + 3] = 255
        elif code == 25:
            out[q:q + 3] = bytes([_f32_to_u8(_f16_to_f32(u16(p, 0)))]) * 3
            out[q + 3] = 255
        elif code == 65:
            out[q] = _f32_to_u8(_f16_to_f32(u16(p, 0)))
            out[q + 1] = _f32_to_u8(_f16_to_f32(u16(p, 2)))
            out[q + 3] = 255
        elif code == 115:
            for c in range(4):
                out[q + c] = _f32_to_u8(_f16_to_f32(u16(p, 2 * c)))
        elif code == 125:
            for c in range(4):
                out[q + c] = _f32_to_u8(u32(p, 4 * c))
        elif code == 110:
            for c in range(4):
                out[q + c] = min(u16(p, 2 * c), 255)
        else:                                                       # r8, rg8, r16u, stencil8, rgb10a2: the default branch
            if bpp == 1:
                out[q:q + 3] = bytes([p[0]]) * 3
            else:
                out[q], out[q + 1], out[q + 2] = p[0], p[1] if bpp > 1 else 0, p[2] if bpp > 2 else 0
            out[q + 3] = 255
    return bytes(out)


def pick_colour(targets, ref_bytes):
    """agx_exp2_pick_colour (agx_rplfile.c at 88fd6dda): index of the colour target the reference picture belongs to, -1 none.  Three passes (name == "color0", name starts with "color", unnamed), depth
    formats 250..262 skipped; the first match of the pass whose picture size is 0x20 + w*h*4 (or ref_bytes == 0) wins, else the first match of all"""
    first = -1
    for pas in range(3):
        for i, t in enumerate(targets[:EXP2_MAXT]):
            if 250 <= t['fmt'] <= 262:
                continue
            nm = t['name']
            ok = nm == 'color0' if pas == 0 else (nm.startswith('color') if pas == 1 else nm == '')
            if not ok:
                continue
            if first < 0:
                first = i
            if ref_bytes == 0 or ref_bytes == 0x20 + t['w'] * t['h'] * 4:
                return i
    return first


class MonitorRefusal(Exception):
    """the monitor refuses the file (a -1 of agx_exp2_open / agx_exp3_open)"""


def _u32(b, o):
    return struct.unpack_from('<I', b, o)[0]


# ---------------------------------------------------------------- agx_exp2_open (agx_rplfile.c:575-632)
def exp2_open(b):
    b = bytes(b)
    if len(b) < 0x40 or b[:8] != b'AGXEXP02':                                          # :581-586
        raise MonitorRefusal('magic')
    n = _u32(b, 0xc)
    if _u32(b, 8) != 2 or _u32(b, 0x10) != len(b) or n < 1 or n > EXP2_MAXT or 0x40 + 0x80 * n > len(b):      # :588
        raise MonitorRefusal('version / total_len / count')
    if zlib.crc32(b[0x40:]) & 0xffffffff != _u32(b, 0x14):                              # :590 (crc of 0x40.., so the header flag @0x18 is outside it)
        raise MonitorRefusal('crc')
    out = dict(n=n, flags=_u32(b, 0x18), targets=[])                                   # :593: e->flags = ld32(b, 0x18)
    for i in range(n):
        d = b[0x40 + 0x80 * i:0x40 + 0x80 * (i + 1)]
        doff, ln = _u32(d, 0xc), _u32(d, 8)
        t = dict(gpu=struct.unpack_from('<Q', d, 0)[0], len=ln, w=_u32(d, 0x10), h=_u32(d, 0x14), fmt=_u32(d, 0x18), samples=_u32(d, 0x1c), nrun=_u32(d, 0x20),
                 name=d[0x58:0x67].split(b'\0')[0].decode(), flags=_u32(d, 0x24))
        if ln < 4 or ln & 3 or doff < 0x40 + 0x80 * n or doff + ln > len(b) or t['nrun'] > EXP2_RUNS:       # :604
            raise MonitorRefusal('target %d bounds' % i)
        if t['flags'] & 1:                                                                                  # :606 F_PREIMG
            poff = _u32(d, 0x68)
            if t['nrun'] or poff < 0x40 + 0x80 * n or poff + ln > len(b):
                raise MonitorRefusal('target %d pre-pass image' % i)
        t['runs'] = []
        for k in range(t['nrun']):
            r = struct.unpack_from('<III', d, 0x28 + 12 * k)
            if r[0] & 3 or r[1] & 3 or r[0] + r[1] > ln or r[2] > 0xff:                                     # :615
                raise MonitorRefusal('target %d run %d' % (i, k))
            t['runs'].append(r)
        t['post'] = b[doff:doff + ln]
        out['targets'].append(t)
    return out


def exp3_header_check(b):
    """agx_exp3_open (agx_rplfile.c:854) refuses u32 @0x18 != 0: an AGXEXP03 .exp cannot carry the pixel flag; the big targets (> 512 per side) have no in-monitor pixel verdict anyway"""
    if _u32(b, 0x18) != 0:
        raise MonitorRefusal('AGXEXP03 header flags must be 0')


def target_fits(w, h):
    """agx_fbc_cmd.c:129: the picture decoder takes w, h in 1..512 and w*h <= 65536"""
    return 1 <= w <= FBC_MAXDIM and 1 <= h <= FBC_MAXDIM and w * h <= FBC_MAXPIX


# ---------------------------------------------------------------- agx_fbv_compare_mask (agx_fbc_view.c:123-156)
def compare_mask(got, w, h, exp, mask=None, approx=2):
    """got / exp = w*h*4 bytes (RGBA8 view); mask = w*h class bytes or None (all class 0).  n[c] = pixels of class c, bad[c] = of them different (class 2: a byte beyond `approx` codes);
    pass = no class 0 / 2 pixel differs; class 3 skipped, class 1 counted, never required"""
    n, bad = [0] * 4, [0] * 4
    first = None
    for i in range(w * h):
        c = (mask[i] & 3) if mask is not None else 0
        g, e = got[4 * i:4 * i + 4], exp[4 * i:4 * i + 4]
        n[c] += 1
        if c == 3:
            continue
        diff = g != e
        if diff and c == 2:
            diff = any(abs(a - b) > approx for a, b in zip(g, e))
        if not diff:
            continue
        bad[c] += 1
        if c in (0, 2) and first is None:
            first = (i % w, i // w, g.hex(), e.hex())
    return dict(n=n, bad=bad, first=first, passed=not (bad[0] or bad[2]), **{'pass': not (bad[0] or bad[2])})


# ---------------------------------------------------------------- agx_fbc_pixel_verdict (agx_fbc_cmd.c:121-170) on a replayed target
def pixel_verdict(exp_bytes, rgba_bytes, mask_bytes, rt=None, convention=CONV_OLD, depth_bin=None, depth_mask=None):
    """the monitor's verdict of `render 12` for an .exp file and the contents of <set>.rgba / <set>.mask (None = missing).  rt = the replayed target-0 bytes (default: our own image of it, so
    the answer is whether reference and image are consistent).  status: 'BYTE' (flag clear: the byte verdict decides), 'PASS' / 'FAIL' (every refusal is a FAIL line in the monitor, why says which),
    'REFUSED' (convention CONV_NEW only: no colour and no depth32f target, the byte verdict stands).  convention: see CONV_OLD / CONV_NEW above"""
    if convention == CONV_NEW:
        return _pixel_verdict_new(exp_bytes, rgba_bytes, mask_bytes, rt, depth_bin, depth_mask)
    e = exp2_open(exp_bytes)
    if not e['flags'] & H_PIXELS:
        return dict(status='BYTE', why='header flag bit 0 clear: the byte compare of every target decides', target=e['targets'][0]['name'], refused=False)
    t = e['targets'][0]
    w, h = t['w'], t['h']
    res = dict(status='FAIL', target=t['name'], refused=True, exact=[0, 0], edge=[0, 0], approx=[0, 0], undef=0, first=None, why='')
    if not target_fits(w, h):                                                                                  # :129
        res['why'] = 'target %dx%d is beyond the picture decoder (at most 512x512, 65536 pixels)' % (w, h)
        return res
    if rgba_bytes is None or len(rgba_bytes) < 0x20 or len(rgba_bytes) > EXP_MAX:                              # :57
        res['why'] = '<set>.rgba missing or out of range'
        return res
    if len(rgba_bytes) != 0x20 + w * h * 4:                                                                    # :63
        res['why'] = '%d bytes do not match the %dx%d target (%d expected)' % (len(rgba_bytes), w, h, 0x20 + w * h * 4)
        return res
    r = bytes(rgba_bytes)
    if (r[:8] != b'AGXRGB01' or _u32(r, 8) != 1 or _u32(r, 0x14) != 0 or _u32(r, 0x18) != 0x20 or (_u32(r, 0xc), _u32(r, 0x10)) != (w, h)       # agx_rgba_open (agx_fbc_view.c:24-46)
            or zlib.crc32(r[0x20:]) & 0xffffffff != _u32(r, 0x1c)):
        res['why'] = '<set>.rgba is not a valid AGXRGB01 image of the target size (magic, size, crc)'
        return res
    mask = None
    if mask_bytes is not None and 0x14 <= len(mask_bytes) <= MASK_MAX:                                         # :144: a size outside this range is "no mask", silently
        m = bytes(mask_bytes)
        if m[:8] != b'AGXMSK01' or (_u32(m, 8), _u32(m, 12)) != (w, h) or len(m) != 0x14 + w * h:             # agx_msk_open (agx_fbc_view.c:108-121)
            res['why'] = '<set>.mask is not an AGXMSK01 mask of %dx%d' % (w, h)
            return res
        mask = m[0x14:]
    rt = t['post'] if rt is None else rt
    img, L = fbc.decode(rt[:], w, h, 70, tagplane=rt[fbc.Layout(w, h, 4).data:], stats=collections.Counter())      # :156: compressed RGBA8, whatever t['fmt'] is
    if L.data + L.meta > len(rt) or w * h * 4 > OUT_MAX:
        res['why'] = '%dx%d does not fit the target' % (w, h)
        return res
    c = compare_mask(img, w, h, r[0x20:], mask)
    res.update(refused=False, status='PASS' if c['pass'] else 'FAIL', exact=[c['n'][0], c['bad'][0]], edge=[c['n'][1], c['bad'][1]], approx=[c['n'][2], c['bad'][2]], undef=c['n'][3], first=c['first'],
               why=('every required pixel equal' if c['pass'] else 'a required pixel differs') + ('' if mask is not None else ' (no .mask file: every pixel exact)'))
    return res


def _read_ref(rgba_bytes, w, h, res):
    """the checks of fbc_load_name (agx_fbc_cmd.c at 88fd6dda): size range, exact size of the w*h*4-byte picture, AGXRGB01 header and crc; returns the pixel bytes or None (res['why'] set)"""
    if rgba_bytes is None or len(rgba_bytes) < 0x20 or len(rgba_bytes) > EXP_MAX:
        res['why'] = '<set>.rgba missing or out of range'
        return None
    if len(rgba_bytes) != 0x20 + w * h * 4:
        res['why'] = '%d bytes do not match the %dx%d target (%d expected)' % (len(rgba_bytes), w, h, 0x20 + w * h * 4)
        return None
    r = bytes(rgba_bytes)
    if (r[:8] != b'AGXRGB01' or _u32(r, 8) != 1 or _u32(r, 0x14) != 0 or _u32(r, 0x18) != 0x20 or (_u32(r, 0xc), _u32(r, 0x10)) != (w, h)
            or zlib.crc32(r[0x20:]) & 0xffffffff != _u32(r, 0x1c)):
        res['why'] = '<set>.rgba is not a valid AGXRGB01 image of the target size (magic, size, crc)'
        return None
    return r[0x20:]


def _read_mask(mask_bytes, w, h, res):
    """returns (ok, mask or None): a size outside 0x14..MASK_MAX is "no mask" silently, one inside that is not a valid AGXMSK01 of w x h is a FAIL"""
    if mask_bytes is not None and 0x14 <= len(mask_bytes) <= MASK_MAX:
        m = bytes(mask_bytes)
        if m[:8] != b'AGXMSK01' or (_u32(m, 8), _u32(m, 12)) != (w, h) or len(m) != 0x14 + w * h:
            res['why'] = '<set>.mask is not an AGXMSK01 mask of %dx%d' % (w, h)
            return False, None
        return True, m[0x14:]
    return True, None


def _pixel_verdict_new(exp_bytes, rgba_bytes, mask_bytes, rt, depth_bin, depth_mask):
    """agx_fbc_pixel_verdict_set of the integration image (agx_fbc_cmd.c at 88fd6dda, called from rnd_tri_verdict2 when the header flag bit 0 is set): colour_verdict of the colour target picked by
    name, else depth_verdict of the depth32f target, else REFUSED.  rt = the replayed bytes of the picked target (default: the .exp's own post-pass image)"""
    e = exp2_open(exp_bytes)
    if not e['flags'] & H_PIXELS:
        return dict(status='BYTE', why='header flag bit 0 clear: the byte compare of every target decides', target=e['targets'][0]['name'], refused=False)
    ref_len = len(rgba_bytes) if rgba_bytes is not None and len(rgba_bytes) >= 0x20 else 0     # agx_rplfile_size of <set>.rgba (0 when missing)
    ci = pick_colour(e['targets'], ref_len)
    if ci < 0:
        di = next((i for i, t in enumerate(e['targets']) if t['fmt'] == 252), -1)
        if di < 0:
            return dict(status='REFUSED', target=None, refused=True, why='none of the %d target(s) is a colour target or a depth32float plane: the byte verdict stands' % e['n'], first=None)
        return _depth_verdict(e['targets'][di], rt, depth_bin, depth_mask)
    t = e['targets'][ci]
    w, h = t['w'], t['h']
    res = dict(status='FAIL', target=t['name'], refused=True, exact=[0, 0], edge=[0, 0], approx=[0, 0], undef=0, first=None, why='')
    if not target_fits(w, h):
        res['why'] = 'target %dx%d is beyond the picture decoder (at most 512x512, 65536 pixels)' % (w, h)
        return res
    ref = _read_ref(rgba_bytes, w, h, res)
    if ref is None:
        return res
    ok, mask = _read_mask(mask_bytes, w, h, res)
    if not ok:
        return res
    rt = t['post'] if rt is None else rt
    code = view_code(t['fmt'])
    bpp = FBC_FORMATS.get(code, ('rgba8', 4))[1]
    L = fbc.Layout(w, h, bpp)
    if w * h * bpp > OUT_MAX or L.data + L.meta > len(rt):
        res['why'] = '%dx%d %s does not fit the target (decoded image limit %d bytes, %d + %d of %d)' % (w, h, FBC_FORMATS.get(code, ('rgba8',))[0], OUT_MAX, L.data, L.meta, len(rt))
        return res
    img, _ = fbc.decode(rt[:], w, h, code, tagplane=rt[L.data:], stats=collections.Counter())
    c = compare_mask(to_rgba8(t['fmt'], img, w, h), w, h, ref, mask)
    res.update(refused=False, status='PASS' if c['pass'] else 'FAIL', exact=[c['n'][0], c['bad'][0]], edge=[c['n'][1], c['bad'][1]], approx=[c['n'][2], c['bad'][2]], undef=c['n'][3], first=c['first'],
               why=('every required pixel equal' if c['pass'] else 'a required pixel differs') + ('' if mask is not None else ' (no .mask file: every pixel exact)'))
    return res


def _depth_verdict(t, rt, depth_bin, depth_mask):
    """depth_verdict (agx_fbc_cmd.c at 88fd6dda): <set>.depth.bin = w*h raw float words under <set>.depth.mask, equal or within DEPTH_ULPS float steps on class 2"""
    w, h = t['w'], t['h']
    res = dict(status='FAIL', target=t['name'], refused=True, exact=[0, 0], edge=[0, 0], approx=[0, 0], undef=0, first=None, why='', depth=True)
    if not target_fits(w, h):
        res['why'] = 'target beyond the picture decoder'
        return res
    if depth_bin is None or len(depth_bin) != w * h * 4 or len(depth_bin) > OUT_MAX:
        res['why'] = '<set>.depth.bin missing or not %d bytes' % (w * h * 4)
        return res
    ok, mask = _read_mask(depth_mask, w, h, res)
    if not ok:
        return res
    rt = t['post'] if rt is None else rt
    L = fbc.Layout(w, h, 4)
    img, _ = fbc.decode(rt[:], w, h, 252, tagplane=rt[L.data:], stats=collections.Counter())
    order = lambda v: ~v & 0xffffffff if v & 0x80000000 else v | 0x80000000
    n, bad, first = [0] * 4, [0] * 4, None
    for i in range(w * h):
        c = (mask[i] & 3) if mask is not None else 0
        g, x = struct.unpack_from('<I', img, 4 * i)[0], struct.unpack_from('<I', depth_bin, 4 * i)[0]
        n[c] += 1
        if c == 3:
            continue
        diff = g != x
        if diff and c == 2:
            diff = abs(order(g) - order(x)) > DEPTH_ULPS
        if diff:
            bad[c] += 1
            if c in (0, 2) and first is None:
                first = (i % w, i // w, struct.pack('<I', g).hex(), struct.pack('<I', x).hex())
    ok = not (bad[0] or bad[2])
    res.update(refused=False, status='PASS' if ok else 'FAIL', exact=[n[0], bad[0]], edge=[n[1], bad[1]], approx=[n[2], bad[2]], undef=n[3], first=first, why='depth plane')
    return res


# ---------------------------------------------------------------- the files
def pixel_sets(all_dir):
    """names (-> index row) of the sets that get an m5e variant: every current set whose style is pixels (m4, m4b, m5a..m5d) and gen_t0_cc2; the size ladder (already pixel-judged by the monitor with
    exp_flags.py), the capture counterparts and the four byte-style m2 variants are not touched"""
    with open(os.path.join(all_dir, 'index.tsv')) as f:
        rows = list(csv.DictReader(f, delimiter='\t'))
    return {r['name']: r for r in rows if r['kind'] != 'capture counterpart' and r['kind'] != 'size ladder' and (r['verdict_style'].startswith('pixels') or r['name'] == 'gen_t0_cc2')}


def raw_view(px, fmt):
    """the RGBA8 reference in the form the monitor compares: the decoded target bytes unchanged.  70 / 71: the .rgba as it is; 80 (bgra8): R and B swapped (the monitor shows the memory bytes as rgba)"""
    if fmt != 80:
        return px
    b = bytearray(px)
    b[0::4], b[2::4] = px[2::4], px[0::4]
    return bytes(b)


def rgba_file(w, h, px):
    return b'AGXRGB01' + struct.pack('<6I', 1, w, h, 0, 0x20, zlib.crc32(px) & 0xffffffff) + bytes(px)


def mask_bytes(path):
    return open(path, 'rb').read()


def variant(sets_dir, name, convention=CONV_OLD):
    """(exp bytes, rgba bytes, mask bytes, info) of one set for the monitor convention (CONV_OLD: m5e, CONV_NEW: m5f).  The .exp is the same in both (flag set, colour target first)"""
    old = C.Expected.read(os.path.join(sets_dir, name + '.exp'), strict=True)
    names = [t.name for t in old.targets]
    pt = 'color0' if 'color0' in names else 'depth'
    first = names.index(pt)
    tg = old.targets[first]
    e = C.Expected([tg] + [t for i, t in enumerate(old.targets) if i != first], old.version)
    b = bytearray(e.to_bytes())
    struct.pack_into('<I', b, 0x18, H_PIXELS)
    w, h, fmt = tg.w, tg.h, tg.fmt
    if pt == 'color0':
        pw, ph, px = P.read_rgba(os.path.join(sets_dir, name + '.rgba'))
        mk = mask_bytes(os.path.join(sets_dir, name + '.mask'))
        if convention == CONV_NEW:                             # the reference is the monitor's RGBA8 view of the target = our picture (the existing .rgba is that view for every format)
            pass
        elif fmt == 90:                                        # rgb10a2: the old image (after the change) compares the raw 32-bit words
            px = fbc.decode(tg.post, w, h, 70, tagplane=tg.post[fbc.Layout(w, h, 4).data:])[0]
        else:
            px = raw_view(px, fmt)
        assert (pw, ph) == (w, h)
        why = ''
    else:                                                      # depth-only: the raw float words as RGBA8 bytes, the depth mask
        px = open(os.path.join(sets_dir, name + '.depth.bin'), 'rb').read()
        mk = mask_bytes(os.path.join(sets_dir, name + '.depth.mask'))
    if convention == CONV_NEW:
        stage = pt == 'depth' and fmt == 252 or (pt == 'color0' and w * h * FBC_FORMATS.get(view_code(fmt), ('', 4))[1] <= OUT_MAX)
        why = '' if stage else 'decoded image beyond %d bytes' % OUT_MAX
        reference = 'picture (= agx_fbc_to_rgba8 view)' if pt == 'color0' else 'raw depth words (.depth.bin, read by depth_verdict)'
    else:
        stage = pt == 'color0' and fmt in RGBA8_OK
        reference = 'raw bytes (R/B swapped)' if fmt == 80 else ('raw words' if fmt in (90, 252) else 'existing .rgba')
        if not stage:
            why = {90: 'rgb10a2: compressed subtiles are decoded with the 8-bit layout today', 115: 'rgba16f: 8 bytes per pixel, the RGBA8 layout does not fit', 252: 'depth32f: compressed subtiles are decoded with the 8-bit layout today'}.get(fmt, 'format %d' % fmt)
    info = dict(pixel_target=pt, w=w, h=h, fmt=fmt, status='stage-now' if stage else 'needs-monitor-change', reason=why, ntargets=len(old.targets), reordered='yes' if first else 'no',
                reference=reference)
    return bytes(b), rgba_file(w, h, px), mk, info


STAGED_UNFLAGGED = ('gen_c_b02_blend_f16_overlap_r2',)       # staged on the integration image with its UNFLAGGED batch .exp on purpose (HANDOVER-FOR-HW.md 2b): the flagged file is a delta
EXTRA_SETS = ('gen_sz_256x256_tl64_r2',)                      # size-ladder set the integration run had no reference files for (m5e did not cover the size ladder; its generator .exp has flag 0)


def delta_sets(all_dir, m5e_dir, convention=CONV_NEW):
    """names whose files for `convention` differ from what the hardware run has staged: the m5e files (m5e/ for stage-now, m5e/needs-monitor-change/ otherwise; STAGED_UNFLAGGED excepted), and
    EXTRA_SETS (nothing staged)"""
    sets_dir = os.path.join(all_dir, 'sets')
    names = list(pixel_sets(all_dir)) + list(EXTRA_SETS)
    out = []
    for n in names:
        b, rg, mk, info = variant(sets_dir, n, convention)
        have = None
        for d in (m5e_dir, os.path.join(m5e_dir, 'needs-monitor-change')):
            if n not in STAGED_UNFLAGGED and all(os.path.exists(os.path.join(d, n + e)) for e in ('.exp', '.rgba', '.mask')):
                have = d
                break
        if have is None or [open(os.path.join(have, n + e), 'rb').read() for e in ('.exp', '.rgba', '.mask')] != [b, rg, mk]:
            out.append(n)
    return out


def _index_rows(all_dir):
    with open(os.path.join(all_dir, 'index.tsv')) as f:
        return {r['name']: r for r in csv.DictReader(f, delimiter='\t')}


def build(all_dir, out_dir, convention=CONV_OLD, only=None):
    """write the variants of every pixel set (or of `only`, a list of set names of index.tsv) for the monitor convention; CONV_OLD sorts into out_dir / out_dir/needs-monitor-change, CONV_NEW writes
    everything into out_dir (the image decodes every format).  Returns the index rows"""
    allrows = _index_rows(all_dir)
    sets = {n: allrows[n] for n in only} if only is not None else pixel_sets(all_dir)
    sets_dir = os.path.join(all_dir, 'sets')
    os.makedirs(out_dir, exist_ok=True)
    rows = []
    for name in sorted(sets, key=lambda n: int(sets[n]['id'])):
        r = sets[name]
        b, rg, mk, info = variant(sets_dir, name, convention)
        d = out_dir if info['status'] == 'stage-now' else os.path.join(out_dir, 'needs-monitor-change')
        os.makedirs(d, exist_ok=True)
        for ext, data in (('.exp', b), ('.rgba', rg), ('.mask', mk)):
            with open(os.path.join(d, name + ext), 'wb') as f:
                f.write(data)
        kw = {}
        if info['pixel_target'] == 'depth':
            kw = dict(depth_bin=rg[0x20:], depth_mask=mk)
        v = pixel_verdict(b, rg, mk, convention=convention, **kw)
        assert not v['refused'], (name, v)
        rows.append(dict(id=r['id'], name=name, directory=r['directory'], status=info['status'], pixel_target=info['pixel_target'], size='%dx%d' % (info['w'], info['h']), fmt=info['fmt'],
                         ntargets=info['ntargets'], reordered=info['reordered'], reference=info['reference'], self_verdict=v['status'], reason=info['reason']))
    cols = ['id', 'name', 'directory', 'status', 'pixel_target', 'size', 'fmt', 'ntargets', 'reordered', 'reference', 'self_verdict', 'reason']
    with open(os.path.join(out_dir, 'index.tsv'), 'w', newline='') as f:
        w = csv.DictWriter(f, cols, delimiter='\t', lineterminator='\n')
        w.writeheader()
        w.writerows(rows)
    with open(os.path.join(out_dir, 'handover.md'), 'w') as f:
        f.write(handover(rows) if convention == CONV_OLD else handover_new(rows, out_dir))
    return rows


def handover(rows):
    now = [r for r in rows if r['status'] == 'stage-now']
    need = [r for r in rows if r['status'] == 'needs-monitor-change']
    L = ['# m5e: pixel-verdict variants for the generated sets (agxgen)', '',
         'Same set name and id as in ./scratch/agxgen/all/index.tsv; `.rpl` and `.crc` are NOT here and stay as they are on the stick (their crc sidecars are unchanged). Do not change the set table.', '',
         'What differs from the files in the batch directories: the `.exp` has header flag @0x18 = 1 (AGX_EXP2_H_PIXELS), its first descriptor is the target the reference describes (the colour target; the depth / stencil',
         'target follows and is compared bytewise as information only), the file crc is recomputed. `.rgba` is the reference in the form the monitor compares (the raw bytes of target 0; for bgra8 R and B swapped);',
         '`.mask` is the existing mask. The monitor judges target 0 only (agx_fwboot.c:3667-3673) and decodes it as RGBA8 (agx_fbc_cmd.c:156).', '',
         '## A. Stage now (%d sets, today\'s image 2ff80934)' % len(now), '',
         'For every row copy all three files of `m5e/` to `/agxreplay/` on the stick, OVERWRITING the files of the same name that are there (the flagged copies made with exp_flags.py, and the `.rgba` / `.mask` from the batch',
         'directories). The `.rgba` of the bgra8 set (id 211) differs from the batch directory\'s file: overwrite it. Expected result of `render 12`: `<set> pixels WxH: exact N (0 differ) ...: PASS` and',
         '`<set>: PASS: pixels-only set, the pixel verdict decides (byte compare: K of T target(s) differ, not required)`.', '',
         '| id | set | size | fmt | targets | .exp | .rgba | .mask |', '|---|---|---|---|---|---|---|---|']
    for r in now:
        L.append('| %s | %s | %s | %s | %s | `m5e/%s.exp` over `%s.exp`%s | `m5e/%s.rgba` over `%s.rgba` (%s) | `m5e/%s.mask` over `%s.mask` |' % (
            r['id'], r['name'], r['size'], r['fmt'], r['ntargets'], r['name'], r['name'], ' (colour target moved to the first descriptor)' if r['reordered'] == 'yes' else '', r['name'], r['name'], r['reference'], r['name'], r['name']))
    L += ['', '## B. After the monitor change only (%d sets): files in `m5e/needs-monitor-change/`' % len(need), '',
          'Do NOT stage these on the current image: the monitor decodes target 0 as RGBA8, so compressed subtiles of an rgb10a2 / rgba16f / depth32f target decode wrongly and the verdict would be a false FAIL.',
          'On the stick keep (or restore from the batch directory) the UNFLAGGED `.exp` of these sets, i.e. the byte verdict and the offline route (`render 16` windows / dump -> `python3 -m tools.agxgen.pixel`).',
          'The files are final: they work as they are once agx_fbc_pixel_verdict uses the target\'s own format (m5e-report.md section 7).', '',
          '| id | set | size | fmt | pixel target | reference | why not today |', '|---|---|---|---|---|---|---|']
    for r in need:
        L.append('| %s | %s | %s | %s | %s | %s | %s |' % (r['id'], r['name'], r['size'], r['fmt'], r['pixel_target'], r['reference'], r['reason']))
    L.append('')
    return '\n'.join(L)


DEFAULT_M5E = './scratch/agxgen/m5e'


def staged_files(name, m5e_dir):
    """{ext: bytes} of what the hardware run staged for the set from m5e (STAGED_UNFLAGGED: the .exp was the unflagged batch file, so none of the three counts), {} when nothing was"""
    if name in STAGED_UNFLAGGED:
        return {}
    for d in (m5e_dir, os.path.join(m5e_dir, 'needs-monitor-change')):
        if all(os.path.exists(os.path.join(d, name + e)) for e in ('.exp', '.rgba', '.mask')):
            return {e: open(os.path.join(d, name + e), 'rb').read() for e in ('.exp', '.rgba', '.mask')}
    return {}


def handover_new(rows, out_dir, m5e_dir=DEFAULT_M5E):
    L = ['# m5f: corrected pixel-verdict files for the integration image (agxgen)', '',
         'For image commit **%s** (the integration image, word 1614 run; the monitor DECODES the colour target in its own format). Same set names and ids as ./scratch/agxgen/all/index.tsv; `.rpl` / `.crc` are not here and' % IMAGE_COMMIT[CONV_NEW],
         'stay as they are on the stick. Do not change the set table.', '',
         'The files of m5e (`./scratch/agxgen/m5e/`) were written for image **%s** (target 0 decoded as RGBA8, raw bytes). They stay valid for THAT image only: the m5e `.rgba` of id 211 (R/B swapped) and' % IMAGE_COMMIT[CONV_OLD],
         'the m5e `needs-monitor-change/` `.rgba` of id 231 (raw 32-bit words) are wrong for the integration image. Every other m5e file staged there is right for both images (m5f changes nothing else).', '',
         'What the integration image compares (agx_fbc_cmd.c colour_verdict): the colour target picked by name, decoded with its own MTLPixelFormat, viewed as 4 bytes per pixel RGBA8 by agx_fbc_to_rgba8 (rgba8, srgba8:',
         'the bytes; bgra8: R, G, B, A; rgb10a2: the first three bytes of the 32-bit word, alpha forced to 0xff; rgba16f: round(clamp(v, 0, 1) * 255) per channel); `<set>.rgba` is that view.', '',
         '| id | set | size | fmt | copy to /agxreplay/ (over what is there) |', '|---|---|---|---|---|']
    for r in rows:
        n = r['name']
        have = staged_files(n, m5e_dir)
        parts = []
        for e in ('.exp', '.rgba', '.mask'):
            new = open(os.path.join(out_dir, n + e), 'rb').read()
            if not have:
                what = 'new file' if e != '.exp' else 'over the UNFLAGGED batch `.exp`'
            elif have[e] == new:
                what = 'identical to the staged m5e file: copy not needed'
            else:
                what = 'REPLACES the staged m5e file'
            parts.append('`m5f/%s%s` (%s)' % (n, e, what))
        L.append('| %s | %s | %s | %s | %s |' % (r['id'], n, r['size'], r['fmt'], '; '.join(parts)))
    L += ['', 'Expected `render 12` lines on the integration image:', '']
    for r in rows:
        L.append('* %s (id %s): `%s pixels %s: target 0 color0 fmt %s: exact N (0 differ), ... every required pixel equal: PASS` and `%s: PASS: pixels-only set, the pixel verdict decides`' % (
            r['name'], r['id'], r['name'], r['size'], r['fmt'], r['name']))
    L.append('')
    return '\n'.join(L)


# ---------------------------------------------------------------- the hardware pictures of the first run through the monitor's compare
def hardware_picture(att, w, h):
    """{(x, y): rrggbbaa hex | None} from the windows of one attempt of a console.log (legend + rows); None = a `#` pixel (a colour beyond the window's 63-colour legend); a pixel of a lost row / line is absent"""
    pic = {}
    for (x0, y0), wn in att.items():
        for y in range(y0, y0 + wn['ch']):
            row = wn['rows'].get(y)
            for dx in range(wn['cw']):
                if row is None or len(row) <= dx:
                    continue                      # a lost row / line: the pixel is unread (not in the picture), unlike a `#` pixel (in the row, not in the legend: None)
                pic[(x0 + dx, y)] = wn['legend'].get(row[dx])
    return pic


def simulate_on_logs(m5e_dir, sets_dir, log_paths, names=None, convention=CONV_OLD):
    """{set: dict(status, ...)}: the m5e reference and mask (as the monitor loads them) against the picture rebuilt from the console.log of the first hardware run.  The picture the log holds IS the monitor's
    RGBA8 decode of the target (the driver's `render 16` prints the decode with the same agx_fbc_decode), so the compare is agx_fbv_compare_mask on the pixels that could be read.  Statuses as pixel.judge_attempt:
    FAIL (a required pixel differs), PARTIAL (all pixels read are right, windows / rows missing), PASS (every pixel read; `#` pixels, colours outside the 63-colour legend, are not verifiable and counted).
    convention CONV_NEW: the log prints the target decoded as rgba8 (`render 16` without a format), i.e. the raw memory bytes; the image's reference is the agx_fbc_to_rgba8 view of the target, so a legend
    colour is converted with the view of the set's colour format first (P.view_fn: rgba8 / srgba8 / bgra8); a set whose format has no such view (rgb10a2, rgba16f) has no readable picture and is left out"""
    out = {}
    for lp in log_paths:
        for name, atts in P.parse_log(lp).items():
            if names is not None and name not in names:
                continue
            rg = os.path.join(m5e_dir, name + '.rgba')
            if not os.path.exists(rg):
                continue
            w, h, ref = P.read_rgba(rg)
            mk = P.read_mask(os.path.join(m5e_dir, name + '.mask'), w, h)
            view = None
            if convention == CONV_NEW:
                if not any(t.name == 'color0' for t in C.Expected.read(os.path.join(sets_dir, name + '.exp'), strict=False).targets):
                    continue                                                  # a depth-only set: the log's picture is the depth words as RGBA8, the image reads <set>.depth.bin instead
                view = P.view_fn(P.color_fmt(sets_dir, name))
                if view is None:
                    continue
            for att in atts:
                pic = hardware_picture(att, w, h)
                if view is not None:
                    pic = {k: (view(v) if v is not None else None) for k, v in pic.items()}
                bad = collections.Counter()
                seen = unread = unverif = 0
                legends = {k: {(view(v) if view is not None else v) for v in wn['legend'].values()} for k, wn in att.items()}
                for y in range(h):
                    for x in range(w):
                        c = mk[y * w + x] & 3
                        e = ref[4 * (y * w + x):4 * (y * w + x) + 4]
                        g = pic.get((x, y), None)
                        if (x, y) not in pic:
                            unread += 1
                            continue
                        if g is None:
                            win = ((x // P.WINDOW) * P.WINDOW, (y // P.WINDOW) * P.WINDOW)
                            if e.hex() in legends.get(win, ()) and c in (0, 2):
                                bad[c] += 1                                    # the pixel's colour is not in the legend: it is not the expected one
                            elif c in (0, 2):
                                unverif += 1
                            continue
                        seen += 1
                        got = bytes.fromhex(g)
                        if c == 3:
                            continue
                        diff = got != e
                        if diff and c == 2:
                            diff = any(abs(a - b) > 2 for a, b in zip(got, e))
                        if diff:
                            bad[c] += 1
                req_bad = bad[0] + bad[2]
                st = 'FAIL' if req_bad else ('PARTIAL' if unread else 'PASS')
                out[name] = dict(status=st, bad=dict(bad), seen=seen, unread=unread, unverifiable=unverif)
    return out


# ---------------------------------------------------------------- depth / any target through the replay-segment hex dump (works on today's AGX_DIAG=1 image)
SEG_CHUNK = 0x1000          # agx_fwboot.c rnd_seg_hex (:2680): len is clipped to 0x1000 per call; all-zero 32-byte lines are not printed
SEG_BASE = 0x10000000000


def seg_dump_commands(gpu, nbytes):
    """the `agxfw render 0xff0e <len << 32 | va - 0x10000000000>` calls (one per 4 KiB) that print the replay segment holding the target at captured VA `gpu`, nbytes from its start
    (the data plane + tag plane of the target: fbc.Layout(w, h, bpp).data + .meta).  The first line of each answer is `agxfw render seg <i> +<off>: <8 words>` per non-zero 32-byte line"""
    return ['agxfw render 0xff0e 0x%x' % (SEG_CHUNK << 32 | (gpu - SEG_BASE + o)) for o in range(0, (nbytes + SEG_CHUNK - 1) // SEG_CHUNK * SEG_CHUNK, SEG_CHUNK)]


def parse_seg_hex(lines, nbytes, seg_off=0):
    """bytes [seg_off, seg_off + nbytes) of the segment from `render seg <i> +<off>: w0..w7` lines (little-endian words as printed by %08x); lines the monitor skipped (all zero) read as zero"""
    import re
    buf = bytearray(nbytes)
    rx = re.compile(r'^\+?agxfw render seg \d+ \+([0-9a-f]+): ((?:[0-9a-f]{8} ?){8})\s*$')
    for ln in lines:
        m = rx.match(ln.rstrip('\n'))
        if not m:
            continue
        off = int(m.group(1), 16) - seg_off
        words = m.group(2).split()
        for k, wd in enumerate(words):
            o = off + 4 * k
            if 0 <= o <= nbytes - 4:
                buf[o:o + 4] = int(wd, 16).to_bytes(4, 'little')
    return bytes(buf)


def judge_seg_dump(lines, w, h, fmt, expected, mask, seg_off=0):
    """judge a target (depth32f 252, any format fbc knows) from the segment hex dump: decode with the right format (fbc.decode) and compare with the raw expected words under the mask"""
    code = fmt
    bpp = fbc.FORMATS[code][1]
    L = fbc.Layout(w, h, bpp)
    st = parse_seg_hex(lines, L.data + L.meta, seg_off)
    return P.judge_planes(expected, mask, st[:L.data], st[L.data:L.data + L.meta], w, h, code)


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    sp = ap.add_subparsers(dest='cmd')
    b = sp.add_parser('build')
    b.add_argument('--all', default='./scratch/agxgen/all')
    b.add_argument('--out', default=None, help='default ./scratch/agxgen/m5e (image 2ff80934) or ./scratch/agxgen/m5f (image 88fd6dda)')
    b.add_argument('--image', default=CONV_OLD, choices=sorted(CONVENTIONS), help='the monitor convention the files are written for: ' + '; '.join('%s = %s' % kv for kv in sorted(CONVENTIONS.items())))
    b.add_argument('--delta', action='store_true', help='only the sets whose files differ from what m5e staged (plus %s)' % ', '.join(EXTRA_SETS))
    b.add_argument('--m5e', default=DEFAULT_M5E, help='the m5e directory --delta compares with')
    s = sp.add_parser('simulate')
    s.add_argument('--out', default='./scratch/agxgen/m5e')
    s.add_argument('--sets', default='./scratch/agxgen/all/sets')
    s.add_argument('logs', nargs='+')
    a = ap.parse_args(argv[1:])
    if a.cmd == 'build':
        out = a.out or ('./scratch/agxgen/m5e' if a.image == CONV_OLD else './scratch/agxgen/m5f')
        only = delta_sets(a.all, a.m5e, a.image) if a.delta else None
        rows = build(a.all, out, a.image, only)
        a.out = out
        c = collections.Counter(r['status'] for r in rows)
        print('%d sets: %s -> %s' % (len(rows), dict(c), a.out))
        return 0
    if a.cmd == 'simulate':
        names = {r['name'] for r in csv.DictReader(open(os.path.join(a.out, 'index.tsv')), delimiter='\t') if r['status'] == 'stage-now'}
        res = simulate_on_logs(a.out, a.sets, a.logs, names)
        off = P.judge_log(a.sets, a.logs, names=names)
        for n in sorted(res):
            print('%s\tin-monitor %s\toffline %s\t%s' % (n, res[n]['status'], off.get(n, {}).get('status'), res[n]))
        return 0
    ap.print_help()
    return 2


if __name__ == '__main__':
    sys.exit(main(sys.argv))
