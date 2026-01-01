/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "el2_mmio.h"
#include "el2_stage2.h"
#include "arm_cpu_regs.h"

#define HPFAR_FIPA  GENMASK(43, 4) /* IPA [47:12], composed exactly like el2_s2_classify */
#define PAGE_OFFSET (BIT(12) - 1)

bool el2_mmio_decode(u64 esr, struct el2_mmio_access *out)
{
    u8 sas;
    bool sf;

    if (!out || FIELD_GET(ESR_EC, esr) != ESR_EC_DABORT_LOWER || !(esr & ESR_ISS_DABORT_ISV) ||
        (esr & ESR_ISS_DABORT_S1PTR))
        return false;
    sas = FIELD_GET(ESR_ISS_DABORT_SAS, esr);
    sf = esr & ESR_ISS_DABORT_SF;
    /* SAS [1:0] holds 0-3; a doubleword to a W register is not an AArch64 form. */
    if (sas > SAS_64B || (sas == SAS_64B && !sf))
        return false;
    out->ipa = 0;
    out->value = 0;
    out->size = BIT(sas); /* 1, 2, 4, 8 bytes */
    out->rt = FIELD_GET(ESR_ISS_DABORT_SRT, esr);
    out->write = (esr & ESR_ISS_DABORT_WnR) != 0;
    out->sign_extend = (esr & ESR_ISS_DABORT_SSE) != 0;
    out->wide = sf;
    return true;
}

bool el2_mmio_ipa(u64 far, u64 hpfar, u64 par, u64 *ipa)
{
    if (!ipa)
        return false;
    if (hpfar) {
        *ipa = ((hpfar & HPFAR_FIPA) << 8) | (far & PAGE_OFFSET);
        return true;
    }
    if (par & 1) /* PAR.F: the stage-1 translation faulted, the guest owns this fault */
        return false;
    *ipa = el2_par_to_ipa(par, far);
    return true;
}

u64 el2_mmio_extend(u64 value, u8 size, bool sign_extend, bool wide)
{
    u64 mask;

    if (size != 1 && size != 2 && size != 4 && size != 8)
        return 0;
    /* GENMASK(63, 0) would shift by 64: a full doubleword keeps every bit. */
    mask = size == 8 ? ~0ULL : GENMASK(size * 8 - 1, 0);
    value &= mask;
    if (sign_extend && value & BIT(size * 8 - 1))
        value |= ~mask;
    return wide ? value : value & 0xffffffffULL;
}
