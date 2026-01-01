#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""M4b sets: build (context donor / joins as the spec says), check, render the expected image, write the replay set

    python3 -m tools.agxgen.m4b.run --out ./scratch/agxgen/m4b [--only g01,h02]
"""
import argparse
import collections
import json
import os
import sys

from tools.agxgen import blobstore, build as B, decode as DEC, pack, reach as RCH, scenedesc, shifted as SH
from tools.agxgen.m4 import checks as M4C, footprint, probe, run as M4RUN
from tools.agxgen.m4b import checks, make
from tools.agxgen.refrast import render


def build_spec(sp, d=None):
    """(description dict, Built) with the spec's context donor and joins; zero overrides.  Donors are restricted to scenes the builder reproduces (M4 checks.exclude_nongenerated).
    The default submission context has one slot id (builder issue 1 of M4.md): a pass with several trailer entries gets one slot id per entry"""
    d = d if d is not None else make.description(sp.name)
    ex = M4C.exclude_nongenerated()
    desc = scenedesc.from_dict(d)
    st = probe.store()
    b = B.build(desc, st, exclude=ex, join=sp.join or None, context=sp.ctx, depth_free=sp.depth_free)
    n = b.pass_.submit.trailer_header.count
    if len(b.pass_.submit.entries) != n:
        ctx = B.Ctx(pass_id=B.DEFAULT_CTX.pass_id, slot_id=B.DEFAULT_CTX.slot_id, slot_ids=tuple(B.DEFAULT_CTX.slot_id + i for i in range(n)))
        b = B.build(desc, st, ctx=ctx, exclude=ex, join=sp.join or None, context=sp.ctx, depth_free=sp.depth_free)
        b.ctx_workaround = True
    return d, b


def legend(imgs, built):
    """{target: {'view': 'rgba' | 'f32' | 'raw', 'exact': {colour: n}, 'edge': {colour: n}, 'classes': {...}}}: the pixel colours of every compared target as the hardware side decodes them (the monitor's RGBA8 view of the
    colour targets; depth as the float32 value, stencil as the byte), exact-class pixels (mask 0) apart from edge pixels (mask 1), approx / undefined counted"""
    out = {}
    rt = built.rt
    for key in sorted(imgs):
        im = imgs[key]
        if not im.resolved:
            continue
        m = im.mask_bytes()
        raw = im.to_bytes()
        n = im.width * im.height
        if key.startswith('color'):
            fmt = rt['format']
            view = M4RUN.rgba_view(fmt, raw, im.width, im.height)
            names = [view[4 * i:4 * i + 4].hex() for i in range(n)] if view is not None else None
            kind = 'rgba8 view (%s)' % fmt
        elif key == 'depth':
            bpp = len(raw) // n
            names = [raw[i * bpp:(i + 1) * bpp].hex() for i in range(n)]
            kind = 'raw depth word (%d bytes, little endian hex)' % bpp
        else:
            names = [raw[i:i + 1].hex() for i in range(n)]
            kind = 'stencil byte'
        if names is None:
            continue
        ex, ed = collections.Counter(), collections.Counter()
        for i in range(n):
            if m[i] == 0:
                ex[names[i]] += 1
            elif m[i] == 1:
                ed[names[i]] += 1
        out[key] = dict(kind=kind, exact=dict(ex.most_common()), edge=dict(ed.most_common()), classes=im.counts())
    return out


def honesty(sp, d, built, a):
    """the honesty columns of a set: footprint source, donors, carried items, pass-program key captured together with the pipelines"""
    comp = built.composition
    pk = blobstore.pass_program_key(d)
    pl = checks.pipelines_of(d)
    seen = []
    for launch, (pn, drs) in enumerate(blobstore.launches_of(d)):
        mine = checks.pipelines_of({'pipelines': [p for p in d['pipelines'] if p['name'] == pn]})[0]
        hit = []
        for n in sorted(probe.generated_scenes()):
            sd = blobstore._scene_json(n)
            if sd is None or not sd.get('draws') or blobstore.pass_program_key(sd) != pk:
                continue
            if mine in checks.pipelines_of({'pipelines': [p for p in sd['pipelines']]}):
                hit.append(n)
        seen.append(hit)
    builder_only = bool(a['builder_only'] or a['weak'])
    return dict(
        footprint_source='captured one-property pairs only' if not builder_only else 'builder-derived for: ' + '; '.join(a['weak'] + a['builder_only'][:6]),
        context=comp.context, launches=['own' if p is None else '%s:%d' % p for p in comp.pipelines], replaced=comp.replaced,
        pass_programs='from the context donor %s (the pass-program items are keyed by the pass-program key; the donor has that key)' % comp.context,
        carried=dict(built.carried_counts()), field_classes=built.field_classes(),
        pass_key_with_pipelines=['yes: %s' % ', '.join(h[:3]) if h else 'NO: no captured pass with this pass-program key contains this pipeline' for h in seen])


def category(built):
    """run-order category: 1 = no join and the context donor is the scene with the description's key; 2 = one launch joined; 3 = more joins or a hand-named context donor of other pipelines"""
    comp = built.composition
    joined = sum(1 for p in comp.pipelines if p is not None)
    return 1 if joined == 0 and not comp.replaced else (2 if joined == 1 else 3)


