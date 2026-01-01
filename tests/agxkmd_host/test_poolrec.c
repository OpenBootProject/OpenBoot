// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* STALL.md: the pool free-list record carried across an in-place replace (core/agx_poolrec.c). Safety logic: an extent handed out twice, or one the descriptor still names,
 * would let a new allocation overwrite firmware-visible memory; every refusal path below must give 0 extents. */
#include <string.h>
#include "agx_test.h"
#include "agx_poolrec.h"

static struct agx_desc D;
static struct agx_poolrec R;
static struct agx_poolrec_ext out[AGX_POOLREC_MAX + 64];

static void desc_base(void)
{
    memset(&D, 0, sizeof D);
    D.detach_count = 7;
    D.pool_pa = 0x10000000ull;
    D.pool_bytes = 0x1000000ull;
    D.pool_used = 0x800000ull;
    D.pool_high = 0x900000ull;
}

static void rec_base(void)
{
    const struct agx_poolrec_ext fr[3] = {{0x200000, 0x4000}, {0x100000, 0x8000}, {0x400000, 0x10000}};

    agx_poolrec_build(&R, D.detach_count, D.pool_pa, D.pool_bytes, D.pool_used, D.pool_high, fr, 3);
}

TEST(poolrec_roundtrip_sorted_plus_tail)
{
    const char *why;
    unsigned n;

    desc_base();
    rec_base();
    n = agx_poolrec_take(&R, &D, 0x900000, out, sizeof out / sizeof out[0], &why);
    CHECK(why == NULL);
    CHECK_EQ(n, 4);
    CHECK_EQ(out[0].off, 0x100000);
    CHECK_EQ(out[1].off, 0x200000);
    CHECK_EQ(out[2].off, 0x400000);
    CHECK_EQ(out[3].off, 0x800000); /* [used, resume) */
    CHECK_EQ(out[3].bytes, 0x100000);
}

TEST(poolrec_refuses_foreign_or_damaged)
{
    const char *why;

    desc_base();
    rec_base();
    D.detach_count = 8; /* another detach */
    CHECK_EQ(agx_poolrec_take(&R, &D, 0x900000, out, sizeof out / sizeof out[0], &why), 0);
    CHECK(why != NULL);
    desc_base();
    D.pool_used = 0x810000; /* the pool moved */
    CHECK_EQ(agx_poolrec_take(&R, &D, 0x900000, out, sizeof out / sizeof out[0], &why), 0);
    CHECK(why != NULL);
    desc_base();
    R.e[1].bytes += 0x4000; /* damaged: crc */
    CHECK_EQ(agx_poolrec_take(&R, &D, 0x900000, out, sizeof out / sizeof out[0], &why), 0);
    CHECK(why != NULL);
    memset(&R, 0, sizeof R); /* never written (an older driver's descriptor page) */
    CHECK_EQ(agx_poolrec_take(&R, &D, 0x900000, out, sizeof out / sizeof out[0], &why), 0);
    CHECK(why != NULL);
}

TEST(poolrec_refuses_overlap_and_above_used)
{
    const struct agx_poolrec_ext ov[2] = {{0x100000, 0x8000}, {0x104000, 0x4000}};
    const struct agx_poolrec_ext hi[1] = {{0x7fc000, 0x8000}};
    const char *why;

    desc_base();
    agx_poolrec_build(&R, D.detach_count, D.pool_pa, D.pool_bytes, D.pool_used, D.pool_high, ov, 2);
    CHECK_EQ(agx_poolrec_take(&R, &D, 0x900000, out, sizeof out / sizeof out[0], &why), 0);
    CHECK(why != NULL);
    agx_poolrec_build(&R, D.detach_count, D.pool_pa, D.pool_bytes, D.pool_used, D.pool_high, hi, 1);
    CHECK_EQ(agx_poolrec_take(&R, &D, 0x900000, out, sizeof out / sizeof out[0], &why), 0);
    CHECK(why != NULL);
}

