/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "devident.h"
#include "utils.h"

static struct dev_identity g_id;
static bool g_ready;
#ifdef DEVIDENT_HOST
static u32 g_traps;
#endif

void devident_quirks_line(const struct dev_identity *id, char *buf, u32 size)
{
    u32 n;

    if (!id->entry) {
        snprintf(buf, size, "quirks: none (unknown device)");
        return;
    }
    n = (u32)snprintf(buf, size, "quirks:");
    for (u32 i = 0; i < id->entry->n_quirks && n < size; i++)
        n += (u32)snprintf(buf + n, size - n, " %s", id->entry->quirks[i]);
    if (!id->entry->n_quirks && n < size)
        snprintf(buf + n, size - n, " none");
}

void devident_init(u32 chip_id, u32 board_id)
{
    char line[96];

    g_id.chip_id = chip_id;
    g_id.board_id = board_id;
    g_id.entry = devtable_find(chip_id, board_id);
    g_id.tier = g_id.entry ? g_id.entry->tier : DEVTABLE_TIER_UNKNOWN;
    g_id.quirk_mask = g_id.entry ? g_id.entry->quirk_mask : 0;
    __atomic_store_n(&g_ready, true, __ATOMIC_RELEASE);
    devident_quirks_line(&g_id, line, sizeof line);
    printf("%s\n", line);
}

const struct dev_identity *devident(void)
{
    if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE)) {
#ifdef DEVIDENT_HOST
        static const struct dev_identity zero;

        g_traps++;
        return &zero;
#else
        panic("devident: quirk queried before devident_init\n");
#endif
    }
    return &g_id;
}

#ifdef DEVIDENT_HOST
u32 devident_trap_count(void)
{
    return g_traps;
}

void devident_test_reset(void)
{
    g_id = (struct dev_identity){0};
    g_ready = false;
    g_traps = 0;
}
#endif
