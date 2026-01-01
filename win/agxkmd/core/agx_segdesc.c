// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "agx_segdesc.h"

void agx_segdesc_make(struct agx_segdesc *d, int backed, uint64_t base, uint64_t bytes, uint64_t cpu_pa)
{
    d->flags = AGX_SEGF_USE64KBPAGES | AGX_SEGF_LOCALBUDGET;
    d->base = base;
    d->size = bytes;
    d->commit = bytes;
    d->cpu_pa = 0;
    d->num_uefi = 0;
    if (backed) {
        d->flags |= AGX_SEGF_CPUVISIBLE;
        d->cpu_pa = cpu_pa;
    }
}

unsigned agx_segdesc_validate(const struct agx_segdesc *d, unsigned count, unsigned paging_seg_id)
{
    unsigned i, uefi_seen = 0;

    if (count == 0)
        return AGX_SEGCHK_COUNT_ZERO;
    if (count > 0x20)
        return AGX_SEGCHK_COUNT_MAX;
    for (i = 0; i < count; i++) {
        const uint32_t f = d[i].flags;

        if (d[i].num_uefi > 1)
            return AGX_SEGCHK_UEFI_RANGES;
        if (d[i].num_uefi != 0) {
            if (uefi_seen)
                return AGX_SEGCHK_UEFI_TWO;
            uefi_seen = 1;
        }
        if ((d[i].size & 0xfffu) != 0)
            return AGX_SEGCHK_SIZE_ALIGN;
        if (f > 0x3fffffu || (f & AGX_SEGF_AGP) != 0 || ((f & AGX_SEGF_PRESERVED_STANDBY) == 0 && (f & 0x300u) != 0) || ((f & AGX_SEGF_PRESERVED_HIBERNATE) != 0 && (f & AGX_SEGF_PARTIAL_HIBERNATE) != 0))
            return AGX_SEGCHK_FLAGS;
        if ((f & AGX_SEGF_CPUHOSTAPERTURE) != 0 && (f & (AGX_SEGF_APERTURE | AGX_SEGF_CPUVISIBLE)) != 0)
            return AGX_SEGCHK_HOSTAPERTURE;
    }
    if (count < paging_seg_id)
        return AGX_SEGCHK_PAGING_ID;
    return 0;
}

unsigned agx_segdesc_dmaset_check(const struct agx_segdesc *d, unsigned count, uint32_t set)
{
    unsigned i;

    if (set == 0)
        return 0;
    if (count < 32 && (set & ~((1u << count) - 1u)) != 0)
        return AGX_SEGCHK_DMAPOOL;
    for (i = 0; i < count && i < 32; i++)
        if ((set & (1u << i)) != 0 && (d[i].flags & AGX_SEGF_APERTURE) == 0)
            return AGX_SEGCHK_DMAPOOL;
    return 0;
}
