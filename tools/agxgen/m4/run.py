#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""M4 sets: for every tier A / B combination build the pass (zero overrides), render the expected images with refrast, check the pair, and write the replay set

    python3 -m tools.agxgen.m4.run --out ./scratch/agxgen/m4 [--only a01,b03] [--tsv inventory/m4-combos.tsv]

Per combination  gen_c_<name>.{rpl,crc,exp,txt}  (pack.write_set: the .exp is the CODEC-ENCODED refrast image: fbc.encode = solid / raw records)  plus
  .rgba           AGXRGB01 pixel image of colour target 0 in the monitor's RGBA8 view (`agxfw render 17` / `render 16`; formats other than rgba8 / srgb8 go through the
                  monitor's own conversion agx_fbc_to_rgba8 (win/gpu/agxkmd/core/agx_fbc.c), reproduced here by `rgba_view`: the file is the view, so precision beyond 8 bits is lost)
  .mask           AGXMSK01 confidence classes of that target (0 exact, 1 edge, 2 approx, 3 undefined)
  .json           the description
  .color<k>.bin / .depth.bin / .stencil.bin (+ .mask)   raw expected memory bytes (row major, no padding) and masks of the other targets, for a host-side compare
"""
import argparse
import collections
import json
import os
import struct
import sys
import zlib

from tools.agxgen import blobstore, fbc, formats, pack, scenedesc
from tools.agxgen.m4 import checks, make, probe
from tools.agxgen.refrast import render

FBC_CODE = {'depth32_float': 252, 'depth16_unorm': 20, 'stencil8': 253}          # depth16: the 2-byte codec geometry (no codec name of its own)
# the formats the monitor's agx_fbc_to_rgba8 knows (agx_fbc.h): scenedesc format -> view kind
VIEW = {'rgba8_unorm': 'rgba8', 'rgba8_unorm_srgb': 'rgba8', 'bgra8_unorm': 'bgra8', 'r8_unorm': 'gray', 'rg8_unorm': 'raw', 'r16_float': 'r16f', 'rg16_float': 'rg16f', 'rgba16_float': 'rgba16f',
        'rgba16_unorm': 'rgba16u', 'r32_float': 'r32f', 'rgba32_float': 'rgba32f', 'rgb10a2_unorm': 'raw', 'depth32_float': 'r32f', 'stencil8': 'gray'}


def f16_to_f32(h):
    return struct.unpack('<e', struct.pack('<H', h))[0]


def f32_to_u8(b32):
    """agx_fbc.c f32_to_u8: round(clamp(v, 0, 1) * 255), NaN -> 0; the rounding is half up on the exact value"""
    v = struct.unpack('<f', struct.pack('<I', b32))[0]
    if v != v or v <= 0:
        return 0
    if v >= 1:
        return 255
    from fractions import Fraction
    t = Fraction(v) * 255 + Fraction(1, 2)
    return int(t)


def rgba_view(fmt, raw, w, h):
    """the RGBA8 view the monitor compares (agx_fbc_to_rgba8) of the memory bytes of a target in format `fmt`"""
    kind = VIEW.get(fmt)
    if kind is None:
        return None
    bpp = len(raw) // (w * h)
    out = bytearray(w * h * 4)
    for i in range(w * h):
        p = raw[i * bpp:(i + 1) * bpp]
        q = i * 4
        if kind == 'rgba8':
            out[q:q + 4] = p
        elif kind == 'bgra8':
            out[q:q + 4] = bytes((p[2], p[1], p[0], p[3]))
        elif kind == 'gray':
            out[q:q + 4] = bytes((p[0], p[0], p[0], 255))
        elif kind == 'raw':
            out[q:q + 4] = bytes((p[0], p[1] if bpp > 1 else 0, p[2] if bpp > 2 else 0, 255))
        elif kind in ('r32f',):
            g = f32_to_u8(struct.unpack('<I', p)[0])
            out[q:q + 4] = bytes((g, g, g, 255))
        elif kind == 'r16f':
            g = f32_to_u8(struct.unpack('<I', struct.pack('<f', f16_to_f32(p[0] | p[1] << 8)))[0])
            out[q:q + 4] = bytes((g, g, g, 255))
        elif kind == 'rg16f':
            c = [f32_to_u8(struct.unpack('<I', struct.pack('<f', f16_to_f32(p[2 * k] | p[2 * k + 1] << 8)))[0]) for k in range(2)]
            out[q:q + 4] = bytes((c[0], c[1], 0, 255))
        elif kind == 'rgba16f':
            out[q:q + 4] = bytes(f32_to_u8(struct.unpack('<I', struct.pack('<f', f16_to_f32(p[2 * k] | p[2 * k + 1] << 8)))[0]) for k in range(4))
        elif kind == 'rgba16u':
            out[q:q + 4] = bytes(min(255, p[2 * k] | p[2 * k + 1] << 8) for k in range(4))
        elif kind == 'rgba32f':
            out[q:q + 4] = bytes(f32_to_u8(struct.unpack('<I', p[4 * k:4 * k + 4])[0]) for k in range(4))
    return bytes(out)


def rgba_file(path, view, w, h):
    with open(path, 'wb') as f:
        f.write(b'AGXRGB01' + struct.pack('<6I', 1, w, h, 0, 0x20, zlib.crc32(view) & 0xffffffff) + view)


def encode_plane(img, w, h, fmt_name):
    """codec-encoded plane (data + tag plane) of a refrast Image"""
    return fbc.encode(img.to_bytes(), w, h, FBC_CODE.get(fmt_name, fmt_name) if fmt_name in FBC_CODE else scenedesc.FORMATS[fmt_name])


def post_images(built, imgs):
    """(post, parts): post = bytes of the colour allocation, or {role: bytes} with the depth allocation; the codec encoding of every compared target"""
    rt, dr = built.rt, built.depth_rt
    posts = {}
    if rt is not None:
        enc = fbc.encode(imgs['color0'].to_bytes(), rt['width'], rt['height'], scenedesc.FORMATS[rt['format']])
        want = rt['data'] + rt['tag'] if rt.get('subrange') else rt['alloc']
        if len(enc) != rt['data'] + rt['tag']:
            raise ValueError('codec plane %d bytes, the layout says data %d + tag %d' % (len(enc), rt['data'], rt['tag']))
        posts[rt['role']] = enc + bytes(want - len(enc))
    if dr is not None:
        t = built.plan.desc.targets
        w, h = dr['width'], dr['height']
        z = formats.zls_layout(built.plan.zattach.format, w, h)
        planes = bytearray(z[5] if not dr['subrange'] else dr['alloc'])
        if t.depth is not None:
            enc = encode_plane(imgs['depth'], w, h, t.depth.format if t.depth.format != 'depth32_float_stencil8' else 'depth32_float')
            if len(enc) != z[0] + z[1]:
                raise ValueError('depth plane %d bytes, layout %d' % (len(enc), z[0] + z[1]))
            planes[0:len(enc)] = enc
        if t.stencil is not None:
            enc = encode_plane(imgs['stencil'], w, h, 'stencil8')
            if len(enc) != z[3] + z[4]:
                raise ValueError('stencil plane %d bytes, layout %d' % (len(enc), z[3] + z[4]))
            so = z[2] if not (dr['subrange'] and t.depth is None) else 0
            planes[so:so + len(enc)] = enc
        posts[dr['role']] = bytes(planes)
    if len(posts) == 1 and dr is None:
        return list(posts.values())[0]
    return posts


def class_counts(imgs):
    return {k: v.counts() for k, v in imgs.items()}


def write_combo(name, out_dir, check=True, suffix='', note=None):
    """write the set of one combination; returns the summary row (dict).  Raises when the description is not buildable"""
    c = make.COMBOS[name]
    d = make.description(name)
    desc = scenedesc.from_dict(d)
    policy = blobstore.buffer_regime(d)
    d_, built = checks.build_combo(name, d)
    imgs = render(desc)
    post = post_images(built, imgs)
    sname = 'gen_c_' + name + suffix
    counts = class_counts(imgs)
    row = dict(name=name, set=sname, tier=c.tier, base=c.base, nearest=c.nearest or c.base, new=c.new, donor=built.donor, policy=policy, counts=counts, files=[], workaround=getattr(built, 'ctx_workaround', False))
    if check:
        a = checks.check_a(name, built)
        b_ok, b_diff = checks.check_b(name, built)
        row.update(check_a=a, check_b=b_ok)
    notes = ['M4 combination %s, tier %s: %s' % (name, c.tier, c.new),
             'NO CAPTURE has this combination. Expected image: tools/agxgen/refrast (validated on 236 captured scenes, 0 mismatches over 28.9 million exact-class pixels), encoded with the framebuffer codec (fbc.py: solid / raw records)',
             'base captured scene %s (nearest %s), blob-store donor %s, vertex-data layout regime %s (derived from the description creation order)' % (c.base, c.nearest or c.base, built.donor, policy),
             'pixel classes (exact / edge / approx / undefined): ' + '; '.join('%s %d / %d / %d / %d' % (k, v['exact'], v['edge'], v['approx'], v['undef']) for k, v in counts.items()),
             'VERDICT RULE: the pixel verdict is the one that counts: every EXACT-class pixel must equal the expected image, APPROX within 2 codes (8 / 16-bit) or 1e-5 (float), EDGE pixels are only reported. '
             'A BYTE verdict (render 12 against the .exp) can fail at edge subtiles with every pixel right: the GPU writes compressed records where fbc.py writes raw ones']
    if getattr(built, 'ctx_workaround', False):
        notes.append('the trailer of this pass has one slot id per entry (submission context slot_ids): the default context yields a trailer count that does not match its entries (builder bug, M4.md); the trailer is not in the container')
    if any(not im.resolved for im in imgs.values()):
        notes.append('NOT COMPARED: ' + ', '.join(k for k, im in imgs.items() if not im.resolved) + ' (multisample surface stored without resolve: the hardware run has no read-back for it; the colour result is the verdict)')
    notes += ['check (a), typed fields that differ from the build of %s (all inside the footprint of the changed properties %s): %d fields' % (c.nearest or c.base, ', '.join(row['check_a']['props']), row['check_a']['n_fields']) if check else 'checks not run']
    if note:
        notes.append(note)
    os.makedirs(out_dir, exist_ok=True)
    files = pack.write_set(built, out_dir, sname, post, notes)
    base = os.path.join(out_dir, sname)
    # description
    with open(base + '.json', 'w') as f:
        f.write(make.dumps(d))
    files.append(base + '.json')
    rt = built.rt
    k = 0
    for key in sorted(imgs):
        im = imgs[key]
        if key == 'color0' and rt is not None:
            view = rgba_view(rt['format'], im.to_bytes(), im.width, im.height)
            if view is not None:
                rgba_file(base + '.rgba', view, im.width, im.height)
                files.append(base + '.rgba')
            im.to_mask_file(base + '.mask')
            files.append(base + '.mask')
            row['rgba'] = view is not None
        elif not im.resolved:                                    # a multisample surface stored without resolve: no read-back exists (refrast: not comparable)
            row.setdefault('not_compared', []).append(key)
        else:
            stem = base + '.' + key
            with open(stem + '.bin', 'wb') as f:
                f.write(im.to_bytes())
            im.to_mask_file(stem + '.mask')
            files += [stem + '.bin', stem + '.mask']
            if key.startswith('color'):
                view = rgba_view(rt['format'], im.to_bytes(), im.width, im.height)
                if view is not None:
                    rgba_file(stem + '.rgba', view, im.width, im.height)
                    files.append(stem + '.rgba')
    row['files'] = files
    row['tag_note'] = 'subrange' if (rt and rt.get('subrange')) else ''
    return row


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', required=True)
    ap.add_argument('--only', default='')
    ap.add_argument('--tsv')
    a = ap.parse_args(argv)
    want = [x for x in a.only.split(',') if x]
    rows = []
    for name, c in make.COMBOS.items():
        if c.tier == 'C' or (want and not any(name.startswith(w) for w in want)):
            continue
        try:
            r = write_combo(name, a.out)
        except Exception as e:
            import traceback
            traceback.print_exc()
            r = dict(name=name, tier=c.tier, error='%s: %s' % (type(e).__name__, str(e)[:200]), files=[])
        rows.append(r)
        sys.stderr.write('%-36s %s\n' % (name, r.get('error') or 'ok donor %s' % r['donor']))
    if a.tsv:
        with open(a.tsv, 'w') as f:
            f.write('name\ttier\tbase\tnearest\tdonor\tpolicy\tfields_vs_nearest\tcheck_a_unexplained\tcheck_b\tpixels (color0: exact/edge/approx)\tproperties\tnew\n')
            for r in rows:
                if r.get('error'):
                    f.write('%s\t%s\t\t\t\t\t\t\t\t\t\t%s\n' % (r['name'], r['tier'], r['error']))
                    continue
                co = r['counts'].get('color0') or next(iter(r['counts'].values()))
                f.write('\t'.join(str(x) for x in (r['name'], r['tier'], r['base'], r['nearest'], r['donor'], r['policy'], r['check_a']['n_fields'], ','.join(r['check_a']['unexplained']) or '-', r['check_b'],
                                                   '%d/%d/%d' % (co['exact'], co['edge'], co['approx']), ','.join(r['check_a']['props']), r['new'])) + '\n')
    json.dump({r['name']: {k: v for k, v in r.items() if k != 'files'} for r in rows}, open(os.path.join(a.out, 'summary.json'), 'w'), indent=1, default=str)
    print('%d sets written to %s' % (len([r for r in rows if not r.get('error')]), a.out))
    return 0


if __name__ == '__main__':
    sys.exit(main())
