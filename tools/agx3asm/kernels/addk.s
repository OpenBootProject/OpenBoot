// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
; out[tid] = tid + K, K = 0x1000. A kernel macOS never compiled (M3C-21), assembled with agx3asm. Same job configuration as `copy` (two bindings, u0:u1 = slot 0, u2:u3 =
; slot 1 = out), so the first instruction and the store are the copy capture's bytes verbatim; only ldimm r2 (an r2 variant of the ESL ldimm) and the ESL iadd32 form are new.
; Registers: r1 = tid, r2 = K / 16, r0 = result. HW (run gpu-real-m3c21-addk): this iadd32 form, the one of the captured ESL tail, adds its second source TIMES 16
; (ldimm r2, 0x1000 gave out[i] = 0x10000 + i); ldimm itself is exact (tests/agx3asm: bit placement == esl_va.py, proven by the store kernel's 0x12345678 and the VA pairs).
rld r1, sr23              ; thread position in grid x (copy's first instruction, 1c a0 10 06)
ldimm r2, 0x100           ; K / 16
iadd32 r0, r1, r2         ; r0 = r1 + 16 * r2 = tid + 0x1000 (the captured ESL tail's iadd32 form, registers changed)
stdev.10 [u2 + r1], r0    ; out[r1] = r0 (copy's store, 0f 04 03 02 01 06 10 c0 00 20)
nop                       ; 06 00: end on a 4-byte boundary like every captured shader
end
