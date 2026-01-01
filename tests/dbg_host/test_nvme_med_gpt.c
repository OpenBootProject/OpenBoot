// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* nvme_med_gpt.c: the staging of a GPT written in several commands, the verdict before any hardware step, the backup-then-primary commit,
 * the revert on FLUSH or 5 s, and the latch on a hardware failure. The disk is the 11 blocks of a struct gpt_raw. */
#include <string.h>
#include "dbg_test.h"
#include "gpt_fixture.h"
#include "nvme_med_gpt.h"

#define NSZE 0xE8F5C29ull
#define BLK 4096
#define B 0xE8F5C24ull /* backup array; the backup header is B + 4 */

static const struct gpt_win W = {GFX_WIN_FIRST, GFX_WIN_LAST};

static struct gpt_raw ref, tgt, disk;
static struct med_gpt g;
static char why[64];

/* ref: Apple only. tgt: the same with the four Windows entries. disk: what the hardware holds. */
static void setup(void)
{
    static struct gpt_view v;
    gfx_m5(&ref, &v, false);
    gfx_m5(&tgt, &v, true);
    disk = ref;
    med_gpt_init(&g, &ref, W);
}

/* the guest writes n blocks at lba, with the bytes of src */
static enum med_gpt_wr wr(const struct gpt_raw *src, u64 lba, u32 n, u64 now)
{
    int i = gpt_raw_index(src, lba);
    return med_gpt_write(&g, lba, n, src->blk[i], now, why, sizeof(why));
}

/* the hardware runs one step on the fake disk; false on a read-back mismatch */
static bool apply(const struct med_gpt_step *s)
{
    for (u32 k = 0; !s->flush && k < s->n; k++) {
        int i = gpt_raw_index(&disk, s->lba + k);
        if (s->verify && memcmp(disk.blk[i], s->src + (u64)k * BLK, BLK))
            return false;
        if (!s->verify)
            memcpy(disk.blk[i], s->src + (u64)k * BLK, BLK);
    }
    return true;
}

static bool disk_has_a_table(void)
{
    static struct gpt_view v;
    static u8 scratch[16384 + 4096];
    CHECK_EQ(gpt_read(gfx_rd, &disk, 4096, NSZE, &v, scratch, sizeof(scratch)), 0);
    return (v.pri_hdr_ok && v.pri_arr_ok) || (v.bak_hdr_ok && v.bak_arr_ok);
}

TEST(med_gpt_orders_same_commit)
{
    static const struct {
        u64 lba;
        u32 n;
    } order[4][4] = {
        {{1, 1}, {2, 4}, {B + 4, 1}, {B, 4}}, /* headers before entries, primary first */
        {{0, 6}, {B, 5}, {0, 0}, {0, 0}},     /* PMBR, header and array in one command, then the backup */
        {{B, 4}, {B + 4, 1}, {2, 4}, {1, 1}}, /* backup first */
        {{B + 4, 1}, {1, 1}, {B, 4}, {2, 4}},
    };
    static const struct {
        u64 lba;
        u32 n;
        bool flush, verify;
    } want[6] = {{.lba = B, .n = 4}, {.lba = B + 4, .n = 1}, {.flush = true}, {.lba = 1, .n = 5}, {.flush = true}, {.lba = 1, .n = 5, .verify = true}};
    struct med_gpt_step s;

    for (u32 o = 0; o < 4; o++) {
        setup();
        u32 last = order[o][3].n ? 3 : 1;
        for (u32 i = 0; i <= last; i++)
            CHECK_EQ(wr(&tgt, order[o][i].lba, order[o][i].n, 100 + i), i == last ? MGW_COMMIT : MGW_STAGED);
        for (u32 i = 0; i < 6; i++) {
            CHECK(med_gpt_commit_next(&g, &s));
            CHECK_EQ(s.lba, want[i].lba);
            CHECK_EQ(s.n, want[i].n);
            CHECK_EQ(s.flush, want[i].flush);
            CHECK_EQ(s.verify, want[i].verify);
            if (!s.flush)
                CHECK_MEM(s.src, tgt.blk[gpt_raw_index(&tgt, s.lba)], s.n * BLK);
            med_gpt_commit_done(&g, true);
        }
        CHECK(!med_gpt_commit_next(&g, &s));
    }
}

TEST(med_gpt_mixed_span_refused)
{
    u8 out[BLK];
    setup();
    CHECK_EQ(wr(&tgt, 5, 2, 1), MGW_REFUSED); /* the last primary-array block and the first Apple one */
    CHECK_STR(why, "mixed");
    CHECK_EQ(wr(&tgt, 0xE8F5C23, 2, 1), MGW_REFUSED); /* the last usable LBA and the first backup-array one */
    CHECK_STR(why, "mixed");
    CHECK(!med_gpt_read(&g, 5, out));
    CHECK_EQ(med_gpt_stats(&g)->staged, 0);
}

TEST(med_gpt_commit_order)
{
    struct med_gpt_step s;
    static const u64 lbas[6] = {B, B + 4, 0, 1, 0, 1};
    setup();
    CHECK_EQ(wr(&tgt, 0, 6, 1), MGW_STAGED);
    CHECK_EQ(wr(&tgt, B, 5, 2), MGW_COMMIT);
    for (u32 i = 0; i < 6; i++) {
        CHECK(med_gpt_commit_next(&g, &s));
        CHECK_EQ(s.lba, lbas[i]);
        CHECK(apply(&s));
        CHECK(disk_has_a_table());
        med_gpt_commit_done(&g, true);
    }
    CHECK_MEM(disk.blk[1], tgt.blk[1], 10 * BLK);
    CHECK_EQ(med_gpt_stats(&g)->commits, 1);
    CHECK_EQ(wr(&tgt, 0, 6, 3), MGW_NOOP); /* the reference is now the new table */
}

