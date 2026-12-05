#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""scanout2png.py: decode the file `agxlog -P FILE` writes (the primary the panel scans out, DisplayMode 3) to a PNG.

File = struct agxsys_scanout_hdr (80 bytes, little endian, win/gpu/agxkmd/sys/agxsys_ioctl.h) + the raw frame (hdr.total bytes):
  linear      rows of hdr.pitch bytes (B G R X, or R G B A when hdr.format = 1)
  compressed  the data plane (hdr.data_bytes) followed by the tag plane (hdr.tag_bytes): the AGX framebuffer codec, decoded by agxfb.py (the same layout core/agx_fbc.c ports)
The panel's alpha is X (ignored): the PNG is opaque. Exit 0 ok, 1 usage / bad file, 7 the file has no frame.

usage: scanout2png.py IN.bin OUT.png [--info]
"""
import os, struct, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import agxfb

HDR = struct.Struct('<16IQQ')   # 16 ULONG, pid, addr = 80 bytes
MAGIC = 0x31434353
NAMES = ('ok', 'no frame', '2B off', 'gone', 'changed')


def parse(blob):
    """-> (header dict, raw frame bytes); ValueError on a bad file"""
    if len(blob) < HDR.size:
        raise ValueError('file shorter than the header')
    v = HDR.unpack_from(blob)
    keys = ('magic', 'version', 'status', 'seq', 'width', 'height', 'pitch', 'layout', 'format', 'route', 'total', 'offset', 'got', 'data_bytes', 'tag_bytes', 'reserved', 'pid', 'addr')
    h = dict(zip(keys, v))
    if h['magic'] != MAGIC or h['version'] != 1:
        raise ValueError('not a scan-out file (magic %08x version %d)' % (h['magic'], h['version']))
    return h, blob[HDR.size:]


def to_rgba(h, raw):
    """the frame as RGBA8 bytes (alpha 255) and its size"""
    w, ht = h['width'], h['height']
    if h['status'] != 0:
        raise LookupError('no frame in the file: status %s' % (NAMES[h['status']] if h['status'] < len(NAMES) else h['status']))
    if len(raw) < h['total'] or h['got'] != h['total'] or h['offset'] != 0:
        raise ValueError('the file holds %d of %d bytes' % (len(raw), h['total']))
    fmt = 'rgba8' if h['format'] == 1 else 'bgra8'
    if h['layout'] == 1:
        if h['data_bytes'] + h['tag_bytes'] != h['total']:
            raise ValueError('data plane + tag plane != total')
        img, _ = agxfb.decode(raw[:h['total']], w, ht, fmt)
        rows = img
        stride = w * 4
    else:
        rows = raw
        stride = h['pitch']
        if stride < w * 4 or stride * (ht - 1) + w * 4 > len(raw):
            raise ValueError('pitch %d does not fit %dx%d in %d bytes' % (stride, w, ht, len(raw)))
    out = bytearray(w * ht * 4)
    sw = fmt == 'bgra8'
    for y in range(ht):
        row = rows[y * stride:y * stride + w * 4]
        d = bytearray(row)
        if sw:
            d[0::4], d[2::4] = row[2::4], row[0::4]
        d[3::4] = b'\xff' * w
        out[y * w * 4:(y + 1) * w * 4] = d
    return bytes(out), w, ht


def main(argv):
    args = [a for a in argv if a != '--info']
    if len(args) != 2:
        print(__doc__.strip().splitlines()[-1], file=sys.stderr)
        return 1
    try:
        h, raw = parse(open(args[0], 'rb').read())
        if '--info' in argv:
            print(h)
        rgba, w, ht = to_rgba(h, raw)
    except LookupError as e:
        print('scanout2png: %s' % e, file=sys.stderr)
        return 7
    except (ValueError, OSError) as e:
        print('scanout2png: %s' % e, file=sys.stderr)
        return 1
    agxfb.write_png(args[1], rgba, w, ht)
    print('scanout2png: %dx%d %s seq %d route %s -> %s' % (w, ht, 'compressed' if h['layout'] else 'linear', h['seq'], 'boot' if h['route'] else 'slot', args[1]))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