def write_spec(name, out_dir, check=True, suffix='', note=None):
    sp = make.SPECS[name]
    d, built = build_spec(sp)
    desc = scenedesc.from_dict(d)
    imgs = render(desc)
    post = M4RUN.post_images(built, imgs)
    sname = 'gen_c2_' + name + suffix
    row = dict(name=name, set=sname, spec_cat=sp.cat, why=sp.why, interplay=list(sp.interplay), base=sp.base, nearest=sp.nearest, context=sp.ctx, join=sp.join, donor=built.donor)
    row['legend'] = legend(imgs, built)
    row['classes'] = {k: v.counts() for k, v in imgs.items()}
    row['category'] = category(built)
    a = checks.check_a(sp, d, built)
    dang, sh_ok, sh_diff, pk = checks.fix1_checks(built, sname, sp.nearest)
    row.update(check_a=a, dangling=dang, shifted_ok=sh_ok, shifted_diff=sh_diff)
    row['honesty'] = honesty(sp, d, built, a)
    row['composition'] = built.composition.text()
    if a['unexplained'] or dang or not sh_ok:
        raise ValueError('%s not written: unexplained %s dangling %s shifted %s' % (name, a['unexplained'], dang[:2], sh_diff[:2]))
    notes = ['M4b combination %s: %s' % (name, sp.why),
             'NO CAPTURE has this combination. Expected image: tools/agxgen/refrast (validated on 236 captured scenes), encoded with the framebuffer codec (fbc.py: solid / raw records)',
             'composition: %s; nearest captured scene for the footprint check: %s' % (row['composition'], sp.nearest),
             'new property interactions: ' + ' | '.join(sp.interplay or ('(round-1 description)',))]
    for k, v in row['legend'].items():
        notes.append('legend %s [%s]: exact-class pixels: %s; edge pixels: %s; classes %s' % (k, v['kind'], ', '.join('%s: %d' % kv for kv in list(v['exact'].items())[:12]) or 'none',
                                                                                          ', '.join('%s: %d' % kv for kv in list(v['edge'].items())[:12]) or 'none', v['classes']))
    notes += ['VERDICT RULE: every EXACT-class pixel must equal the expected image; EDGE pixels are reported only; a BYTE verdict (.exp) can fail at edge subtiles with every pixel right (the GPU writes compressed records)',
              'check (a): %d typed fields differ from the build of %s; properties %s; unexplained 0%s; builder-only groups: %s' % (a['n_fields'], sp.nearest, ', '.join(a['props']),
                                                                                                                         ('; stream-shift groups ' + ', '.join(a['shift'])) if a['shift'] else '',
                                                                                                                         ', '.join(a['builder_only']) or 'none'),
              'fix1 checks: dangling pointers 0, shifted round trip ok, region overlap: none (build.finish_regions)',
              'honesty: footprint source: %s; launches %s; pass-program key with these pipelines: %s' % (row['honesty']['footprint_source'], row['honesty']['launches'], '; '.join(row['honesty']['pass_key_with_pipelines']))]
    if getattr(built, 'ctx_workaround', False):
        notes.append('the trailer of this pass has one slot id per entry (builder issue 1 of M4.md)')
    if note:
        notes.append(note)
    os.makedirs(out_dir, exist_ok=True)
    files = pack.write_set(built, out_dir, sname, post, notes)
    base = os.path.join(out_dir, sname)
    with open(base + '.json', 'w') as f:
        f.write(make.dumps(d))
    files.append(base + '.json')
    rt = built.rt
    for key in sorted(imgs):
        im = imgs[key]
        if key == 'color0' and rt is not None:
            view = M4RUN.rgba_view(rt['format'], im.to_bytes(), im.width, im.height)
            if view is not None:
                M4RUN.rgba_file(base + '.rgba', view, im.width, im.height)
                files.append(base + '.rgba')
            im.to_mask_file(base + '.mask')
            files.append(base + '.mask')
        elif not im.resolved:
            row.setdefault('not_compared', []).append(key)
        else:
            stem = base + '.' + key
            with open(stem + '.bin', 'wb') as f:
                f.write(im.to_bytes())
            im.to_mask_file(stem + '.mask')
            files += [stem + '.bin', stem + '.mask']
            if key.startswith('color'):
                view = M4RUN.rgba_view(rt['format'], im.to_bytes(), im.width, im.height)
                if view is not None:
                    M4RUN.rgba_file(stem + '.rgba', view, im.width, im.height)
                    files.append(stem + '.rgba')
    row['files'] = files
    return row


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', required=True)
    ap.add_argument('--only', default='')
    a = ap.parse_args(argv)
    want = [x for x in a.only.split(',') if x]
    rows = []
    for name, sp in make.SPECS.items():
        if want and not any(name.startswith(w) for w in want):
            continue
        try:
            r = write_spec(name, a.out)
        except Exception as e:
            import traceback
            traceback.print_exc()
            r = dict(name=name, error='%s: %s' % (type(e).__name__, str(e)[:300]), files=[])
        rows.append(r)
        sys.stderr.write('%-44s %s\n' % (name, r.get('error') or 'ok cat %d  %s' % (r['category'], r['composition'][:90])))
    os.makedirs(a.out, exist_ok=True)
    json.dump({r['name']: {k: v for k, v in r.items() if k != 'files'} for r in rows}, open(os.path.join(a.out, 'summary.json'), 'w'), indent=1, default=str)
    print('%d sets written to %s' % (len([r for r in rows if not r.get('error')]), a.out))
    return 0


if __name__ == '__main__':
    sys.exit(main())
