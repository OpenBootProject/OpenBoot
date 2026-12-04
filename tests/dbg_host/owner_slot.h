// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The fixture install slot of the synthetic owner disk (tests/fixtures/mk_owner_slot.py, generated at test build time) and its values (owner_fx.h).
 * Header-only, one translation unit each. The window the tests expect is the slot's own area: there is no second copy of it in C. */
#ifndef OWNER_SLOT_H
#define OWNER_SLOT_H

#include <stdio.h>
#include "dbg_test.h"
#include "nvme_derive.h"
#include "owner_fx.h"

static u8 owner_slot_bytes[OBSLOT_REGION_SIZE];

/* parses ../fixtures/slot-m5pro-owner.bin into *s; false (and a failed CHECK) when the file is missing or not a valid slot */
static bool owner_slot_load(struct obslot_view *s)
{
    FILE *f = fopen("../fixtures/slot-m5pro-owner.bin", "rb");
    size_t n = f ? fread(owner_slot_bytes, 1, sizeof owner_slot_bytes, f) : 0;

    if (f)
        fclose(f);
    CHECK(n > 0);
    CHECK_EQ(obslot_parse(owner_slot_bytes, n, s), OBSLOT_OK);
    return n > 0;
}

#endif
