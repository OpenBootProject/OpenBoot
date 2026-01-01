/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The read loop of the G2b bench (see nvme_bench_core.h). No MMIO, no printing; host-tested against a fake controller. */

#include "nvme_bench_core.h"
#include "string.h"

u64 bench_lba_next(u64 *state, u64 nsze, u32 pages)
{
    (void)pages; /* a random read starts at any LBA, as the bench always has */
    *state ^= *state << 13;
    *state ^= *state >> 7;
    *state ^= *state << 17;
    return nsze ? *state % nsze : 0;
}

static void note(struct bench_run *r, u8 ev)
{
    r->trail[r->trail_n++ % BENCH_TRAIL] = ev;
}

bool bench_run_reads(const struct bench_hw *hw, struct bench_run *r, u32 depth, u32 total, u32 pages, bool seq, u64 nsze, u64 seed,
                     u64 stall_us)
{
    struct nvme_tagpool pool;
    u64 t0[32], rng = seed, start, last;
    struct nvme_cqe c;
    bool ok = false;

    memset(r, 0, sizeof(*r));
    if (depth < 1 || depth > 32)
        return false;
    nvme_tagpool_init(&pool, 32);
    start = last = hw->now_us(hw->ctx);
    while (r->done < total) {
        while (r->inflight < depth && r->issued < total) {
            int slot = nvme_tagpool_get(&pool);
            u64 lba;

            if (slot < 0)
                break;
            lba = seq ? (u64)r->issued * pages : bench_lba_next(&rng, nsze, pages);
            t0[slot] = hw->now_us(hw->ctx);
            hw->submit(hw->ctx, (u32)slot, lba, pages);
            note(r, (u8)(slot + VANS_HW_TAG_BASE));
            r->issued++;
            r->inflight++;
        }
        hw->drain(hw->ctx);
        if (hw->crashed(hw->ctx))
            goto out;
        bool any = false;
        while (hw->reap(hw->ctx, &c)) {
            u32 slot = (u32)c.cid - VANS_HW_TAG_BASE; /* cid 0 and 1 wrap high and are not slots */

            any = true;
            if (slot >= 32 || !nvme_tagpool_put(&pool, slot)) {
                r->bad++;
                r->spurious++;
                note(r, (u8)(0xC0 | (c.cid & 0x3F)));
                continue;
            }
            note(r, (u8)(0x80 | (c.cid & 0x3F)));
            if (c.status >> 1)
                r->bad++;
            u64 lat = hw->now_us(hw->ctx) - t0[slot];

            r->sum_lat_us += lat;
            if (lat > r->max_lat_us)
                r->max_lat_us = (u32)lat;
            r->inflight--;
            r->done++;
        }
        u64 now = hw->now_us(hw->ctx);
        if (any)
            last = now;
        else if (now - last > stall_us)
            goto out;
    }
    r->elapsed_us = hw->now_us(hw->ctx) - start;
    ok = true;
out:
    r->live = pool.live;
    return ok;
}

void bench_verdict_add(struct bench_verdict *v, const struct bench_run *r)
{
    v->runs++;
    v->bad += r->bad;
    v->spurious += r->spurious;
}

bool bench_verdict_pass(const struct bench_verdict *v, u32 inval_bad, bool sart_ok)
{
    return v->runs && !v->bad && !v->spurious && !inval_bad && sart_ok;
}
