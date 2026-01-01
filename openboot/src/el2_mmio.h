/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Pure decoder for a guest's stage-2 data abort: the ESR_EL2 ISS of the load/store and the
 * FAR/HPFAR/PAR of the fault become an access description the caller emulates. There is no
 * MRS/MSR here and no ELR advance; fault ownership (a stage-1 PAR fault belongs to the guest)
 * stays with the caller.
 */

#ifndef EL2_MMIO_H
#define EL2_MMIO_H

#include "types.h"

struct el2_mmio_access {
    u64 ipa;
    u64 value;
    u8 size;          /* 1, 2, 4 or 8 bytes, from ISS.SAS */
    u8 rt;            /* the accessed register, 0-31, from ISS.SRT */
    bool write;       /* a store, from ISS.WnR */
    bool sign_extend; /* an LDRS* load, from ISS.SSE */
    bool wide;        /* an X register, from ISS.SF; otherwise a W register */
};

/*
 * Decodes the ISS of a lower-EL data abort (EC 0x24) with valid load/store syndrome into *out.
 * Rejects anything else — no syndrome (ISV 0), a stage-1 walk access (S1PTW), any other EC
 * (MRS/MSR traps, instruction aborts, an abort from EL2 itself) and a doubleword to a 32-bit
 * register — leaving *out untouched, so a guest is never advanced on a rejected decode alone.
 * ipa and value are 0 on success: the caller sets ipa through el2_mmio_ipa and reads value
 * from its register file.
 */
bool el2_mmio_decode(u64 esr, struct el2_mmio_access *out);

/*
 * The IPA of the fault: a nonzero HPFAR contributes FIPA and FAR the page offset, otherwise the
 * PAR a caller's AT S1E1R left contributes PA[47:12] and FAR the offset (el2_par_to_ipa). False,
 * with *ipa untouched, when the fallback PAR faulted (PAR.F) — that stage-1 fault belongs to the
 * guest. A zero HPFAR takes the PAR path even when PAR.F is set.
 */
bool el2_mmio_ipa(u64 far, u64 hpfar, u64 par, u64 *ipa);

/* value narrowed to size bytes (1, 2, 4 or 8; anything else reads as 0), sign-filled from the top
 * bit when sign_extend, then to 32 bits when not wide (a W register write clears the top half
 * anyway). */
u64 el2_mmio_extend(u64 value, u8 size, bool sign_extend, bool wide);

#endif
