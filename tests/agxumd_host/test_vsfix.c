// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* res_site_va (agxumd_gen1.c, included for its static resolver): a record site's donor target is found in the DONOR range of each record, not in the range a compiled
 * code record that grew now covers (P9HANG round 17: the vertex shader word pointed into the pixel record). */
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "../../win/gpu/agxumd/agxumd_gen1.c"

TEST(a_record_site_resolves_into_the_donor_range_after_the_pixel_record_grew)
{
    g1 *g = calloc(1, sizeof *g);
    agx_g1_image *img = calloc(1, sizeof *img);
    agx_progpack pp;
    agx_pp_item items[2];
    agx_pp_site st = { 0x38, 0, AGX_PP_SITE_TARGET | AGX_PP_SITE_PARAM | AGX_PP_SITE_RECORD, 0x2900, 0x80, "USC", "vs", 1 };
    uint64_t va = 0;

    memset(&pp, 0, sizeof pp);
    memset(items, 0, sizeof items);
    /* fs_code: donor 0x26c0..0x2800 (0x140), the compiled record is 0x600 long; vs_code: donor 0x2880, moved by the chain to 0x2d40 */
    items[0] = (agx_pp_item){ "fs", "fs", "code", "code", "t", "USC", "", 0x26c0, 0x600, 0x140, NULL, 0, 0, 0, 0 };
    items[1] = (agx_pp_item){ "vs", "vs", "code", "code", "t", "USC", "", 0x2880, 0xc0, 0xc0, NULL, 0, 0, 0, 0 };
    pp.items = items; pp.nitems = 2;
    g->pp = &pp; g->img = img; g->ov_item = -1; g->ov_fs_item = -1;
    img->pool[R_USC].va = 1ull << 40;
    g->it_role[0] = g->it_role[1] = R_USC;
    g->it_off[0] = 0x26c0; g->it_off[1] = 0x2d40;

    CHECK_EQ(res_site_va(g, &items[1], &st, &va), 0);
    CHECK_EQ(va, (1ull << 40) + 0x2dc0);              /* vs_code at its shifted offset, +0x80: not 0x26c0 + 0x240 */
    st.target = 0x2700; st.ref = "fs"; st.ref_item = 0;
    CHECK_EQ(res_site_va(g, &items[0], &st, &va), 0);
    CHECK_EQ(va, (1ull << 40) + 0x26c0 + 0x40);       /* a target inside the donor pixel record stays there */
    free(g);
    free(img);
}
