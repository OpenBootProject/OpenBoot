/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The rehearsal's memory (NVME_REHEARSAL=1): see el2_nvme_reh.h. Layout of the reservation: the overlay (pages and index, nvme_med_reh.c), the
 * gather buffer of one guest WRITE, the text ring. Nothing here prints after the launch. */

#include "el2_nvme_reh.h"
#include "dbg/dbg_config.h"
#include "nvme_med_reh.h"
#include "nvme_med_wlog.h"
#include "string.h"
#include "uefi_launch.h"
#include "utils.h"

#define ALIGN_2M (2ull << 20)
#define REH_LINE_MAX 159u

_Static_assert(WLC_N == NVME_REH_CLASSES, "the snapshot holds one counter per write class");

static u64 g_base, g_size, g_top; /* the reservation, and the window top it was cut from */
static struct med_reh g_reh;
static struct wlog_agg g_tot;
static struct med_overlay_ops g_ov;
static u8 *g_ring;
static u64 g_ring_used;
static u32 g_lines, g_dropped;

/* offsets of the gather buffer and the ring inside the reservation; the total, rounded up to 2 MiB */
static u64 layout(u64 *gather_off, u64 *ring_off)
{
    *gather_off = (med_reh_mem_bytes(EL2_NVME_REH_CAP_PAGES) + 4095) & ~4095ull;
    *ring_off = *gather_off + EL2_NVME_REH_GATHER_BYTES;
    return (*ring_off + EL2_NVME_REH_RING_BYTES + ALIGN_2M - 1) & ~(ALIGN_2M - 1);
}

int el2_nvme_reh_reserve(u64 win_base, u64 *win_size)
{
    u64 go, ro, size = layout(&go, &ro), top, base;

    if (g_size) {
        if (win_base + *win_size != g_top) {
            printf("nvme-reh: refused window-moved\n");
            return -1;
        }
        *win_size = g_base - win_base;
        return 0;
    }
    top = win_base + *win_size;
    base = (top - size) & ~(ALIGN_2M - 1);
    if (*win_size < size || base < win_base + UEFI_WINDOW_MIN) {
        printf("nvme-reh: refused window-too-small (need 0x%lx for the overlay, window 0x%lx)\n", size, *win_size);
        return -1;
    }
    g_base = base;
    g_size = top - base;
    g_top = top;
    *win_size = base - win_base;
    printf("nvme-reh: reserved [0x%lx, +0x%lx)\n", g_base, g_size);
    return 0;
}

bool el2_nvme_reh_range(u64 *base, u64 *size)
{
    if (!g_size)
        return false;
    *base = g_base;
    *size = g_size;
    return true;
}

bool el2_nvme_reh_arm(struct nvme_med_cfg *c)
{
    u64 go, ro;

    if (!g_size)
        return false;
    layout(&go, &ro);
    if (med_reh_init(&g_reh, (void *)(uintptr_t)g_base, med_reh_mem_bytes(EL2_NVME_REH_CAP_PAGES), EL2_NVME_REH_CAP_PAGES) < 0)
        return false;
    g_ov = (struct med_overlay_ops){&g_reh, med_reh_read_blk};
    memset(&g_tot, 0, sizeof(g_tot));
    g_ring = (u8 *)(uintptr_t)(g_base + ro);
    g_ring_used = 0;
    g_lines = g_dropped = 0;
    c->reh = &g_reh;
    c->reh_buf = (u8 *)(uintptr_t)(g_base + go);
    c->wtot = &g_tot;
    c->ov = &g_ov;
    return true;
}

void el2_nvme_reh_log(const char *line)
{
    u64 n = strlen(line);

    if (n > REH_LINE_MAX)
        n = REH_LINE_MAX;
    if (!g_ring || g_ring_used + n + 1 > EL2_NVME_REH_RING_BYTES) {
        g_dropped++;
        return;
    }
    memcpy(g_ring + g_ring_used, line, n);
    g_ring[g_ring_used + n] = '\n';
    __atomic_store_n(&g_ring_used, g_ring_used + n + 1, __ATOMIC_RELEASE); /* the debug core reads the ring up to this offset without the lock */
    g_lines++;
}

void el2_nvme_reh_snap(struct nvme_reh_snap *s)
{
    const struct med_reh_stats *st = med_reh_stats(&g_reh);

    s->armed = g_ring != NULL;
    s->ring = (u64)(uintptr_t)g_ring;
    s->ring_used = g_ring_used;
    for (u32 i = 0; i < WLC_N; i++) {
        s->blocks[i] = g_tot.blocks[i];
        s->writes[i] = g_tot.writes[i];
    }
    s->flushes = (u32)st->flushes;
    s->used_pages = st->used_pages;
    s->cap_pages = st->cap_pages;
    s->full = (u32)st->full_refusals;
    s->dropped = g_dropped;
    s->lines = g_lines;
}
