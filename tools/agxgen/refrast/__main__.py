# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""python3 -m tools.agxgen.refrast compare <scene>... | --all [--tsv [PATH]] [--maps]
   python3 -m tools.agxgen.refrast render <scene.json | scene name> --out DIR     write <name>.rgba (AGXRGB01) + .mask per 4-byte colour target, and raw .bin of every target
"""
import os
import sys

from . import corpus


def _render(argv):
    import argparse
    from .. import scenedesc
    from . import render
    ap = argparse.ArgumentParser(prog='refrast render')
    ap.add_argument('scene')
    ap.add_argument('--out', required=True)
    a = ap.parse_args(argv)
    path = a.scene if os.path.exists(a.scene) else os.path.join(corpus.SCENE_DIR, a.scene + '.json')
    d = scenedesc.load(path)
    os.makedirs(a.out, exist_ok=True)
    for name, img in render(d).items():
        base = os.path.join(a.out, '%s.%s' % (d.name, name))
        open(base + '.bin', 'wb').write(img.to_bytes())
        img.to_mask_file(base + '.mask')
        if img.kind == 'color' and img.bpp() == 4:
            img.to_rgba8_file(base + '.rgba')
        print(name, img.counts())
    return 0


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if argv and argv[0] == 'compare':
        return corpus.main(argv[1:])
    if argv and argv[0] == 'render':
        return _render(argv[1:])
    print(__doc__)
    return 2


if __name__ == '__main__':
    sys.exit(main())
