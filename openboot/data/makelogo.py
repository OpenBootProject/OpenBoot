#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Generate the OpenBoot stage-1 boot logos (RGBA, opaque black background).

bootlogo_48 / bootlogo_128: the mono-white cat paw (logo-mono-white-1024.png, from the final logo set), square.
bootlogo_lockup_640 / _320: the full lockup (paw + OpenBoot wordmark, dark-theme variant: silver on black with the amber
prompt; lockup-dark-512h.png from the final logo set), 640x212 and 320x106. Composited on black, downscaled with Lanczos.
Deterministic: same inputs, same bytes. Pillow and stdlib only.
"""

from pathlib import Path
from PIL import Image

ROOT = Path(__file__).resolve().parent
SOURCE = ROOT / "logo-mono-white-1024.png"
LOCKUP = ROOT / "lockup-dark-512h.png"
LOCKUP_SIZES = ((640, 212), (320, 106))


def on_black(path):
    src = Image.open(path).convert("RGBA")
    base = Image.new("RGBA", src.size, (0, 0, 0, 255))
    base.alpha_composite(src)
    return base


def make_lockup(w, h):
    return on_black(LOCKUP).resize((w, h), Image.LANCZOS)


def make(size):
    src = Image.open(SOURCE).convert("RGBA")
    base = Image.new("RGBA", src.size, (0, 0, 0, 255))
    base.alpha_composite(src)
    return base.resize((size, size), Image.LANCZOS)


def main():
    for size in (48, 128):
        image = make(size)
        image.save(ROOT / f"bootlogo_{size}.png")
        (ROOT / f"bootlogo_{size}.bin").write_bytes(image.tobytes())
        print(f"bootlogo_{size}: {len(image.tobytes())} RGBA bytes")
    for w, h in LOCKUP_SIZES:
        image = make_lockup(w, h)
        image.save(ROOT / f"bootlogo_lockup_{w}.png")
        (ROOT / f"bootlogo_lockup_{w}.bin").write_bytes(image.tobytes())
        print(f"bootlogo_lockup_{w}: {w}x{h} {len(image.tobytes())} RGBA bytes")


if __name__ == "__main__":
    main()
