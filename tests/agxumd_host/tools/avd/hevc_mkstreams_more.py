#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""hevc_mkstreams_more.py <outdir>: four more libx265 streams for the HEVC translator test (same content generator and encoder wrapper as hevc_mkstreams.py).
b4: 640x360 CTB 64, bframes=4 b-adapt=2; opengop: CRA pictures with RASL, decodable from the first IDR; amp: rect / amp / pmode partitions;
nodbf: deblocking off, no SAO, constrained intra, transform skip, no sign hiding, 5 reference frames."""
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import hevc_mkstreams as M

base = M.base
JOBS = {
    'hevc-b4':      (640, 360, 12, base + ':keyint=60:bframes=4:b-adapt=2:ref=4:weightp=0:weightb=0:no-scenecut=1'),
    'hevc-opengop': (320, 240, 18, base + ':keyint=8:min-keyint=8:open-gop=1:bframes=3:b-adapt=2:ref=3:weightp=0:weightb=0:no-scenecut=1'),
    'hevc-amp':     (320, 240, 8,  base + ':keyint=60:bframes=2:ref=2:rect=1:amp=1:pmode=1:weightp=0:weightb=0:no-scenecut=1'),
    'hevc-nodbf':   (320, 240, 8,  base + ':keyint=60:bframes=2:ref=5:no-deblock=1:no-sao=1:constrained-intra=1:tskip=1:no-signhide=1:weightp=0:weightb=0:no-scenecut=1'),
}
if __name__ == '__main__':
    od = sys.argv[1]; os.makedirs(od, exist_ok=True)
    for name, (w, h, n, prm) in JOBS.items():
        M.enc(os.path.join(od, name + '.hevc'), w, h, n, prm)
        print(name, os.path.getsize(os.path.join(od, name + '.hevc')))
