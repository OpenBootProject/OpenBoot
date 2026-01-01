#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""hevc_mkstreams.py <outdir>: short HEVC Main 8-bit test streams (libx265 via PyAV) for the AVD generator and the hardware jobs.
Synthetic moving content (gradients + moving squares) so that P / B pictures carry real motion. Deterministic (fixed x265 params)."""
import os, sys
import av, numpy as np

def frames(w, h, n, fade=False):
    yy, xx = np.mgrid[0:h, 0:w]
    for k in range(n):
        y = ((xx * 2 + yy + 3 * k) % 256).astype(np.uint8)
        if fade: y = (y.astype(np.int32) * (n + 2 - k) // (n + 2)).astype(np.uint8)
        for (x0, y0, dx, dy, v) in ((10, 20, 3, 1, 230), (100, 60, -2, 2, 30), (200, 100, 4, -1, 128)):
            cx, cy = (x0 + dx * k) % (w - 40), (y0 + dy * k) % (h - 40)
            y[cy:cy + 32, cx:cx + 32] = v
        u = ((xx[::2, ::2] + 2 * k) % 256).astype(np.uint8)
        vv = ((yy[::2, ::2] * 3 + k) % 256).astype(np.uint8)
        f = av.VideoFrame.from_ndarray(np.concatenate([y, u.reshape(-1, w), vv.reshape(-1, w)]), format='yuv420p')
        f.pts = k
        yield f

def enc(path, w, h, n, params, fade=False):
    out = av.open(path, 'w', format='hevc')
    s = out.add_stream('libx265', rate=25)
    s.width, s.height, s.pix_fmt = w, h, 'yuv420p'
    s.options = {'x265-params': params + ':log-level=error'}
    for f in frames(w, h, n, fade):
        for p in s.encode(f): out.mux(p)
    for p in s.encode(None): out.mux(p)
    out.close()

base = 'no-wpp=1:repeat-headers=1:aud=0:info=0:hash=0'
JOBS = {
    'hevc-i3':   (320, 240, 3,  base + ':keyint=1:min-keyint=1:bframes=0'),
    'hevc-p8':   (320, 240, 8,  base + ':keyint=60:bframes=0:ref=3:weightp=0:no-scenecut=1'),
    'hevc-b10':  (320, 240, 10, base + ':keyint=60:bframes=3:b-pyramid=1:ref=3:weightp=0:weightb=0:no-scenecut=1'),
    'hevc-slices': (320, 240, 6, base.replace('no-wpp=1', 'wpp=1') + ':keyint=60:bframes=2:ref=2:slices=3:weightp=0:weightb=0:no-scenecut=1'),
    'hevc-ctb32': (352, 288, 6, base + ':keyint=60:bframes=2:ref=2:ctu=32:weightp=0:weightb=0:no-scenecut=1'),
    'hevc-ctb16-odd': (200, 120, 5, base + ':keyint=60:bframes=1:ref=2:ctu=16:weightp=0:no-scenecut=1:no-sao=1'),
    'hevc-wpp':  (320, 240, 6,  base.replace('no-wpp=1', 'wpp=1') + ':keyint=60:bframes=2:ref=2:weightp=0:weightb=0:no-scenecut=1'),
    'hevc-wp':   (320, 240, 6,  base + ':keyint=60:bframes=2:ref=2:weightp=1:weightb=1:no-scenecut=1'),
    'hevc-fade': (320, 240, 8,  base + ':keyint=60:bframes=2:ref=2:weightp=2:weightb=1:no-scenecut=1'),
}
FADE = {'hevc-fade'}
if __name__ == '__main__':
    od = sys.argv[1]; os.makedirs(od, exist_ok=True)
    for name, (w, h, n, prm) in JOBS.items():
        if len(sys.argv) > 2 and name not in sys.argv[2:]: continue
        enc(os.path.join(od, name + '.hevc'), w, h, n, prm, name in FADE)
        print(name, os.path.getsize(os.path.join(od, name + '.hevc')))
