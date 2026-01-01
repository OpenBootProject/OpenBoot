// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
; agx3c fragment const_other  source const_other.frag (sha256 993dadd5d2e56a67)  render target rgba8_unorm
; schedule: ADOPTED from capture code/6126c706587cdf67 (r2_t_2pso_aba,r2_t_2pso_fs,r2_t_fs2): same instructions and data flow as the back end's own listing, the capture's order / registers / hint words
; bytes: black box assembler; record: +0x80 main program, no nop before end (render program)
op10256 R0L, #0x40, #0x4, #0x28, #0x10
op10256 R0H, #0x0, #0x4, #0x0, #0x20
op14764 #0x0, #0x1, #0x200
op14764 #0x0, #0x2, #0xc
op13971 R0, #0x10, #0xf0, #0x0, #0x1, #0x0, #0x0, #0x0
op14763 #0x0, #0x20c
op706 #0x0
