// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Test-only table walker for struct agx_uat: follows a GPU VA the way the hardware would, through the GPTBAT record, the
 * bank root, the PDE table and the leaf table, using the CPU mirrors the core keeps. */
#ifndef FAKE_UAT_WALK_H
#define FAKE_UAT_WALK_H

#include <stdbool.h>
#include <stdint.h>
#include "agx_uat.h"

/* Walk GPTBAT record ctx -> root[bank] -> PDE -> PTE through the CPU mirrors of struct agx_uat, checking that every table
 * descriptor's PA field equals the PA of the mirror it leads to. true and *pa and *leaf for a mapped 16 KiB page.
 * Geometry D:443-454 [PROVEN]: bank = VA bit 42, root VA[41:36], PDE VA[35:25], PTE VA[24:14]; leaf = (pa & 0x3ffffffc000) | template.
 * false when the VA is outside 43 bits, a table is missing, a descriptor is not valid (bits 1:0 != 3), a leaf is not valid (bit 0),
 * or a descriptor / GPTBAT root field names a different page than the mirror (a broken link is "not mapped", never a wrong PA).
 * pa and leaf may be NULL. The record is read from u->gptbat; agx_uat_program (or the test) must have written it.
 * A VA in the firmware CPU's slot 2 (agx_fwcpu_va_ok(va, 1), the sign-extended form 0xfffffc2...; plan AU4-4) is walked as the firmware CPU
 * walks it: u->shl2[(va >> 25) & 0x7ff] -> the L3 page in u->shl2_l3 -> leaf; ctx and the GPTBAT are not used there (whether the GPU's ctx-0
 * root names the shared L2 is UNRESOLVED, HWQ-A25 addendum 1, and the driver does not write that root entry). Descriptor fields are compared
 * on bits 40:14 (the fake's low_pa 2 drops bit 41). */
bool fake_uat_walk(const struct agx_uat *u, unsigned ctx, uint64_t va, uint64_t *pa, uint64_t *leaf);

#endif