TEST(poolrec_cut_splits_and_trims)
{
    struct agx_poolrec_ext e[4] = {{0x0, 0x10000}, {0x20000, 0x10000}};
    unsigned n = 2;

    agx_poolrec_cut(e, &n, 4, 0x4000, 0x4000); /* inside the first: two pieces */
    CHECK_EQ(n, 3);
    CHECK_EQ(e[0].off, 0x0);
    CHECK_EQ(e[0].bytes, 0x4000);
    CHECK_EQ(e[1].off, 0x8000);
    CHECK_EQ(e[1].bytes, 0x8000);
    agx_poolrec_cut(e, &n, 4, 0x1c000, 0x8000); /* the head of the last */
    CHECK_EQ(n, 3);
    CHECK_EQ(e[2].off, 0x24000);
    CHECK_EQ(e[2].bytes, 0xc000);
    agx_poolrec_cut(e, &n, 4, 0x0, 0x100000); /* everything */
    CHECK_EQ(n, 0);
}

TEST(poolrec_cut_full_list_keeps_the_larger_piece)
{
    struct agx_poolrec_ext e[1] = {{0x0, 0x10000}};
    unsigned n = 1;

    agx_poolrec_cut(e, &n, 1, 0x4000, 0x4000);
    CHECK_EQ(n, 1);
    CHECK_EQ(e[0].off, 0x8000);
    CHECK_EQ(e[0].bytes, 0x8000);
}

TEST(poolrec_cut_refs_removes_descriptor_ranges)
{
    static struct agx_desc_rslots rs;
    const char *why;
    unsigned n;
    uint64_t gone;

    desc_base();
    rec_base();
    /* a KSM buffer inside a recorded hole, the slot block inside the tail, a parked slot's root page inside another hole, a buffer outside the pool */
    D.ksm_n = 1;
    D.ksm_b[0].pa = D.pool_pa + 0x200000;
    D.ksm_b[0].bytes = 0x4000;
    D.rslot_pa = D.pool_pa + 0x880000;
    D.rslot_bytes = 0x10000;
    D.fw_n_res = 1;
    D.fw_res[0].pa = 0x1;
    D.fw_res[0].bytes = 0x4000;
    memset(&rs, 0, sizeof rs);
    rs.magic = AGX_DESC_RSLOTS_MAGIC;
    rs.s[3].used = 1;
    rs.s[3].uat_root_pa = D.pool_pa + 0x404000;
    n = agx_poolrec_take(&R, &D, 0x900000, out, sizeof out / sizeof out[0], &why);
    CHECK(why == NULL);
    gone = agx_poolrec_cut_refs(out, &n, sizeof out / sizeof out[0], &D, &rs);
    CHECK_EQ(gone, 0x4000 + 0x10000 + 0x4000);
    for (unsigned i = 0; i < n; i++) {
        CHECK(!(out[i].off < 0x204000 && out[i].off + out[i].bytes > 0x200000));
        CHECK(!(out[i].off < 0x890000 && out[i].off + out[i].bytes > 0x880000));
        CHECK(!(out[i].off < 0x408000 && out[i].off + out[i].bytes > 0x404000));
    }
}

TEST(poolrec_build_keeps_the_largest_when_full)
{
    static struct agx_poolrec_ext fr[AGX_POOLREC_MAX + 2];
    unsigned i;

    desc_base();
    for (i = 0; i < AGX_POOLREC_MAX + 2; i++) {
        fr[i].off = (uint64_t)i * 0x8000;
        fr[i].bytes = 0x4000;
    }
    fr[AGX_POOLREC_MAX + 1].bytes = 0x8000 - 0x0; /* the last one is the largest */
    agx_poolrec_build(&R, D.detach_count, D.pool_pa, D.pool_bytes, 0x800000, 0x800000, fr, AGX_POOLREC_MAX + 2);
    CHECK_EQ(R.n, AGX_POOLREC_MAX);
    CHECK_EQ(R.dropped, 2);
    CHECK_EQ(R.dropped_bytes, 0x8000);
    CHECK_EQ(R.e[R.n - 1].off, (uint64_t)(AGX_POOLREC_MAX + 1) * 0x8000);
    for (i = 1; i < R.n; i++)
        CHECK(R.e[i - 1].off < R.e[i].off);
}
