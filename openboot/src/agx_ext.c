/* SPDX-License-Identifier: (GPL-2.0-or-later OR BSD-2-Clause-Patent) */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "agx_ext.h"
#include <string.h>

int agx_ext_fill(OPENBOOT_AGX_EXTENSION *e, const u64 base[9], const u64 size[9], u32 flags)
{
    if (!e || !base || !size)
        return -1;
    if (flags & ~(u32)AGX_EXT_FLAGS_KNOWN)
        return -3;
    for (unsigned i = 0; i < OPENBOOT_AGX_REGIONS - 1; i++)
        if ((base[i] & (AGX_EXT_PAGE - 1)) || (size[i] & (AGX_EXT_PAGE - 1)))
            return -2;

    memset(e, 0, sizeof(*e));
    e->Header.Type = OPENBOOT_EXT_AGX;
    e->Header.Size = sizeof(*e);
    e->Version = OPENBOOT_AGX_VERSION;
    e->Flags = flags;
    e->GpuBase = AGX_EXT_GPU_BASE;
    e->GpuSize = AGX_EXT_GPU_SIZE;
    e->IntidOutbox = AGX_EXT_INTID_OUTBOX;
    e->IntidMcw = AGX_EXT_INTID_MCW;
    e->IntidSapt = AGX_EXT_INTID_SAPT;
    e->IntidDrain = 0;
    for (unsigned i = 0; i < OPENBOOT_AGX_REGIONS; i++) {
        e->Region[i][0] = base[i];
        e->Region[i][1] = size[i];
    }
    return 0;
}

#ifdef EDK2_HANDOFF_DCP_FLIP
int agx_guest_ext_fill(OPENBOOT_AGX_GUEST_EXTENSION *e, bool have_ro, u64 base, u64 size, bool fw1, u32 flip_intid)
#else
int agx_guest_ext_fill(OPENBOOT_AGX_GUEST_EXTENSION *e, bool have_ro, u64 base, u64 size, bool fw1)
#endif
{
    if (!e)
        return -1;
    memset(e, 0, sizeof(*e));
    if (have_ro && (!size || (base & (AGX_EXT_PAGE - 1)) || (size & (AGX_EXT_PAGE - 1)) || base + size < base))
        return -2;
#ifdef EDK2_HANDOFF_DCP_FLIP
    if (!have_ro && !fw1 && !flip_intid)
#else
    if (!have_ro && !fw1)
#endif
        return AGX_GUEST_EXT_NOTHING;
    e->Header.Type = OPENBOOT_EXT_AGX_GUEST;
    e->Header.Size = sizeof(*e);
    e->Version = OPENBOOT_AGX_GUEST_VERSION;
    if (have_ro) {
        e->Flags |= OPENBOOT_AGX_GUEST_F_GFX1_RO;
        e->Gfx1SharedRoBase = base;
        e->Gfx1SharedRoSize = size;
    }
    if (fw1) {
        e->Flags |= OPENBOOT_AGX_GUEST_F_FW1_IRQ;
        e->Fw1IntidCount = OPENBOOT_AGX_GUEST_FW1_MAX;
        for (unsigned i = 0; i < OPENBOOT_AGX_GUEST_FW1_MAX; i++)
            e->Fw1Intid[i] = AGX_EXT_FW1_INTID_FIRST + i;
    }
#ifdef EDK2_HANDOFF_DCP_FLIP
    if (flip_intid) {
        e->Flags |= OPENBOOT_AGX_GUEST_F_DCP_FLIP;
        e->FlipIntid = flip_intid;
    }
#endif
    return 0;
}
