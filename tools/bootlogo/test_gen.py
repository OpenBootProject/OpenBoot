#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Check the generator output: canonical BMPs, pixel exact against an independent resample, wide aspect, and the
checked-in BootLogoData.c is current."""
import io
import re
import sys
import tempfile
from pathlib import Path

from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parent))
import gen_bootlogo_data as g  # noqa: E402


def parse_c(text):
    arrays = re.findall(r"mLogo\d+\[\d+\] = \{(.*?)\};", text, re.S)
    return [bytes(int(v) for v in a.replace("\n", "").split(",") if v.strip()) for a in arrays]


def main():
    with tempfile.TemporaryDirectory() as d:
        out = Path(d) / "x.c"
        g.main(["--out", str(out)])
        text = out.read_text()
        blobs = parse_c(text)
        assert len(blobs) == len(g.SIZES) == 4, len(blobs)
        src = Image.open(g.LOCKUP).convert("RGBA")
        base = Image.new("RGBA", src.size, (0, 0, 0, 255))
        base.alpha_composite(src)
        for blob, (w, h) in zip(blobs, g.SIZES):
            assert w % 4 == 0 and w > h * 2.9, (w, h)             # wide, no row padding
            assert blob[:2] == b"BM" and blob[10] == 54 and blob[28] == 24   # 24 bpp, 54-byte header
            assert int.from_bytes(blob[2:6], "little") == len(blob) == 54 + w * 3 * h
            assert int.from_bytes(blob[30:34], "little") == 0     # BI_RGB
            assert int.from_bytes(blob[22:26], "little", signed=True) == h  # positive: bottom-up
            got = Image.open(io.BytesIO(blob))
            assert got.size == (w, h) and got.mode == "RGB"
            assert got.tobytes() == base.convert("RGB").resize((w, h), Image.LANCZOS).tobytes()
            # the background corner is pure black and the picture has real content (silver, amber)
            assert got.getpixel((0, 0)) == (0, 0, 0)
            assert max(got.getdata(), key=lambda p: p[0] - p[2])[0] > 200
    cur = g.DEFAULT_OUT.read_text()
    with tempfile.TemporaryDirectory() as d:
        o = Path(d) / "z.c"
        g.main(["--out", str(o)])
        assert o.read_text() == cur, "BootLogoData.c is stale: rerun gen_bootlogo_data.py"
    print("test_gen: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