TEST(med_gpt_commit_hw_error_latches)
{
    struct med_gpt_step s;
    setup();
    CHECK_EQ(wr(&tgt, 0, 6, 1), MGW_STAGED);
    CHECK_EQ(wr(&tgt, B, 5, 2), MGW_COMMIT);
    for (u32 i = 0; i < 3; i++) {
        CHECK(med_gpt_commit_next(&g, &s));
        CHECK(apply(&s));
        med_gpt_commit_done(&g, true);
    }
    CHECK(med_gpt_commit_next(&g, &s)); /* the primary write fails and never reaches the disk */
    CHECK_EQ(s.lba, 1);
    med_gpt_commit_done(&g, false);
    CHECK_MEM(disk.blk[1], ref.blk[1], 5 * BLK);
    CHECK(disk_has_a_table());
    CHECK(med_gpt_stats(&g)->latched_off);
    CHECK_EQ(med_gpt_stats(&g)->hw_err, 1);
    CHECK(!med_gpt_commit_next(&g, &s));
    CHECK_EQ(wr(&tgt, 0, 6, 3), MGW_REFUSED);
    CHECK_STR(why, "latched");
}

TEST(med_gpt_read_back_mismatch_latches)
{
    struct med_gpt_step s;
    setup();
    CHECK_EQ(wr(&tgt, 0, 6, 1), MGW_STAGED);
    CHECK_EQ(wr(&tgt, B, 5, 2), MGW_COMMIT);
    for (u32 i = 0; i < 5; i++) {
        CHECK(med_gpt_commit_next(&g, &s));
        CHECK(apply(&s));
        med_gpt_commit_done(&g, true);
    }
    disk.blk[3][0] ^= 1; /* the disk returns other bytes than were written */
    CHECK(med_gpt_commit_next(&g, &s));
    CHECK(s.verify);
    CHECK(!apply(&s));
    med_gpt_commit_done(&g, false);
    CHECK(med_gpt_stats(&g)->latched_off);
    CHECK_EQ(med_gpt_stats(&g)->commits, 0);
}

TEST(med_gpt_write_during_commit_refused)
{
    setup();
    CHECK_EQ(wr(&tgt, 0, 6, 1), MGW_STAGED);
    CHECK_EQ(wr(&tgt, B, 5, 2), MGW_COMMIT);
    CHECK_EQ(wr(&tgt, 1, 1, 3), MGW_REFUSED);
    CHECK_STR(why, "busy");
}

TEST(med_gpt_one_copy_flush_reverts)
{
    u8 out[BLK];
    setup();
    CHECK_EQ(wr(&tgt, 0, 6, 1), MGW_STAGED); /* only the primary: the backup still holds the old table */
    CHECK(med_gpt_read(&g, 2, out));
    med_gpt_flush(&g);
    CHECK_EQ(med_gpt_stats(&g)->reverts_flush, 1);
    CHECK(!med_gpt_read(&g, 2, out));
}

TEST(med_gpt_one_copy_timeout_reverts)
{
    u8 out[BLK];
    setup();
    CHECK_EQ(wr(&tgt, 0, 6, 1000000), MGW_STAGED);
    med_gpt_tick(&g, 5999999);
    CHECK(med_gpt_read(&g, 2, out));
    med_gpt_tick(&g, 6000000);
    CHECK_EQ(med_gpt_stats(&g)->reverts_timeout, 1);
    CHECK(!med_gpt_read(&g, 2, out));
    CHECK_EQ(wr(&tgt, 0, 6, 9000000), MGW_STAGED);
    med_gpt_tick(&g, 8000000); /* the clock stepped back */
    CHECK_EQ(med_gpt_stats(&g)->reverts_timeout, 2);
}

TEST(med_gpt_read_your_writes)
{
    u8 out[BLK];
    setup();
    CHECK_EQ(wr(&tgt, 2, 1, 1), MGW_STAGED);
    CHECK(med_gpt_read(&g, 2, out));
    CHECK_MEM(out, tgt.blk[2], BLK);
    CHECK(!med_gpt_read(&g, 0xA000100, out));
    med_gpt_flush(&g);
    CHECK(!med_gpt_read(&g, 2, out));
}

TEST(med_gpt_refused_reverts)
{
    u8 out[BLK];
    setup();
    tgt.blk[2][128 + 40] ^= 1; /* Apple slot 1 gets another last LBA, in both copies, with valid CRCs */
    tgt.blk[6][128 + 40] ^= 1;
    gfx_recrc(&tgt);
    CHECK_EQ(wr(&tgt, 0, 6, 1), MGW_STAGED);
    CHECK_EQ(wr(&tgt, B, 5, 2), MGW_REFUSED);
    CHECK_STR(why, "apple-slot 1");
    for (u32 i = 0; i < GPT_RAW_LBAS; i++)
        CHECK(!med_gpt_read(&g, gpt_raw_lba(B, B + 4, i), out));
    CHECK(!med_gpt_commit_next(&g, &(struct med_gpt_step){0}));
}

TEST(med_gpt_noop_identical)
{
    setup();
    CHECK_EQ(wr(&ref, 0, 6, 1), MGW_NOOP);
    CHECK_EQ(wr(&ref, B, 5, 2), MGW_NOOP);
    CHECK_EQ(med_gpt_stats(&g)->noops, 2);
    CHECK(!med_gpt_commit_next(&g, &(struct med_gpt_step){0}));
}
