// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* xib_inplace (agxumd_gen1.c, included for the static helper): an index buffer is bound in place only where the index list can name it (2^40 + VA[31:0], hi8 0); a D3D11 buffer at a
 * process VA below 2^40 is copied (P9HANG round 18: DM3 gate 1 faulted at 0x100_8019_3d00 for dwm's buffer 0x62_8019_3d00, requestor 0xaa dVDM_ILD). */
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "../../win/gpu/agxumd/agxumd_gen1.c"

TEST(an_index_buffer_below_2_40_is_copied_not_bound_in_place)
{
    struct agx3_index_buffer ib = { 0x6280193d00ull }, back;
    uint32_t w[1];

    agx3_index_buffer_pack(w, &ib);
    agx3_index_buffer_unpack(&back, w);
    CHECK_EQ(back.lo, 0x10080193d00ull);                         /* what the GPU read: the fault VA of fence 1077 */
    CHECK_EQ(xib_inplace(1, 0x6280193d00ull, 0x3f00), 0);        /* dwm's second index buffer of the pass: copied */
    CHECK_EQ(xib_inplace(0, 0x6280632c00ull, 0x20000), 0);       /* a large one below 2^40: copied too */
    CHECK_EQ(xib_inplace(0, 0x6280150100ull, 0x3f00), 0);        /* the first small one: copied as before */
}

TEST(an_index_buffer_the_index_list_can_name_keeps_the_old_rule)
{
    struct agx3_index_buffer ib = { (1ull << 40) + 0x9480000ull }, back;
    uint32_t w[1];

    agx3_index_buffer_pack(w, &ib);
    agx3_index_buffer_unpack(&back, w);
    CHECK_EQ(back.lo, ib.lo);
    CHECK_EQ(xib_inplace(1, (1ull << 40) + 0x9480000ull, 0x3f00), 1);
    CHECK_EQ(xib_inplace(0, (1ull << 40) + 0x9480000ull, 0x3f00), 0);
    CHECK_EQ(xib_inplace(0, (1ull << 40) + 0x9480000ull, 0x10000), 1);
    CHECK_EQ(xib_inplace(1, (1ull << 40) + 0xffffff00ull, 0x200), 0);   /* would cross VA[39:32] = 1: not named with hi8 0 */
}
