#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""OpenBoot UI mockups (design renders, NOT device code).

Usage: python tools/ui/mock.py [outdir]   -> 01-init.png ... 05-settings.png, overview.png
Content is placeholder data shaped like what the device would really show.
"""
import sys
from pathlib import Path
from PIL import Image
from uikit import *
import fixtures as F

C = {"green": GREEN, "warn": WARN, "red": RED, "info": INFO, "dim": DIM, "muted": MUTED}

OUT = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parent / "renders"
TOP_H, BOT_H = 60, 52
CX = LW / 2

TABS = [("Boot", "power", "F1"), ("Logs", "list", "F2"), ("System", "cpu", "F3"), ("Settings", "sliders", "F4")]


# ---------------------------------------------------------------- chrome
def chrome(im, active=None, uptime="00:42.7", hints=None, build=True):
    # top bar
    line(im, (0, TOP_H), (LW, TOP_H), BORDER, 1)
    m = paw_icon(22)
    put_icon(im, m, 28, 19, FG)
    wo = wordmark_icon("open", 22)
    put_icon(im, wo, 62, 19, FG2)
    put_icon(im, wordmark_icon("boot", 22), 62, 19, BRAND)
    pill(im, 190, 19, "M5 Pro · T6050", sans(11.5), MUTED, SURF, h=22, outline=BORDER)

    tw_, th = 134, 36
    # the camera housing ("notch") sits top centre: the tab strip is split in two pills around a 280 pt gap
    gap, total = 280, tw_ * 2 + 8
    for x0 in (CX - gap / 2 - total, CX + gap / 2):
        rrect(im, (x0, 12, x0 + total, 12 + th + 8), r=(th + 8) / 2, fill=SURF, outline=BORDER)
    for i, (name, ic, fk) in enumerate(TABS):
        bx = (CX - gap / 2 - total + 4 + i * tw_) if i < 2 else (CX + gap / 2 + 4 + (i - 2) * tw_)
        on = (active == i)
        if on:
            rrect(im, (bx, 16, bx + tw_, 16 + th), r=th / 2, fill=SURF3, outline=BORDER_HI)
        col = FG if on else (MUTED if active is not None else DIM)
        icon(im, ic, bx + 16, 16 + th / 2 - 8, 16, col, sw=2)
        text(im, (bx + 40, 16 + th / 2 + 0.5), name, sans(13.5, "SemiBold" if on else "Medium"), col, "lm")
        text(im, (bx + tw_ - 12, 16 + th / 2 + 0.5), fk, mono(9.5), DIM, "rm")

    # right: live status dots + uptime
    x = LW - 28
    text(im, (x, 30.5), f"T+{uptime}", mono(12), MUTED, "rm")
    x -= tw(f"T+{uptime}", mono(12)) + 22
    for label, col in (("Input", WARN), ("USB", GREEN), ("SPTM", GREEN)):
        f = sans(12)
        text(im, (x, 30.5), label, f, MUTED, "rm")
        x -= tw(label, f) + 12
        circle(im, x, 30.5, 3.5, fill=col)
        x -= 18

    # bottom bar
    y = LH - BOT_H
    line(im, (0, y), (LW, y), BORDER, 1)
    hints = hints or [("←", "→", "Select"), ("⏎", None, "Open"), ("F1–F4", None, "Pages"), ("Esc", None, "Back")]
    x = 28
    for a, b, label in hints:
        x = keycap(im, x, y + 15, a) + (4 if b else 0)
        if b:
            x = keycap(im, x, y + 15, b)
        text(im, (x + 8, y + 26.5), label, sans(12.5), MUTED, "lm")
        x += 8 + tw(label, sans(12.5)) + 22
    if build:
        s = "v2.0.0-54-g51b747dc   slidefix2   e02f2be1"
        text(im, (LW - 28, y + 26.5), s, mono(11.5), DIM, "rm")


def panel(im, box, r=14, fill=SURF, outline=BORDER, sh=True):
    if sh:
        shadow(im, box, r=r, blur=14, dy=5, alpha=90)
    rrect(im, box, r=r, fill=fill, outline=outline)


def card_header(im, box, title, ic, state=None, state_col=GREEN):
    x0, y0, x1, y1 = box
    icon(im, ic, x0 + 20, y0 + 18, 18, MUTED, sw=1.8)
    text(im, (x0 + 46, y0 + 27), title, sans(14, "SemiBold"), FG, "lm")
    if state:
        f = sans(11.5, "SemiBold")
        w = tw(state, f) + 28
        rrect(im, (x1 - 20 - w, y0 + 15, x1 - 20, y0 + 39), r=12, fill=state_col, alpha=34)
        circle(im, x1 - 20 - w + 12, y0 + 27, 3.2, fill=state_col)
        text(im, (x1 - 20 - w + 21, y0 + 27.5), state, f, state_col, "lm")
    line(im, (x0 + 1, y0 + 50), (x1 - 1, y0 + 50), BORDER, 1)
    return y0 + 66


def kv(im, x, y, k, v, w, vcol=FG2, mono_v=False, kw=None):
    text(im, (x, y), k, sans(12.5), MUTED, "lm")
    f = mono(12.5) if mono_v else sans(13, "Medium")
    text(im, (x + w, y), v, f, vcol, "rm")


# ---------------------------------------------------------------- 01 init
def screen_init():
    im = canvas()
    chrome(im, None, uptime="00:00.9", hints=[("Esc", None, "Skip animation")])
    colx0, colx1 = CX - 400, CX + 400
    m = paw_icon(60)
    put_icon(im, m, CX - 30, 112, FG)
    text(im, (CX, 214), "Starting OpenBoot", disp(34), FG, "mm")
    text(im, (CX, 250), "Preparing the hardware under SPTM. This takes a few seconds.", sans(14), MUTED, "mm")

    stages = F.STAGES
    y0 = 300
    panel(im, (colx0, y0, colx1, y0 + len(stages) * 50 + 24))
    for i, (name, detail, st, dt) in enumerate(stages):
        y = y0 + 12 + i * 50
        if i:
            line(im, (colx0 + 22, y), (colx1 - 22, y), BORDER, 1)
        cy = y + 25
        if st == "ok":
            circle(im, colx0 + 40, cy, 11, fill=GREEN, alpha=40)
            icon(im, "check", colx0 + 32, cy - 8, 16, GREEN_HI, sw=2.6)
        elif st == "run":
            circle(im, colx0 + 40, cy, 11, outline=BORDER_HI, width=2.2)
            # spinner arc
            from PIL import ImageDraw
            arc = Image.new("L", (px(24) * 4, px(24) * 4), 0)
            ImageDraw.Draw(arc).arc((px(2) * 4, px(2) * 4, px(22) * 4, px(22) * 4), -90, 40, fill=255, width=px(2.4) * 4)
            arc = arc.resize((px(24), px(24)), Image.LANCZOS)
            _paste = __import__("uikit")._paste_color
            _paste(im, arc, px(colx0 + 28), px(cy - 12), ACCENT_HI)
        else:
            circle(im, colx0 + 40, cy, 11, outline=BORDER, width=1.6)
        text(im, (colx0 + 68, cy - 0.5), name, sans(15, "Medium"), FG if st != "wait" else DIM, "lm")
        text(im, (colx1 - 120, cy), detail, mono(12), MUTED if st != "wait" else DIM, "rm")
        text(im, (colx1 - 24, cy), dt, mono(12), DIM, "rm")

    # overall progress
    py = y0 + len(stages) * 50 + 52
    text(im, (colx0, py), "5 of 8 steps", sans(12.5), MUTED, "lm")
    text(im, (colx1, py), "Press Tab for the full log", sans(12.5), MUTED, "rm")
    rrect(im, (colx0, py + 16, colx1, py + 22), r=3, fill=SURF3)
    rrect(im, (colx0, py + 16, colx0 + 800 * 5 / 8 + 12, py + 22), r=3, fill=ACCENT)
    # live log tail
    ty = py + 50
    panel(im, (colx0, ty, colx1, ty + 112), sh=False)
    tail = F.INIT_TAIL
    for i, (t, lv, src, msg) in enumerate(tail):
        yy = ty + 24 + i * 28
        text(im, (colx0 + 20, yy), t, mono(11.5), DIM, "lm")
        text(im, (colx0 + 100, yy), lv, mono(11.5, "Medium"), INFO, "lm")
        text(im, (colx0 + 150, yy), src, mono(11.5, "Medium"), MUTED, "lm")
        text(im, (colx0 + 210, yy), msg, mono(11.5), FG2, "lm")
    return im


# ---------------------------------------------------------------- 02 boot
def volume_tile(im, x, y, size, kind, selected, disabled=False):
    box = (x, y, x + size, y + size)
    if selected:
        glow(im, box, 40, ACCENT, blur=30, alpha=60, spread=6)
    shadow(im, box, r=40, blur=22, dy=10, alpha=150)
    grad = (TILE_TOP, TILE_BOT) if not disabled else (TILE_OFF_TOP, TILE_OFF_BOT)
    rrect(im, box, r=40, grad=grad)
    rrect(im, box, r=40, outline=ACCENT_HI if selected else BORDER_HI, width=3 if selected else 1.2)
    # top sheen
    sheen(im, (x + 1, y + 1, x + size - 1, y + size - 1), 39, alpha=34)
    cx, cy = x + size / 2, y + size / 2
    col = FG if not disabled else DIM
    if kind == "mac":
        put_icon(im, paw_icon(84), cx - 42, cy - 46, col)
    elif kind == "win":
        windows_logo(im, cx, cy, 78, FG2 if not disabled else DIM)
    elif kind == "debug":
        icon(im, "terminal", cx - 40, cy - 40, 80, GREEN_HI, sw=1.7)
    elif kind == "gear":
        icon(im, "gear", cx - 42, cy - 42, 84, FG2)


def screen_boot():
    im = canvas()
    chrome(im, 0, hints=[("←", "→", "Select"), ("⏎", None, "Boot"), ("Space", None, "Cancel auto-boot"),
                         ("Tab", None, "Next page"), ("O", None, "Options")])
    text(im, (CX, 110), "Choose an operating system", disp(26), FG, "mm")
    text(im, (CX, 142), "MacBook Pro 16″ · Mac17,8 · 3 entries found on 2 volumes", sans(13.5), MUTED, "mm")

    size, gap = 176, 56
    items = F.BOOT_ITEMS
    total = len(items) * size + (len(items) - 1) * gap
    x0 = CX - total / 2
    y = 186
    sel = 1
    for i, (k, name, sub) in enumerate(items):
        x = x0 + i * (size + gap)
        volume_tile(im, x, y, size, k, i == sel)
        text(im, (x + size / 2, y + size + 28), name, sans(16, "SemiBold"), FG if i == sel else FG2, "mm")
        text(im, (x + size / 2, y + size + 50), sub, sans(12), MUTED, "mm")
        if i == sel:
            ax, ay = x + size / 2, y + size + 92
            circle(im, ax, ay, 19, fill=ACCENT, outline=ACCENT_HI, width=1)
            icon(im, "arrow-r", ax - 10, ay - 10, 20, ON_ACCENT, sw=2.4)

    # detail panel
    dx0, dx1, dy0, dy1 = CX - 560, CX + 560, 536, 716
    panel(im, (dx0, dy0, dx1, dy1))
    windows_logo(im, dx0 + 44, dy0 + 40, 26, FG2)
    text(im, (dx0 + 70, dy0 + 40), "Windows 11 ARM64", disp(20), FG, "lm")
    pill(im, dx0 + 70 + tw("Windows 11 ARM64", disp(20)) + 14, dy0 + 29, "Preview", sans(11.5, "SemiBold"), WARN,
         (60, 48, 20), h=22, dot=WARN)
    rows = F.BOOT_DETAIL
    for i, (k, v) in enumerate(rows):
        yy = dy0 + 84 + i * 24
        text(im, (dx0 + 28, yy), k, sans(12.5), MUTED, "lm")
        text(im, (dx0 + 118, yy), v, mono(12.5), FG2, "lm")
    # right side: button + countdown
    bx0, bx1 = dx1 - 372, dx1 - 28
    rrect(im, (bx0, dy0 + 28, bx1, dy0 + 76), r=12, fill=ACCENT, outline=ACCENT_HI)
    text(im, (bx0 + 24, dy0 + 52.5), "Boot Windows 11", sans(15.5, "SemiBold"), ON_ACCENT, "lm")
    keycap(im, bx1 - 56, dy0 + 40, "⏎", h=24, fg=ON_ACCENT)
    text(im, (bx0, dy0 + 106), "Auto-boot in 8 s", sans(13, "Medium"), FG2, "lm")
    text(im, (bx1, dy0 + 106), "Space to cancel", sans(12), MUTED, "rm")
    rrect(im, (bx0, dy0 + 120, bx1, dy0 + 126), r=3, fill=SURF3)
    rrect(im, (bx0, dy0 + 120, bx0 + (bx1 - bx0) * 0.2, dy0 + 126), r=3, fill=ACCENT)
    text(im, (bx0, dy0 + 152), "Last boot: Windows 11 · yesterday 21:14 · OK", sans(12), DIM, "lm")

    # status rail
    ry0, rh = 740, 96
    tiles = [(a, b, c, C[d], e) for a, b, c, d, e in F.BOOT_TILES]
    n = len(tiles)
    gapx = 14
    tw_all = 1120
    tile_w = (tw_all - gapx * (n - 1)) / n
    for i, (lab, val, sub, col, ic) in enumerate(tiles):
        tx0 = CX - tw_all / 2 + i * (tile_w + gapx)
        panel(im, (tx0, ry0, tx0 + tile_w, ry0 + rh), r=12, sh=False)
        icon(im, ic, tx0 + 16, ry0 + 15, 16, MUTED, sw=1.8)
        text(im, (tx0 + 40, ry0 + 23), lab, sans(12, "Medium"), MUTED, "lm")
        circle(im, tx0 + tile_w - 20, ry0 + 23, 4, fill=col)
        text(im, (tx0 + 16, ry0 + 52), val, disp(19), FG, "lm")
        text(im, (tx0 + 16, ry0 + 76), sub, sans(11.5), MUTED, "lm")

    # recent events
    ey0 = ry0 + rh + 20
    panel(im, (CX - 560, ey0, CX + 560, ey0 + 134), r=12, sh=False)
    text(im, (CX - 540, ey0 + 24), "Latest events", sans(13, "SemiBold"), FG2, "lm")
    x = CX + 540
    keycap(im, x - 30, ey0 + 12, "F2")
    text(im, (x - 40, ey0 + 24), "Open Logs", sans(12), MUTED, "rm")
    ev = [(a, b, c, d, C[e]) for a, b, c, d, e in F.BOOT_EVENTS]
    for i, (t, lv, src, msg, col) in enumerate(ev):
        yy = ey0 + 52 + i * 26
        text(im, (CX - 540, yy), t, mono(11.5), DIM, "lm")
        text(im, (CX - 470, yy), lv, mono(11.5, "Medium"), col, "lm")
        text(im, (CX - 418, yy), src, mono(11.5, "Medium"), MUTED, "lm")
        text(im, (CX - 360, yy), msg, mono(11.5), FG2, "lm")
    return im


# ---------------------------------------------------------------- 03 logs
LOGS = F.LOGS
LEVEL_COL = {"INFO": INFO, "WARN": WARN, "ERROR": RED, "DEBUG": DIM}


def checkbox(im, x, y, on, col=ACCENT):
    if on:
        rrect(im, (x, y, x + 18, y + 18), r=5, fill=col)
        icon(im, "check", x + 2.5, y + 2.5, 13, ON_ACCENT if col in (ACCENT, WARN) else (255, 255, 255), sw=3)
    else:
        rrect(im, (x, y, x + 18, y + 18), r=5, fill=SURF, outline=BORDER_HI)


def screen_logs():
    im = canvas()
    chrome(im, 1, hints=[("↑", "↓", "Scroll"), ("PgUp", "PgDn", "Page"), ("End", None, "Follow"),
                         ("/", None, "Search"), ("L", None, "Level filter"), ("Esc", None, "Back")])
    text(im, (28, 100), "Logs", disp(26), FG, "lm")
    text(im, (28 + tw("Logs", disp(26)) + 16, 102), f"{len(LOGS)} lines · ring buffer 64 KiB · 0 dropped", sans(13), MUTED, "lm")
    # search & toggles
    rrect(im, (1100, 80, 1368, 118), r=10, fill=SURF, outline=BORDER)
    icon(im, "search", 1114, 90, 17, MUTED, sw=1.8)
    text(im, (1140, 99.5), "Filter text…", sans(13.5), DIM, "lm")
    keycap(im, 1338, 90, "/", h=20)
    text(im, (1090, 99.5), "Follow", sans(13, "Medium"), FG2, "rm")
    toggle(im, 1002, 87, True)

    px0, px1, py0, py1 = 28, 1368, 140, 1040
    panel(im, (px0, py0, px1, py1))
    # column heads
    hy = py0 + 22
    for x, s in ((px0 + 22, "TIME"), (px0 + 128, "LEVEL"), (px0 + 214, "SOURCE"), (px0 + 304, "MESSAGE")):
        text(im, (x, hy), s, sans(10.5, "SemiBold"), DIM, "lm")
    line(im, (px0 + 1, py0 + 42), (px1 - 1, py0 + 42), BORDER, 1)
    y = py0 + 54
    lh = 21.6
    nrows = 39
    sel = 14
    for i, (t, lv, src, msg) in enumerate(LOGS[:nrows]):
        yy = y + i * lh
        if lv in ("WARN", "ERROR"):
            rrect(im, (px0 + 8, yy - lh / 2 + 1, px1 - 28, yy + lh / 2 - 1), r=5, fill=LEVEL_COL[lv], alpha=20)
        if i == sel:
            rrect(im, (px0 + 8, yy - lh / 2 + 1, px1 - 28, yy + lh / 2 - 1), r=5, fill=ACCENT, alpha=17)
            rrect(im, (px0 + 8, yy - lh / 2 + 3, px0 + 11, yy + lh / 2 - 3), r=1.5, fill=ACCENT_HI)
        c = DIM if lv == "DEBUG" else FG2
        text(im, (px0 + 22, yy), t, mono(12), DIM, "lm")
        text(im, (px0 + 128, yy), lv, mono(11.5, "Bold"), LEVEL_COL[lv], "lm")
        text(im, (px0 + 214, yy), src, mono(12, "Medium"), MUTED, "lm")
        text(im, (px0 + 304, yy), msg, mono(12), c, "lm")
    # scrollbar: track + marks for warnings/errors; a thumb only exists when the list does not fit
    sx = px1 - 18
    rrect(im, (sx, py0 + 54, sx + 6, py1 - 14), r=3, fill=SURF2)
    span = max(len(LOGS), nrows)
    sh = py1 - 14 - (py0 + 54)
    for k, (t, lv, src, msg) in enumerate(LOGS):
        if lv in ("WARN", "ERROR"):
            my = py0 + 54 + sh * k / span
            rrect(im, (sx - 3, my, sx + 9, my + 2), r=1, fill=LEVEL_COL[lv])

    # sidebar
    sx0, sx1 = 1384, 1700
    panel(im, (sx0, py0, sx1, py1))
    text(im, (sx0 + 22, py0 + 26), "Levels", sans(13, "SemiBold"), FG, "lm")
    lvl_count = {"Error": sum(1 for r in LOGS if r[1] == "ERROR"), "Warning": sum(1 for r in LOGS if r[1] == "WARN"),
                 "Info": sum(1 for r in LOGS if r[1] == "INFO"), "Debug": sum(1 for r in LOGS if r[1] == "DEBUG")}
    lv_rows = [(a, str(lvl_count[a]), C[c], d) for a, b, c, d in F.LEVEL_ROWS]
    for i, (nm, cnt, col, on) in enumerate(lv_rows):
        yy = py0 + 62 + i * 34
        checkbox(im, sx0 + 22, yy - 9, on, col if on else ACCENT)
        circle(im, sx0 + 58, yy, 4, fill=col)
        text(im, (sx0 + 72, yy), nm, sans(13.5), FG2 if on else MUTED, "lm")
        text(im, (sx1 - 22, yy), cnt, mono(12.5), MUTED, "rm")
    line(im, (sx0 + 1, py0 + 214), (sx1 - 1, py0 + 214), BORDER, 1)
    text(im, (sx0 + 22, py0 + 242), "Sources", sans(13, "SemiBold"), FG, "lm")
    order, cnt = [], {}
    for _t, _lv, src_, _m in LOGS:
        if src_ not in cnt and len(order) < 10:
            order.append(src_)
            cnt[src_] = 0
        if src_ in cnt:
            cnt[src_] += 1
    srcs = [(n, cnt[n]) for n in order]
    for i, (nm, cnt) in enumerate(srcs):
        yy = py0 + 278 + i * 31
        checkbox(im, sx0 + 22, yy - 9, True)
        text(im, (sx0 + 58, yy), nm, mono(13, "Medium"), FG2, "lm")
        text(im, (sx1 - 22, yy), str(cnt), mono(12.5), MUTED, "rm")
    line(im, (sx0 + 1, py0 + 606), (sx1 - 1, py0 + 606), BORDER, 1)
    text(im, (sx0 + 22, py0 + 634), "Mirror to host", sans(13, "SemiBold"), FG, "lm")
    circle(im, sx0 + 28, py0 + 672, 4.5, fill=GREEN)
    text(im, (sx0 + 42, py0 + 672), "M1 debugger attached", sans(13), FG2, "lm")
    text(im, (sx0 + 22, py0 + 698), "Streaming new lines as they arrive", sans(12), MUTED, "lm")
    rrect(im, (sx0 + 22, py0 + 730, sx1 - 22, py0 + 764), r=9, fill=SURF3, outline=BORDER_HI)
    text(im, ((sx0 + sx1) / 2, py0 + 747.5), "Clear buffer", sans(13, "Medium"), FG2, "mm")
    rrect(im, (sx0 + 22, py0 + 776, sx1 - 22, py0 + 810), r=9, fill=SURF3, outline=BORDER_HI)
    text(im, ((sx0 + sx1) / 2, py0 + 793.5), "Pause (freeze view)", sans(13, "Medium"), FG2, "mm")
    return im


# ---------------------------------------------------------------- 04 system
SYS_COL = {"fg": FG2, "green": GREEN_HI, "warn": WARN, "muted": MUTED, "dim": DIM, "info": INFO,
           "accent": ACCENT, "surf3": SURF3}
SYS_DOT = {"green": GREEN, "warn": WARN, "dim": DIM}


def screen_system():
    im = canvas()
    chrome(im, 2, hints=[("R", None, "Refresh"), ("Esc", None, "Back")])
    text(im, (28, 100), "System", disp(26), FG, "lm")
    text(im, (28 + tw("System", disp(26)) + 16, 102), "Live hardware and firmware state · refreshed every 1 s", sans(13), MUTED,
         "lm")
    gx0, gx1, gy0 = 28, 1700, 140
    gap = 18
    cw = (gx1 - gx0 - 2 * gap) / 3
    chh = 292
    for idx, c_ in enumerate(F.SYS_CARDS):
        r, c = divmod(idx, 3)
        b = (gx0 + c * (cw + gap), gy0 + r * (chh + gap), gx0 + c * (cw + gap) + cw, gy0 + r * (chh + gap) + chh)
        panel(im, b)
        y = card_header(im, b, c_["title"], c_["icon"], c_["state"] or None, SYS_DOT[c_["col"]])
        x, xr = b[0] + 22, b[2] - 22
        w = xr - x
        if c_["kind"] == "kv":
            for i, row in enumerate(c_["rows"]):
                kv(im, x, y + 8 + i * 34, row[0], row[1], w, vcol=SYS_COL[row[2]], mono_v=len(row) > 3)
        elif c_["kind"] == "cpu":
            for cl in range(3):
                yy = y + 6 + cl * 62
                text(im, (x, yy + 6), f"Cluster {cl}", sans(11.5), MUTED, "lm")
                for k in range(6):
                    cid = cl * 6 + k
                    bx = x + k * (w / 6)
                    cw_ = w / 6 - 8
                    fill = ACCENT if cid == 0 else GREEN
                    rrect(im, (bx, yy + 20, bx + cw_, yy + 52), r=8, fill=fill, alpha=24, outline=fill)
                    text(im, (bx + cw_ / 2, yy + 36.5), "CPU0" if cid == 0 else f"{cid}", mono(12, "Medium"),
                         ACCENT_HI if cid == 0 else GREEN_HI, "mm")
            text(im, (x, y + 202), c_["note"], sans(12), MUTED, "lm")
        elif c_["kind"] == "mem":
            rrect(im, (x, y + 8, xr, y + 34), r=7, fill=SURF3)
            bx = x
            for (nm, pct, colname), frac in zip(c_["rows"], c_["fractions"]):
                ww = max(4, w * frac / 100)
                rrect(im, (bx, y + 8, bx + ww, y + 34), r=3, fill=SYS_COL[colname])
                bx += ww + 2
            for i, (nm, pct, colname) in enumerate(c_["rows"]):
                yy = y + 62 + i * 28
                circle(im, x + 6, yy, 4.5, fill=SYS_COL[colname])
                text(im, (x + 20, yy), nm, sans(13), FG2, "lm")
                text(im, (xr, yy), pct, mono(12.5), MUTED, "rm")
        else:  # input
            for i, (k, v, colname) in enumerate(c_["rows"]):
                yy = y + 8 + i * 38
                circle(im, x + 5, yy, 4, fill=SYS_DOT[colname])
                text(im, (x + 20, yy), k, sans(13), FG2, "lm")
                text(im, (xr, yy), v, sans(12.5, "Medium"), SYS_DOT[colname] if colname != "dim" else MUTED, "rm")
    return im


# ---------------------------------------------------------------- 05 settings
LIVE = {"Log level", "Show timestamps in Logs"}


def row(im, x0, x1, y, h, label, desc, focus=False, disabled=False):
    if focus:
        rrect(im, (x0 + 6, y + 4, x1 - 6, y + h - 4), r=12, fill=ACCENT, alpha=11)
        rrect(im, (x0 + 6, y + 4, x1 - 6, y + h - 4), r=12, outline=ACCENT_HI, width=1.6)
    text(im, (x0 + 28, y + h / 2 - 9), label, sans(14.5, "Medium"), FG if not disabled else DIM, "lm")
    if label in LIVE:
        pill(im, x0 + 28 + tw(label, sans(14.5, "Medium")) + 12, y + h / 2 - 20, "live", sans(10.5, "SemiBold"), GREEN_HI,
             (24, 52, 32), h=18, padx=8, dot=GREEN)
    text(im, (x0 + 28, y + h / 2 + 13), desc, sans(12), MUTED if not disabled else DIM, "lm")


def screen_settings():
    im = canvas()
    chrome(im, 3, hints=[("↑", "↓", "Move"), ("←", "→", "Change"), ("⏎", None, "Edit"), ("Tab", None, "Category"),
                         ("S", None, "Save"), ("Esc", None, "Back")])
    text(im, (28, 100), "Settings", disp(26), FG, "lm")
    # category list
    cx0, cx1, cy0, cy1 = 28, 288, 140, 1040
    panel(im, (cx0, cy0, cx1, cy1))
    cats = [("General", "info"), ("Boot", "power"), ("Display", "monitor"), ("Input", "keyboard"), ("USB & debug", "usb"),
            ("Advanced", "sliders")]
    for i, (nm, ic) in enumerate(cats):
        yy = cy0 + 16 + i * 48
        on = nm == "Boot"
        if on:
            rrect(im, (cx0 + 10, yy, cx1 - 10, yy + 40), r=10, fill=SURF3, outline=BORDER_HI)
            rrect(im, (cx0 + 10, yy + 9, cx0 + 13, yy + 31), r=1.5, fill=ACCENT_HI)
        icon(im, ic, cx0 + 28, yy + 11, 18, FG if on else MUTED, sw=1.8)
        text(im, (cx0 + 58, yy + 20.5), nm, sans(14, "SemiBold" if on else "Medium"), FG if on else FG2, "lm")
    text(im, (cx0 + 22, cy1 - 70), "Changes apply on next boot", sans(11.5), DIM, "lm")
    text(im, (cx0 + 22, cy1 - 48), "unless marked live", sans(11.5), DIM, "lm")

    # content
    x0, x1, y0, y1 = 312, 1700, 140, 1040
    panel(im, (x0, y0, x1, y1))
    text(im, (x0 + 28, y0 + 38), "Boot", disp(20), FG, "lm")
    text(im, (x0 + 28, y0 + 64), "What OpenBoot starts and how", sans(13), MUTED, "lm")
    line(im, (x0 + 1, y0 + 88), (x1 - 1, y0 + 88), BORDER, 1)

    def right(xr, y, h):
        return xr - 28, y + h / 2

    y = y0 + 100
    text(im, (x0 + 28, y + 14), "STARTUP", sans(10.5, "SemiBold"), DIM, "lm")
    y += 30
    rh = 68
    # Default OS (dropdown)
    row(im, x0, x1, y, rh, "Default operating system", "Booted automatically when the timer ends")
    dx1 = x1 - 28
    rrect(im, (dx1 - 300, y + 16, dx1, y + 52), r=10, fill=SURF2, outline=BORDER_HI)
    windows_logo(im, dx1 - 278, y + 34, 15, FG2)
    text(im, (dx1 - 262, y + 34.5), "Windows 11 ARM64", sans(13.5, "Medium"), FG, "lm")
    icon(im, "chev-d", dx1 - 30, y + 26, 14, MUTED, sw=2)
    y += rh
    # timeout
    row(im, x0, x1, y, rh, "Auto-boot timeout", "Press Space on the picker to cancel", focus=True)
    segmented(im, 0, y + 17, ["Off", "5 s", "10 s", "30 s"], 2, minw=52, right=dx1)
    y += rh
    row(im, x0, x1, y, rh, "Remember last choice", "Preselect what you booted last time")
    toggle(im, dx1 - 40, y + 22, True)
    y += rh
    row(im, x0, x1, y, rh, "Hold-key override  (D · W · O)", "Hold D / W / O while booting to pick that entry")
    toggle(im, dx1 - 40, y + 22, True)
    y += rh + 18
    text(im, (x0 + 28, y + 14), "DEBUG & CONNECTIVITY", sans(10.5, "SemiBold"), DIM, "lm")
    y += 30
    usb_y = y
    row(im, x0, x1, y, rh, "USB mode on next boot", "Debug = M1 lldb · Host = installer media · OS = hand over")
    segmented(im, 0, y + 17, ["Debug", "Host", "OS"], 0, minw=70, right=dx1)
    y += rh
    row(im, x0, x1, y, rh, "Log level", "Applies immediately")
    segmented(im, 0, y + 17, ["Error", "Warn", "Info", "Debug"], 2, minw=60, right=dx1)
    y += rh
    row(im, x0, x1, y, rh, "Show timestamps in Logs", "Relative to boot")
    toggle(im, dx1 - 40, y + 22, True)
    y += rh
    row(im, x0, x1, y, rh, "Windows boot options", "Passed to the loader as a command line")
    rrect(im, (dx1 - 420, y + 16, dx1, y + 52), r=10, fill=SURF2, outline=BORDER)
    text(im, (dx1 - 404, y + 34.5), "debug=1 earlycon=on", mono(12.5), FG2, "lm")
    keycap(im, dx1 - 50, y + 22, "⏎", h=24)
    y += rh + 20
    # buttons
    rrect(im, (x1 - 28 - 190 - 12 - 130, y1 - 62, x1 - 28 - 190 - 12, y1 - 20), r=11, fill=SURF3, outline=BORDER_HI)
    text(im, (x1 - 28 - 190 - 12 - 65, y1 - 41), "Reset", sans(14, "Medium"), FG2, "mm")
    rrect(im, (x1 - 28 - 190, y1 - 62, x1 - 28, y1 - 20), r=11, fill=ACCENT, outline=ACCENT_HI)
    text(im, (x1 - 28 - 95, y1 - 41), "Save & reboot", sans(14, "SemiBold"), ON_ACCENT, "mm")
    text(im, (x0 + 28, y1 - 41), "● unsaved changes: 1", sans(12.5), WARN, "lm")
    # pointer hovering over USB mode
    cursor(im, dx1 - 150, usb_y + 38)
    return im


# ---------------------------------------------------------------- main
def main():
    OUT.mkdir(parents=True, exist_ok=True)
    scenes = [("01-init", screen_init), ("02-boot", screen_boot), ("03-logs", screen_logs),
              ("04-system", screen_system), ("05-settings", screen_settings)]
    imgs = []
    for name, fn in scenes:
        im = fn()
        im.save(OUT / f"{name}.png", optimize=False)
        small = im.resize((LW, LH), Image.LANCZOS)
        small.save(OUT / f"{name}@1x.png")
        imgs.append(small)
        print(name, im.size)
    # overview sheet
    tw_, th_ = 864, 558
    sheet = Image.new("RGB", (tw_ * 2 + 3 * 24, th_ * 3 + 4 * 24), (3, 4, 6))
    for i, im in enumerate(imgs):
        t = im.resize((tw_, th_), Image.LANCZOS)
        sheet.paste(t, (24 + (i % 2) * (tw_ + 24), 24 + (i // 2) * (th_ + 24)))
    sheet.save(OUT / "overview.png")


if __name__ == "__main__":
    main()
