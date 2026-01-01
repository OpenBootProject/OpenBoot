#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Host test of scanout2png.py: a synthetic frame in each layout (linear BGRA8 / RGBA8 with a padded pitch, compressed through agxfb.encode), the file layout agxlog -P writes, the PNG back."""
import os, struct, sys, tempfile, zlib
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import agxfb, scanout2png as S


def image(w, h):  # B G R A bytes, every pixel different at the low bits, solid areas too
    b = bytearray()
    for y in range(h):
        for x in range(w):
            b += bytes([(x * 3) & 255, (y * 5) & 255, ((x ^ y) * 7) & 255, 255]) if (x // 16 + y // 16) % 3 else bytes([10, 20, 30, 255])
    return bytes(b)


def hdr(**k):
    d = dict(magic=S.MAGIC, version=1, status=0, seq=7, width=0, height=0, pitch=0, layout=0, format=0, route=0, total=0, offset=0, got=0, data_bytes=0, tag_bytes=0, reserved=0, pid=5, addr=0x1000)
    d.update(k)
    return S.HDR.pack(*[d[x] for x in ('magic', 'version', 'status', 'seq', 'width', 'height', 'pitch', 'layout', 'format', 'route', 'total', 'offset', 'got', 'data_bytes', 'tag_bytes', 'reserved', 'pid', 'addr')])


def png_pixels(path):
    d = open(path, 'rb').read()
    assert d[:8] == b'\x89PNG\r\n\x1a\n'
    w, h = struct.unpack('>II', d[16:24])
    i, idat = 8, b''
    while i < len(d):
        n = struct.unpack('>I', d[i:i + 4])[0]
        if d[i + 4:i + 8] == b'IDAT':
            idat += d[i + 8:i + 8 + n]
        i += 12 + n
    raw = zlib.decompress(idat)
    return w, h, b''.join(raw[y * (w * 4 + 1) + 1:(y + 1) * (w * 4 + 1)] for y in range(h))


def check(name, blob, want, tmp):
    f = os.path.join(tmp, name + '.bin')
    open(f, 'wb').write(blob)
    out = os.path.join(tmp, name + '.png')
    assert S.main([f, out]) == 0, name
    w, h, px = png_pixels(out)
    assert px == want, name + ': pixels differ'
    print('ok', name, w, h)


def main():
    bgra = image(100, 70)
    rgba = bytearray(bgra)
    rgba[0::4], rgba[2::4] = bgra[2::4], bgra[0::4]
    with tempfile.TemporaryDirectory() as t:
        # linear BGRA8, pitch padded to 448
        pitch, w, h = 448, 100, 70
        raw = b''.join(bgra[y * w * 4:(y + 1) * w * 4] + b'\xaa' * (pitch - w * 4) for y in range(h))[:pitch * (h - 1) + w * 4]
        check('linear', hdr(width=w, height=h, pitch=pitch, total=len(raw), got=len(raw)) + raw, bytes(rgba), t)
        # linear RGBA8 (R G B A stored): the PNG is the stored bytes
        rg = bytes(rgba)
        raw = rg
        check('linear_rgba', hdr(width=w, height=h, pitch=w * 4, format=1, total=len(raw), got=len(raw)) + raw, rg, t)
        # compressed: the codec's own encoder
        for (cw, ch) in ((100, 70), (256, 130)):
            img = image(cw, ch)
            st = agxfb.encode(img, cw, ch, 'bgra8')
            L = agxfb.Layout(cw, ch, 4, 1)
            want = bytearray(img)
            want[0::4], want[2::4] = img[2::4], img[0::4]
            want[3::4] = b'\xff' * (cw * ch)
            check('comp%dx%d' % (cw, ch), hdr(width=cw, height=ch, layout=1, total=len(st), got=len(st), data_bytes=L.data, tag_bytes=L.meta, route=1) + st, bytes(want), t)
        # a file without a frame
        f = os.path.join(t, 'none.bin')
        open(f, 'wb').write(hdr(status=2))
        assert S.main([f, os.path.join(t, 'none.png')]) == 7
        # truncated
        f = os.path.join(t, 'short.bin')
        open(f, 'wb').write(hdr(width=w, height=h, pitch=w * 4, total=w * h * 4, got=w * h * 4) + b'\0' * 100)
        assert S.main([f, os.path.join(t, 'short.png')]) == 1
    print('scanout2png: all ok')


if __name__ == '__main__':
    main()
