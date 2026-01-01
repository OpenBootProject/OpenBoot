/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See cpuspeed.h. */
#include "cpuspeed.h"
#include "devtable.h"

int cpuspeed_psc_index(u64 psc, u32 nstates, u32 *idx)
{
    u64 f = psc & CPUSPEED_PSC_IDX;

    if (psc & (CPUSPEED_PSC_BUSY | CPUSPEED_PSC_APSC_PND))
        return -1;
    if (nstates == 0 || nstates > CPUSPEED_MAX_STATES || f < 2 || f - 2 >= nstates)
        return -2;
    *idx = (u32)(f - 2);
    return 0;
}

bool cpuspeed_table_ok(const u32 *khz, u32 n)
{
    if (!khz || n == 0 || n > CPUSPEED_MAX_STATES)
        return false;
    for (u32 i = 0; i < n; i++) {
        if (khz[i] == 0 || (i > 0 && khz[i] <= khz[i - 1]))
            return false;
    }
    return true;
}

u32 cpuspeed_khz_to_mhz(u32 khz)
{
    return (u32)(((u64)khz + 500) / 1000);
}

void cpuspeed_resolve(bool psc_ok, u64 psc, const u32 *khz, u32 n, struct cpuspeed_out *out)
{
    u32 idx;

    out->flags = 0;
    out->boot_mhz = out->max_mhz = 0;
    out->index = CPUSPEED_NO_INDEX;
    out->psc_raw = psc_ok ? psc : 0;
    if (!cpuspeed_table_ok(khz, n))
        return;
    out->flags |= CPUSPEED_F_TABLE;
    out->max_mhz = cpuspeed_khz_to_mhz(khz[n - 1]);
    if (!psc_ok || cpuspeed_psc_index(psc, n, &idx) != 0)
        return;
    out->flags |= CPUSPEED_F_BOOT;
    out->index = idx;
    out->boot_mhz = cpuspeed_khz_to_mhz(khz[idx]);
}

u64 cpuspeed_psc_pa(u32 chip_id, u32 cluster, u64 cpm_impl_reg)
{
    const struct devtable_entry *e = devtable_find_chip(chip_id); /* SoC-level data: the chip alone decides */
    u64 pa;

    if (!e || !(e->have & DEVTABLE_HAVE_PSC) || cluster >= e->psc_clusters)
        return 0;
    pa = e->psc_base + (u64)cluster * e->psc_cluster_stride;
    if (cpm_impl_reg != pa - 0x20 + 0x20000)
        return 0;
    return pa;
}

static bool printable(const char *s, u32 len)
{
    if (len == 0)
        return false;
    for (u32 i = 0; i < len; i++) {
        if (s[i] < 0x21 || s[i] > 0x7e)
            return false;
    }
    return true;
}

static u32 put(char *out, u32 size, u32 pos, const char *s, u32 len)
{
    for (u32 i = 0; i < len && pos + 1 < size; i++)
        out[pos++] = s[i];
    return pos;
}

u32 cpuspeed_name(const char *platform, u32 platform_len, char *out, u32 size)
{
    static const char t6050[] = "t6050";
    static const char apple_m5_pro[] = "Apple M5 Pro";
    u32 pos = 0;

    if (size == 0)
        return 0;
    /* an ADT string property carries its NUL in the length */
    while (platform && platform_len > 0 && platform[platform_len - 1] == 0)
        platform_len--;
    if (platform && platform_len == sizeof(t6050) - 1) {
        u32 i = 0;
        while (i < platform_len && platform[i] == t6050[i])
            i++;
        if (i == platform_len) {
            pos = put(out, size, 0, apple_m5_pro, sizeof(apple_m5_pro) - 1);
            out[pos] = 0;
            return pos;
        }
    }
    pos = put(out, size, pos, "Apple Silicon", 13);
    if (platform && printable(platform, platform_len) && platform_len <= 24) {
        pos = put(out, size, pos, " (", 2);
        pos = put(out, size, pos, platform, platform_len);
        pos = put(out, size, pos, ")", 1);
    }
    out[pos] = 0;
    return pos;
}
