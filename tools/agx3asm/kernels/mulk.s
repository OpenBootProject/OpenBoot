// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
; out[tid] = tid * 3 + 7. A kernel macOS never compiled (M3C-22): the first instruction that is not in any capture except the captured iadd32 opcode, with two NEW forms.
; Same job configuration as `copy` / `addk` (two bindings, u2:u3 = out), so rld and the store are the copy capture's bytes verbatim. Needs the MC layer (uv python).
; Registers: r1 = tid, r2 = 3, r0 = 0 (the addend of the multiply), r4 = tid * 3, r3 = 7, r0 = result.
rld r1, sr23                   ; thread position in grid x (copy's first instruction, 1c a0 10 06)
ldimm r2, 3                    ; the multiplier (8-byte ldimm, the proven form)
ldimm r0, 0                    ; the addend of imadd32 (its third source is the 16-bit half register r0l)
imadd32 r4, r1, r2, r0l        ; I: r4 = r1 * r2 + r0l = tid * 3  (MC opcode 11758, 14 bytes; operand roles from the MC operand classes, NOT proven)
ldimm r3, 7
iadd32 r0, r4, r3, lsl 0       ; PLAIN add (no shift): r0 = r4 + r3 = tid * 3 + 7  (MC opcode 11082 with shift field 0; the captured ESL form has the field at 4 = x16)
stdev.10 [u2 + r1], r0         ; out[r1] = r0 (copy's store, 0f 04 03 02 01 06 10 c0 00 20)
end                            ; 4-byte aligned already (64 bytes before it)
