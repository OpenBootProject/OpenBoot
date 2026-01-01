#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Export the texture corpus of agxfb.py verify for the C decoder harness (tests/agxkmd_host/fbc_corpus.c).

  fbc_export.py --agxcap <dir with agxfb.py + extract_render.py> --table verify-table.txt --out DIR SCENEROOT...

For every (scene, texture) row of the verify table (agxfb.py verify output) with 1 sample it writes, into DIR:
  NAME.bin   storage as the capture holds it (data plane, then the tag plane when compressed)
  NAME.py    agxfb.py's own decode of it (linear image, unknown subtiles filled with agxfb's MARK)
  NAME.ref   the CPU-read reference image, when the capture has one
  NAME.enc   agxfb.py encode() of the py image (solid / raw), textures up to 256x256 only
and one line per texture in DIR/manifest.txt:  NAME w h fmt levels compressed unknown-subtiles
The dumps stay outside the repository (./scratch/...); nothing here is committed."""
import argparse, collections, os, sys


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--agxcap', required=True)
    ap.add_argument('--table', required=True)
    ap.add_argument('--out', required=True)
    ap.add_argument('roots', nargs='+')
    A = ap.parse_args()
    sys.path.insert(0, A.agxcap)
    import agxfb
    os.makedirs(A.out, exist_ok=True)
    scenes = []
    for l in open(A.table).read().split('\n')[1:]:
        f = l.split()
        if len(f) >= 4 and f[0] not in scenes: scenes.append(f[0])
    man = []
    for sc in scenes:
        d = next((os.path.join(r, sc) for r in A.roots if os.path.isdir(os.path.join(r, sc))), None)
        if not d:
            print('no scene dir', sc, file=sys.stderr); continue
        try: tex = agxfb.scene_textures(d)
        except Exception as e:
            print('scene', sc, 'error', e, file=sys.stderr); continue
        for nm, w, h, fmt, smp, gpu, c, lv, comp in tex:
            if smp != 1: continue
            L = agxfb.Layout(w, h, agxfb.FORMATS[fmt][1], smp, lv)
            need = L.data + (L.meta if comp else 0)
            st = c.gread(gpu, need)
            if st is None or len(st) < need: continue
            stats = collections.Counter()
            img, L = agxfb.decode(st, w, h, fmt, smp, stats=stats, levels=lv, compressed=comp)
            name = '%s__%s' % (sc, nm)
            open(os.path.join(A.out, name + '.bin'), 'wb').write(st[:need])
            open(os.path.join(A.out, name + '.py'), 'wb').write(img)
            ref = agxfb.reference(d, nm, fmt)
            if ref is not None: open(os.path.join(A.out, name + '.ref'), 'wb').write(ref)
            if comp and w <= 256 and h <= 256:
                open(os.path.join(A.out, name + '.enc'), 'wb').write(agxfb.encode(img, w, h, fmt))
            man.append('%s %d %d %d %d %d %d' % (name, w, h, fmt, lv, 1 if comp else 0, stats['unknown']))
    open(os.path.join(A.out, 'manifest.txt'), 'w').write('\n'.join(man) + '\n')
    print(len(man), 'textures exported to', A.out)


if __name__ == '__main__':
    main()
