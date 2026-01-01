# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import pathlib, struct, subprocess, sys, zlib

HERE = pathlib.Path(__file__).resolve().parent
DECODE = HERE.parent.parent / "tools" / "host" / "fbshot_decode.py"

# 3 x 2 pixels in the dbg fbshot format: a literal of two (red 0xf800, green 0x07e0), then a run of four blue 0x001f
RLE = bytes([0x01, 0x00, 0xF8, 0xE0, 0x07, 0x82, 0x1F, 0x00])
RED, GREEN, BLUE = (255, 0, 0), (0, 255, 0), (0, 0, 255)


def run(tmp_path, rle, crc, w=3, h=2):
    src, png = tmp_path / "shot.rle", tmp_path / "shot.png"
    src.write_bytes(rle)
    p = subprocess.run([sys.executable, str(DECODE), str(src), str(w), str(h), hex(crc), str(png)],
                       capture_output=True, text=True)
    return p, png


def read_png(path):
    data = path.read_bytes()
    assert data[:8] == b"\x89PNG\r\n\x1a\n"
    pos, idat, ihdr = 8, b"", None
    while pos < len(data):
        n, kind = struct.unpack(">I4s", data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + n]
        assert struct.unpack(">I", data[pos + 8 + n:pos + 12 + n])[0] == zlib.crc32(kind + body)
        if kind == b"IHDR":
            ihdr = struct.unpack(">IIBBBBB", body)
        elif kind == b"IDAT":
            idat += body
        pos += 12 + n
    return ihdr, zlib.decompress(idat)


def test_decode_writes_the_expanded_pixels_as_png(tmp_path):
    p, png = run(tmp_path, RLE, zlib.crc32(RLE))
    assert p.returncode == 0, p.stderr
    ihdr, raw = read_png(png)
    assert ihdr == (3, 2, 8, 2, 0, 0, 0)  # 3 x 2, 8-bit RGB
    row0 = bytes([0]) + bytes(RED) + bytes(GREEN) + bytes(BLUE)  # filter byte 0, then the row
    row1 = bytes([0]) + bytes(BLUE) * 3
    assert raw == row0 + row1


def test_decode_refuses_a_crc_mismatch(tmp_path):
    p, png = run(tmp_path, RLE, zlib.crc32(RLE) ^ 1)
    assert p.returncode != 0
    assert "crc32" in p.stderr
    assert not png.exists()


def test_decode_refuses_a_stream_of_the_wrong_length(tmp_path):
    short = RLE[:-3]  # the run is gone: 2 of 6 pixels
    p, png = run(tmp_path, short, zlib.crc32(short))
    assert p.returncode != 0
    assert "pixels" in p.stderr
    assert not png.exists()
