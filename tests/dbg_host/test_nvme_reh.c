// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* nvme_med_reh.c: the rehearsal's RAM overlay (LBA -> page map, zero flag, whole-command capacity check). */
#include <string.h>
#include "dbg_test.h"
#include "nvme_med_reh.h"

#define BLK 4096u
#define MAX_CAP 16u

static u64 mem[(MAX_CAP * BLK + MAX_CAP * 2 * 16) / 8];
static struct med_reh reh;
static u8 buf[3 * BLK], out[BLK];

static void init(u32 cap)
{
    CHECK_EQ(med_reh_init(&reh, mem, sizeof(mem), cap), 0);
}

/* n blocks, block b filled with seed + b */
static void fill(u8 seed, u32 n)
{
    for (u32 b = 0; b < n; b++)
        memset(buf + b * BLK, seed + b, BLK);
}

TEST(med_reh_mem_bytes_1gib)
{
    CHECK_EQ(med_reh_mem_bytes(262144), 1073741824ull + 8388608ull);
}

TEST(med_reh_init_refuses_short_memory)
{
    CHECK_EQ(med_reh_init(&reh, mem, med_reh_mem_bytes(4) - 1, 4), -1);
}

TEST(med_reh_init_refuses_bad_capacity)
{
    CHECK_EQ(med_reh_init(&reh, mem, sizeof(mem), 0), -1);
    CHECK_EQ(med_reh_init(&reh, mem, ~0ull, 0x80000000u), -1);
}

TEST(med_reh_read_your_writes)
{
    init(8);
    fill(0x11, 3);
    CHECK_EQ(med_reh_write(&reh, 100, 3, buf), 0);
    for (u32 b = 0; b < 3; b++) {
        CHECK(med_reh_read_blk(&reh, 100 + b, out));
        CHECK_MEM(out, buf + b * BLK, BLK);
    }
    CHECK(!med_reh_read_blk(&reh, 103, out));
    CHECK_EQ(med_reh_stats(&reh)->writes, 1);
    CHECK_EQ(med_reh_stats(&reh)->blocks, 3);
}

TEST(med_reh_zero_block_no_page)
{
    init(8);
    memset(buf, 0, BLK);
    memset(out, 0xEE, BLK);
    CHECK_EQ(med_reh_write(&reh, 9, 1, buf), 0);
    CHECK(med_reh_read_blk(&reh, 9, out));
    CHECK_MEM(out, buf, BLK);
    CHECK_EQ(med_reh_stats(&reh)->used_pages, 0);
    CHECK_EQ(med_reh_stats(&reh)->zero_blocks, 1);
}

TEST(med_reh_rewrite_same_lba_one_page)
{
    init(8);
    fill(0x21, 1);
    CHECK_EQ(med_reh_write(&reh, 7, 1, buf), 0);
    fill(0x31, 1);
    CHECK_EQ(med_reh_write(&reh, 7, 1, buf), 0);
    CHECK_EQ(med_reh_stats(&reh)->used_pages, 1);
    CHECK(med_reh_read_blk(&reh, 7, out));
    CHECK_MEM(out, buf, BLK);
}

TEST(med_reh_zero_over_data_and_data_over_zero)
{
    init(8);
    fill(0x41, 1);
    CHECK_EQ(med_reh_write(&reh, 5, 1, buf), 0);
    memset(buf, 0, BLK);
    CHECK_EQ(med_reh_write(&reh, 5, 1, buf), 0);
    CHECK(med_reh_read_blk(&reh, 5, out));
    CHECK_MEM(out, buf, BLK);
    fill(0x51, 1);
    CHECK_EQ(med_reh_write(&reh, 5, 1, buf), 0);
    CHECK(med_reh_read_blk(&reh, 5, out));
    CHECK_MEM(out, buf, BLK);
    CHECK_EQ(med_reh_stats(&reh)->used_pages, 1);
}

TEST(med_reh_full_refuses_whole_command)
{
    init(4);
    fill(0x61, 3);
    CHECK_EQ(med_reh_write(&reh, 10, 3, buf), 0);
    fill(0x71, 2);
    CHECK_EQ(med_reh_write(&reh, 50, 2, buf), -1);
    CHECK(!med_reh_read_blk(&reh, 50, out));
    CHECK(!med_reh_read_blk(&reh, 51, out));
    CHECK_EQ(med_reh_stats(&reh)->used_pages, 3);
    CHECK_EQ(med_reh_stats(&reh)->full_refusals, 1);
}

TEST(med_reh_full_mixed_command_keeps_old_block)
{
    init(3);
    fill(0x61, 3);
    CHECK_EQ(med_reh_write(&reh, 10, 3, buf), 0);
    fill(0x71, 2);
    CHECK_EQ(med_reh_write(&reh, 12, 2, buf), -1); /* 12 exists, 13 needs a page */
    fill(0x61, 3);
    CHECK(med_reh_read_blk(&reh, 12, out));
    CHECK_MEM(out, buf + 2 * BLK, BLK);
    CHECK(!med_reh_read_blk(&reh, 13, out));
}

TEST(med_reh_lba_overflow_refused)
{
    init(4);
    fill(0x61, 3);
    CHECK_EQ(med_reh_write(&reh, UINT64_MAX, 1, buf), -1);
    CHECK_EQ(med_reh_write(&reh, UINT64_MAX - 1, 3, buf), -1);
    CHECK(!med_reh_read_blk(&reh, UINT64_MAX, out));
    CHECK(!med_reh_read_blk(&reh, 0, out));
    CHECK_EQ(med_reh_stats(&reh)->writes, 0);
    CHECK_EQ(med_reh_write(&reh, UINT64_MAX - 3, 3, buf), 0); /* UINT64_MAX itself has key 0, so the last usable LBA is one below */
}

TEST(med_reh_full_index_of_zero_blocks)
{
    init(2); /* 4 index slots, one stays free */
    memset(buf, 0, 3 * BLK);
    CHECK_EQ(med_reh_write(&reh, 20, 3, buf), 0);
    CHECK_EQ(med_reh_write(&reh, 30, 1, buf), -1);
    CHECK(!med_reh_read_blk(&reh, 30, out));
    CHECK_EQ(med_reh_stats(&reh)->full_refusals, 1);
}

TEST(med_reh_index_collisions)
{
    const u32 cap = 8;
    init(cap);
    for (u32 k = 0; k < cap; k++) {
        fill((u8)(0x80 + k), 1);
        CHECK_EQ(med_reh_write(&reh, (u64)k * 2 * cap, 1, buf), 0);
    }
    for (u32 k = 0; k < cap; k++) {
        fill((u8)(0x80 + k), 1);
        CHECK(med_reh_read_blk(&reh, (u64)k * 2 * cap, out));
        CHECK_MEM(out, buf, BLK);
    }
}

TEST(med_reh_flush_counts)
{
    init(2);
    med_reh_flush(&reh);
    CHECK_EQ(med_reh_stats(&reh)->flushes, 1);
}
