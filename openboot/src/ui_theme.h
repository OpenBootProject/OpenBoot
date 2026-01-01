/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The OpenBoot menu colours, in one place. Brand: graphite and soft silver with an amber prompt accent
 * (values from the final logo set: graphite #14171B/#2B3038, silver #9AA3AF/#D3D8E0, amber #FFB000).
 * There is no blue in the menu. tools/ui/uikit.py holds the same values for the mock renders;
 * tests/ui_host/test_theme.py checks that both agree and that the text pairs keep WCAG AA (4.5:1). */
#ifndef OPENBOOT_UI_THEME_H
#define OPENBOOT_UI_THEME_H

/* background and surfaces */
#define C_BG_TOP 0x14171b    /* page background (top of the gradient) */
#define C_BG_BOT 0x0c0e11    /* page background (bottom) */
#define C_SURF 0x1b1f25      /* cards and panels */
#define C_SURF2 0x212630
#define C_SURF3 0x2b3038     /* raised: active tab, tracks, off toggles */
#define C_BORDER 0x363c46
#define C_BORDER_HI 0x4f5764 /* strong outline, unselected tiles */

/* text */
#define C_FG 0xf2f4f7        /* primary text */
#define C_FG2 0xd3d8e0       /* wordmark silver, secondary text */
#define C_MUTED 0x9aa3af     /* captions (logo silver) */
#define C_DIM 0x858c97       /* hints, disabled */
#define C_INFO 0xb7bfcb     /* INFO log level, neutral highlights */

/* brand amber: the wordmark 'Boot' and the paw only (from the logo masks). Not for UI chrome. */
#define C_BRAND 0xffb000

/* UI accent = a calm, muted amber. Selection = a faint accent wash (alpha 11..17) + C_ACCENT_HI ring. */
#define C_ACCENT 0xc9953a
#define C_ACCENT_HI 0xd9a84e
#define C_ON_ACCENT 0x14171b /* text and icons on an accent fill */

/* semantic states: stay readable, none of them blue */
#define C_GREEN 0x3fb950
#define C_GREEN_HI 0x7ee787
#define C_WARN 0xf07d34
#define C_RED 0xf85149
#define C_WHITE 0xffffff     /* toggle knobs, checks on green/red */

/* tints and tile bodies (graphite) */
#define C_TILE_TOP 0x2f343c
#define C_TILE_BOT 0x1c2026
#define C_TILE_OFF_TOP 0x23272d
#define C_TILE_OFF_BOT 0x16191d
#define C_TINT_GREEN 0x183420 /* ok pill background */
#define C_TINT_RED 0x2a1214
#define C_MEM_FREE C_SURF3

#endif
