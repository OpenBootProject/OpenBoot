/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* B6: the driver's own LBA window test, the mirror of med_guard_write (openboot/src/nvme_med_guard.c). The mediator is the barrier;
 * this stops a WRITE before it is built. Pure: no library calls. */
#include "obans.h"

/* The write path opens only on what the EL2 info page says: VANS_INFO_WRITE_ENABLED and a window. The driver holds no LBA, no disk identity and no window of
 * its own (the release package is the same bytes on every machine), so both come from the page the mediator filled; a page without the flag refuses every write. */
static bool page_opens(const struct vans_info *inf)
{
    return (inf->flags & VANS_INFO_WRITE_ENABLED) != 0;
}

/* one window [first, last] (inclusive; 0/0 = none) */
static bool in_window(const struct vans_info *inf, u64 first, u64 last, u64 lba, u32 blocks)
{
    bool enabled = page_opens(inf) && last != 0 && last >= first;
    return enabled && blocks != 0 && inf->lba_bytes != 0 && lba >= first && lba <= last && (u64)blocks - 1 <= last - lba &&
           (u64)blocks * inf->lba_bytes <= inf->mdts_bytes;
}

bool obans_guard_write2(const struct vans_info *inf, u64 w2_first, u64 w2_last, u64 lba, u32 blocks)
{
    return obans_guard_write(inf, lba, blocks) || in_window(inf, w2_first, w2_last, lba, blocks);
}

bool obans_guard_write(const struct vans_info *inf, u64 lba, u32 blocks)
{
    /* the window of the info page: all-zero is disabled (the reset state, or a window the mediator refused) */
    bool enabled = page_opens(inf) && inf->win_last != 0 && inf->win_last >= inf->win_first;
    return enabled && blocks != 0 && inf->lba_bytes != 0 && lba >= inf->win_first && lba <= inf->win_last &&
           (u64)blocks - 1 <= inf->win_last - lba && /* SLBA + blocks - 1 <= last, no wrap */
           (u64)blocks * inf->lba_bytes <= inf->mdts_bytes;
}

static bool span_inside(u64 lba, u32 blocks, u64 first, u64 last)
{
    return first <= last && lba >= first && lba <= last && (u64)blocks - 1 <= last - lba;
}

bool obans_gpt_forward(const struct vans_info *inf, u64 lba, u32 blocks)
{
    return (inf->flags & VANS_INFO_GPT_FORWARD) != 0 && blocks != 0 &&
           (span_inside(lba, blocks, 0, 5) || span_inside(lba, blocks, inf->gpt_bak_first, inf->gpt_bak_last));
}
