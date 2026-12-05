// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "agx_smct.h"

uint32_t agx_smct_dk_to_dc(uint32_t dk)
{
    if (dk <= 2732u + 1u || dk > 2732u + 1500u)
        return 0;
    return dk - 2732u;
}

static uint32_t chan(agx_smct_rd32_fn rd, void *ctx, uint32_t mask, uint32_t ch)
{
    return (mask >> ch) & 1u ? rd(ctx, AGX_SMCT_OFF_CH + 4u * ch) : 0u;
}

int agx_smct_read(agx_smct_rd32_fn rd, void *ctx, struct agx_smct_sample *o)
{
    unsigned i;

    memset(o, 0, sizeof *o);
    if (rd == 0)
        return -1;
    if (rd(ctx, AGX_SMCT_OFF_MAGIC) != AGX_SMCT_MAGIC || rd(ctx, AGX_SMCT_OFF_VERSION) != AGX_SMCT_VERSION)
        return -1;
    for (i = 0; i < AGX_SMCT_RETRIES; i++) {
        uint32_t s0 = rd(ctx, AGX_SMCT_OFF_SEQ), s1, mask, f0, f1, m0, m1;
        struct agx_smct_sample t;

        if (s0 & 1u)
            continue; /* the writer is inside a publish */
        memset(&t, 0, sizeof t);
        t.seq = s0;
        t.flags = rd(ctx, AGX_SMCT_OFF_FLAGS);
        mask = rd(ctx, AGX_SMCT_OFF_MASK);
        t.mask = mask;
        t.gpu_temp_dc = agx_smct_dk_to_dc(chan(rd, ctx, mask, AGX_SMCT_CH_GPU));
        t.cpu_temp_dc = agx_smct_dk_to_dc(chan(rd, ctx, mask, AGX_SMCT_CH_CPU));
        f0 = chan(rd, ctx, mask, AGX_SMCT_CH_FAN0);
        f1 = chan(rd, ctx, mask, AGX_SMCT_CH_FAN1);
        t.fan_rpm = f0 > f1 ? f0 : f1;
        m0 = chan(rd, ctx, mask, AGX_SMCT_CH_FAN0_MAX);
        m1 = chan(rd, ctx, mask, AGX_SMCT_CH_FAN1_MAX);
        t.fan_max_rpm = m0 > m1 ? m0 : m1;
        t.gpu_power_mw = chan(rd, ctx, mask, AGX_SMCT_CH_PGPU);
        t.sys_power_mw = chan(rd, ctx, mask, AGX_SMCT_CH_PSYS);
        s1 = rd(ctx, AGX_SMCT_OFF_SEQ);
        if (s1 != s0)
            continue; /* a publish ran in between: take it again */
        t.ok = 1;
        *o = t;
        return 0;
    }
    return -2;
}
