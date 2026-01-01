// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Compile-only check (build-night.cmd, not linked into the DLL): the generated pack headers and the rules tables compile as C under /W4 /WX with MSVC.
 * The pass generator that uses them comes in a later slice; until then this is the only place that includes them in the Windows build. */
#include "gen/agx3_rules_gen.h"

unsigned agxumd_genhdr_check(void)
{
    struct agx3_user_block u;
    struct agx3_attach_set1 a;
    struct agx3_sampler s;
    uint32_t w[AGX3_USER_BLOCK_LENGTH / 4];

    agx3_rule_default_user_block(&u);
    agx3_rule_default_attach_set1(&a);
    memset(&s, 0, sizeof s);
    s.wrap_s = AGX3_RULE_DEFAULT_SAMPLER_WRAP_S;
    u.tile_width = AGX3_RULE_USER_DRAW_PASS_TILE_WIDTH;
    agx3_user_block_pack(w, &u);
    agx3_user_block_unpack(&u, w);
    agx3_sampler_pack(w, &s);
    agx3_sampler_unpack(&s, w);
    agx3_attach_set1_pack(w, &a);
    return w[0] + (unsigned)agx3_rule_formats[0].bpp + agx3_rule_sample_pos[1][0][0];
}
