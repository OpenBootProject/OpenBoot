# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Tiny drawing kit for OpenBoot UI mockups.

All coordinates are LOGICAL points (1728x1117 canvas); S=2 maps them to the real
3456x2234 panel. Anti-aliasing is done by supersampling masks, so the output has the
same look the on-device renderer (alpha-blended glyph atlas + AA rounded-rect
sprites) is meant to reproduce.
"""
from io import BytesIO
from pathlib import Path
import math

import cairosvg
from PIL import Image, ImageDraw, ImageFilter, ImageFont, ImageChops

S = 2
LW, LH = 1728, 1117
W, H = LW * S, LH * S
FONTS = Path(__file__).resolve().parent / "fonts"

# palette ---------------------------------------------------------------
# values mirror openboot/src/ui_theme.h (tests/ui_host/test_theme.py keeps the two in sync)
BG_TOP = (20, 23, 27)
BG_BOT = (12, 14, 17)
SURF = (27, 31, 37)
SURF2 = (33, 38, 48)
SURF3 = (43, 48, 56)
BORDER = (54, 60, 70)
BORDER_HI = (79, 87, 100)
FG = (242, 244, 247)
FG2 = (211, 216, 224)
MUTED = (154, 163, 175)
DIM = (133, 140, 151)
BRAND = (255, 176, 0)  # wordmark 'Boot' / paw only
ACCENT = (201, 149, 58)  # calm UI accent
ACCENT_HI = (217, 168, 78)
ON_ACCENT = (20, 23, 27)
INFO = (183, 191, 203)
GREEN = (63, 185, 80)
GREEN_HI = (126, 231, 135)
WARN = (240, 125, 52)
RED = (248, 81, 73)
SILVER = INFO
TILE_TOP, TILE_BOT = (47, 52, 60), (28, 32, 38)
TILE_OFF_TOP, TILE_OFF_BOT = (35, 39, 45), (22, 25, 29)

_fcache = {}


def font(name, size):
    key = (name, size)
    if key not in _fcache:
        # BASIC layout = no GPOS kerning: the on-device atlas sums per-glyph advances, so the renders must too.
        _fcache[key] = ImageFont.truetype(str(FONTS / f"{name}.ttf"), round(size * S),
                                          layout_engine=ImageFont.Layout.BASIC)
    return _fcache[key]


# Baked glyph sets (family -> weight -> sizes in logical px). The on-device renderer only has these,
# so the mockups snap to them: renders == device. gen_ui_assets.py bakes exactly this table.
FONT_SIZES = {
    "sans": {"Medium": [11, 12, 13, 14, 16], "SemiBold": [11, 12, 13, 14, 16]},
    "disp": {"SemiBold": [18, 20, 26, 34]},
    "mono": {"Regular": [10, 12], "Medium": [12], "Bold": [12]},
}
FONT_FILES = {"sans": "Inter-{w}", "disp": "InterDisplay-{w}", "mono": "JetBrainsMono-{w}"}


def snap(family, size, weight):
    """Nearest baked size for (family, weight); ties go up. Returns (size, weight)."""
    sizes = FONT_SIZES[family][weight]
    best = min(sizes, key=lambda b: (abs(b - size), -b))
    return best, weight


def _snapped(family, size, weight):
    size, weight = snap(family, size, weight)
    return font(FONT_FILES[family].format(w=weight), size)


def sans(size, w="Medium"):
    return _snapped("sans", size, w)


def disp(size, w="SemiBold"):
    return _snapped("disp", size, w)


def mono(size, w="Regular"):
    return _snapped("mono", size, w)


def px(v):
    return round(v * S)


def rgba(c, a=255):
    return (c[0], c[1], c[2], a if len(c) == 3 else c[3])


# canvas ----------------------------------------------------------------
def canvas():
    im = Image.new("RGB", (W, H))
    top = Image.new("RGB", (1, 2), BG_TOP)
    top.putpixel((0, 1), BG_BOT)
    im = top.resize((W, H), Image.BILINEAR)
    return im


def _mask_rrect(w, h, r, k=4):
    m = Image.new("L", (w * k, h * k), 0)
    ImageDraw.Draw(m).rounded_rectangle((0, 0, w * k - 1, h * k - 1), radius=r * k, fill=255)
    return m.resize((w, h), Image.LANCZOS)


def _paste_color(im, mask, x, y, color, alpha=255):
    if alpha != 255:
        mask = mask.point(lambda v: v * alpha // 255)
    layer = Image.new("RGB", mask.size, color[:3])
    im.paste(layer, (x, y), mask)


def rrect(im, box, r=10, fill=None, outline=None, width=1, alpha=255, grad=None):
    """box in logical coords. grad=(top,bottom) overrides fill."""
    x0, y0, x1, y1 = (px(v) for v in box)
    w, h = x1 - x0, y1 - y0
    rr = px(r)
    outer = _mask_rrect(w, h, rr)
    if grad:
        g = Image.new("RGB", (1, 2), grad[0])
        g.putpixel((0, 1), grad[1])
        g = g.resize((w, h), Image.BILINEAR)
        m = outer if alpha == 255 else outer.point(lambda v: v * alpha // 255)
        im.paste(g, (x0, y0), m)
    elif fill is not None:
        a = alpha if len(fill) == 3 else fill[3]
        _paste_color(im, outer, x0, y0, fill, a)
    if outline is not None:
        bw = max(1, px(width))
        inner = Image.new("L", (w, h), 0)
        inner.paste(_mask_rrect(w - 2 * bw, h - 2 * bw, max(0, rr - bw)), (bw, bw))
        ring = ImageChops.subtract(outer, inner)
        _paste_color(im, ring, x0, y0, outline, alpha)


def shadow(im, box, r=14, blur=18, dy=6, alpha=140, color=(0, 0, 0), spread=0):
    x0, y0, x1, y1 = box
    pad = blur * 3
    bx = (x0 - pad, y0 - pad + dy, x1 + pad, y1 + pad + dy)
    w, h = px(bx[2] - bx[0]), px(bx[3] - bx[1])
    m = Image.new("L", (w, h), 0)
    ImageDraw.Draw(m).rounded_rectangle(
        (px(pad - spread), px(pad - spread), w - px(pad - spread), h - px(pad - spread)),
        radius=px(r + spread), fill=255)
    m = m.filter(ImageFilter.GaussianBlur(px(blur) / 2))
    _paste_color(im, m, px(bx[0]), px(bx[1]), color, alpha)


def glow(im, box, r, color, blur=22, alpha=110, spread=2):
    shadow(im, box, r=r, blur=blur, dy=0, alpha=alpha, color=color, spread=spread)


def line(im, p0, p1, color=BORDER, width=1):
    d = ImageDraw.Draw(im)
    d.line([(px(p0[0]), px(p0[1])), (px(p1[0]), px(p1[1]))], fill=color, width=max(1, px(width)))


def circle(im, cx, cy, r, fill=None, outline=None, width=1, alpha=255):
    rrect(im, (cx - r, cy - r, cx + r, cy + r), r=r, fill=fill, outline=outline, width=width, alpha=alpha)


def text(im, xy, s, f, fill=FG, anchor="la"):
    ImageDraw.Draw(im).text((px(xy[0]), px(xy[1])), s, font=f, fill=fill, anchor=anchor)


def tw(s, f):
    return f.getlength(s) / S


def pill(im, x, y, label, f, fg=FG2, bg=SURF3, h=24, padx=10, outline=None, dot=None):
    """Left-anchored pill, returns right edge."""
    w = tw(label, f) + 2 * padx + (14 if dot else 0)
    rrect(im, (x, y, x + w, y + h), r=h / 2, fill=bg, outline=outline)
    tx = x + padx
    if dot:
        circle(im, x + padx + 3.5, y + h / 2, 3.5, fill=dot)
        tx += 14
    text(im, (tx, y + h / 2 + 0.5), label, f, fg, "lm")
    return x + w


# icons -----------------------------------------------------------------
def svg_icon(svg_inner, size, color, viewbox="0 0 24 24", stroke=None, sw=2, fill_mode=False):
    n = px(size)
    attrs = (f'fill="#fff" stroke="none"' if fill_mode else
             f'fill="none" stroke="#fff" stroke-width="{sw}" stroke-linecap="round" stroke-linejoin="round"')
    svg = f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="{viewbox}" {attrs}>{svg_inner}</svg>'
    raw = cairosvg.svg2png(bytestring=svg.encode(), output_width=n, output_height=n)
    a = Image.open(BytesIO(raw)).convert("RGBA").getchannel("A")
    return a


def put_icon(im, mask, x, y, color, alpha=255):
    _paste_color(im, mask, px(x), px(y), color, alpha)


ICON_DIR = Path(__file__).resolve().parents[1] / "assets"


def _svg_file_icon(fname, size):
    raw = cairosvg.svg2png(url=str(ICON_DIR / fname), output_width=px(size), output_height=px(size))
    return Image.open(BytesIO(raw)).convert("RGBA").getchannel("A")


def paw_icon(size):
    return _svg_file_icon("paw.svg", size)


def wordmark_icon(part, height):
    """The OpenBoot wordmark of the final lockup (outlined paths: 'Open' = Inter Bold, 'Boot' = JetBrains Mono Bold,
    both OFL-1.1), cropped to one shared box; height in logical px, width follows the aspect."""
    raw = cairosvg.svg2png(url=str(ICON_DIR / f"wordmark-{part}.svg"), output_height=px(height))
    return Image.open(BytesIO(raw)).convert("RGBA").getchannel("A")


def gear_svg(teeth=8, r_out=10.5, r_in=8.2, r_hole=3.4):
    pts = []
    n = teeth * 4
    for i in range(n):
        a = 2 * math.pi * i / n - math.pi / n
        r = r_out if (i % 4) in (1, 2) else r_in
        pts.append(f"{12 + r * math.cos(a):.2f},{12 + r * math.sin(a):.2f}")
    return (f'<path fill-rule="evenodd" d="M{" L".join(pts)} Z '
            f'M{12 + r_hole},12 A{r_hole},{r_hole} 0 1 0 {12 - r_hole},12 A{r_hole},{r_hole} 0 1 0 {12 + r_hole},12 Z"/>')


ICONS = {
    "gear": (gear_svg(), True),
    "terminal": ('<polyline points="4 17 10 11 4 5"/><line x1="12" x2="20" y1="19" y2="19"/>', False),
    "check": ('<polyline points="4 12.5 9.5 18 20 6.5"/>', False),
    "chev": ('<polyline points="9 5 16 12 9 19"/>', False),
    "chev-d": ('<polyline points="5 9 12 16 19 9"/>', False),
    "arrow-r": ('<line x1="4" y1="12" x2="19" y2="12"/><polyline points="13 6 19 12 13 18"/>', False),
    "search": ('<circle cx="11" cy="11" r="6.5"/><line x1="16" y1="16" x2="21" y2="21"/>', False),
    "power": ('<path d="M12 3v8"/><path d="M6.5 6.5a8 8 0 1 0 11 0"/>', False),
    "restart": ('<path d="M20 12a8 8 0 1 1-2.6-5.9"/><polyline points="20 4 20 9 15 9"/>', False),
    "usb": ('<circle cx="7" cy="16" r="2.5"/><rect x="15.5" y="14" width="5" height="5"/><path d="M12 4v13"/>'
            '<path d="M12 8h4M12 12l-5 2"/><polygon points="9.5 5 12 1.5 14.5 5" fill="#fff"/>', False),
    "cpu": ('<rect x="6" y="6" width="12" height="12" rx="2"/><rect x="9.5" y="9.5" width="5" height="5"/>'
            '<path d="M9 2v4M15 2v4M9 18v4M15 18v4M2 9h4M2 15h4M18 9h4M18 15h4"/>', False),
    "shield": ('<path d="M12 3l8 3v6c0 5-3.5 8-8 9-4.5-1-8-4-8-9V6z"/>', False),
    "monitor": ('<rect x="3" y="4" width="18" height="12" rx="2"/><path d="M8 20h8M12 16v4"/>', False),
    "keyboard": ('<rect x="2" y="6" width="20" height="12" rx="2"/><path d="M6 10h.01M10 10h.01M14 10h.01M18 10h.01M7 14h10"/>', False),
    "mouse": ('<rect x="6" y="3" width="12" height="18" rx="6"/><path d="M12 3v6"/>', False),
    "memory": ('<rect x="3" y="7" width="18" height="10" rx="1.5"/><path d="M7 11v2M11 11v2M15 11v2M7 17v3M11 17v3M15 17v3"/>', False),
    "disk": ('<ellipse cx="12" cy="6" rx="8" ry="3"/><path d="M4 6v6c0 1.7 3.6 3 8 3s8-1.3 8-3V6"/><path d="M4 12v6c0 1.7 3.6 3 8 3s8-1.3 8-3v-6"/>', False),
    "info": ('<circle cx="12" cy="12" r="9"/><path d="M12 11v6M12 7.5h.01"/>', False),
    "list": ('<path d="M8 6h13M8 12h13M8 18h13M3.5 6h.01M3.5 12h.01M3.5 18h.01"/>', False),
    "sliders": ('<path d="M4 6h10M18 6h2M4 12h4M12 12h8M4 18h12M20 18h0"/><circle cx="16" cy="6" r="2"/><circle cx="10" cy="12" r="2"/><circle cx="18" cy="18" r="2"/>', False),
    "lock": ('<rect x="5" y="11" width="14" height="10" rx="2"/><path d="M8 11V8a4 4 0 0 1 8 0v3"/>', False),
}


def icon(im, name, x, y, size, color, sw=2, alpha=255):
    inner, filled = ICONS[name]
    m = svg_icon(inner, size, color, fill_mode=filled, sw=sw)
    put_icon(im, m, x, y, color, alpha)


def windows_logo(im, cx, cy, size, color):
    g = size * 0.045
    h = size / 2 - g
    for dx in (0, 1):
        for dy in (0, 1):
            x0 = cx - size / 2 + dx * (h + 2 * g)
            y0 = cy - size / 2 + dy * (h + 2 * g)
            rrect(im, (x0, y0, x0 + h, y0 + h), r=size * 0.03, fill=color)


def keycap(im, x, y, label, h=22, f=None, fg=FG2):
    f = f or sans(11.5, "SemiBold")
    w = max(h, tw(label, f) + 14)
    rrect(im, (x, y, x + w, y + h), r=6, fill=SURF3, outline=BORDER_HI)
    text(im, (x + w / 2, y + h / 2 + 0.5), label, f, fg, "mm")
    return x + w


def toggle(im, x, y, on, w=40, h=24):
    rrect(im, (x, y, x + w, y + h), r=h / 2, fill=GREEN if on else SURF3, outline=None if on else BORDER_HI)
    cx = x + (w - h / 2 - 3) if on else x + h / 2 + 3
    circle(im, cx, y + h / 2, h / 2 - 3, fill=(255, 255, 255))


def segmented(im, x, y, items, sel, f=None, h=30, padx=16, minw=0, right=None):
    f = f or sans(13, "Medium")
    widths = [max(minw, tw(s, f) + 2 * padx) for s in items]
    total = sum(widths) + 4
    if right is not None:
        x = right - total
    rrect(im, (x, y, x + total, y + h), r=h / 2 - 1, fill=SURF, outline=BORDER)
    cx = x + 2
    for i, (s, w) in enumerate(zip(items, widths)):
        if i == sel:
            rrect(im, (cx, y + 2, cx + w, y + h - 2), r=h / 2 - 3, fill=SURF3, outline=BORDER_HI)
        text(im, (cx + w / 2, y + h / 2 + 0.5), s, f, FG if i == sel else MUTED, "mm")
        cx += w
    return x + total


def cursor(im, x, y):
    pts = [(0, 0), (0, 17), (4.2, 13.2), (7, 19.5), (9.6, 18.4), (6.8, 12.2), (12.4, 12.2)]
    big = [(px(x + a), px(y + b)) for a, b in pts]
    k = 4
    m = Image.new("L", (W * 1, H * 1), 0)
    layer = Image.new("L", (px(30) * k, px(30) * k), 0)
    ld = ImageDraw.Draw(layer)
    ox, oy = px(3) * k, px(3) * k
    poly = [(ox + px(a) * k, oy + px(b) * k) for a, b in pts]
    ld.polygon(poly, fill=255)
    outline = layer.filter(ImageFilter.MaxFilter(px(1.6) * k // 2 * 2 + 1))
    outline = outline.resize((px(30), px(30)), Image.LANCZOS)
    fillm = layer.resize((px(30), px(30)), Image.LANCZOS)
    shadow_m = outline.filter(ImageFilter.GaussianBlur(px(2)))
    _paste_color(im, shadow_m, px(x - 3), px(y - 3 + 1.5), (0, 0, 0), 120)
    _paste_color(im, outline, px(x - 3), px(y - 3), (0, 0, 0), 255)
    _paste_color(im, fillm, px(x - 3), px(y - 3), (255, 255, 255), 255)


def sheen(im, box, r, alpha=26):
    """Soft top-light: vertical alpha fade clipped to the rounded rect."""
    x0, y0, x1, y1 = (px(v) for v in box)
    w, h = x1 - x0, y1 - y0
    fade = Image.linear_gradient("L").rotate(180).resize((w, h))  # 255 at top -> 0 bottom
    fade = fade.point(lambda v: v * alpha // 255)
    m = ImageChops.multiply(fade, _mask_rrect(w, h, px(r)))
    _paste_color(im, m, x0, y0, (255, 255, 255))
