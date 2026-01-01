// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
; s1_t0_const_own: fragment main program.  HAND-WRITTEN for the s1 spike, NOT compiler output.
; = the captured fs_min program of r2_t0 (black-box dis) with the packflt immediates changed to colour (0.0, 0.75, 1.0, 1.0) -> rgba8 (00 bf ff ff).
; codes: 0x00 = 0.0, 0x28 = 0.75, 0x30 = 1.0 (each seen in a capture with a known source value; s1-design.md F1). Destination flags (#0x40 / #0x0) as captured.
op10256 R0L, #0x40, #0x4, #0x0, #0x28
op10256 R0H, #0x0, #0x4, #0x30, #0x30
op14764 #0x0, #0x1, #0x200
op14764 #0x0, #0x2, #0xc
op13971 R0, #0x10, #0xf0, #0x0, #0x1, #0x0, #0x0, #0x0
op14763 #0x0, #0x20c
op706 #0x0
