// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* cpuperf_psc.c: PSC sequencer (design D§5.4.1, ). Fake PSC words, no hardware. */
#include "dbg_test.h"
#include "cpuperf_psc.h"
#include "fake_psc.h"
#include <string.h>

static const struct psc_cluster C0 = {0x210e20020ULL, 15};
static const struct psc_cluster C2 = {0x212e20020ULL, 20};

TEST(psc_compose_bits)
{
    CHECK_EQ(psc_compose(0x0000040000800086ULL, 4), 0x0000040002800086ULL);
    /* a new index replaces the old one, other bits stay */
    CHECK_EQ(psc_compose(0x1f, 0), 0x2000002ULL | 0);
    CHECK_EQ(psc_compose(0, 17), 0x2000013ULL);
}

TEST(psc_busy_no_write)
{
    struct fake_psc f;
    fake_psc_init(&f);
    f.w[0].val |= PSC_BUSY;
    u64 cur = 0;
    CHECK_EQ(psc_begin(fake_psc_io(&f), &C0, 3, &cur), PSC_BUSY_NOW);
    CHECK_EQ(f.nw, 0);
}

TEST(psc_apsc_pending_no_write)
{
    struct fake_psc f;
    fake_psc_init(&f);
    f.w[0].val |= PSC_APSC_PND;
    CHECK_EQ(psc_begin(fake_psc_io(&f), &C0, 3, NULL), PSC_BUSY_NOW);
    CHECK_EQ(f.nw, 0);
}

TEST(psc_convention_refuses)
{
    s32 bad[] = {0, 1, 17};
    for (int i = 0; i < 3; i++) {
        struct fake_psc f;
        fake_psc_init(&f);
        f.w[0].forced_low5 = bad[i];
        CHECK_EQ(psc_begin(fake_psc_io(&f), &C0, 3, NULL), PSC_CONVENTION);
        CHECK_EQ(f.nw, 0);
    }
    /* the edges of the window are accepted: 2 and nstates + 1 = 16 */
    struct fake_psc f;
    fake_psc_init(&f);
    f.w[0].forced_low5 = 2;
    CHECK_EQ(psc_begin(fake_psc_io(&f), &C0, 3, NULL), PSC_WRITTEN);
    fake_psc_init(&f);
    f.w[0].forced_low5 = 16;
    CHECK_EQ(psc_begin(fake_psc_io(&f), &C0, 3, NULL), PSC_WRITTEN);
}

TEST(psc_range)
{
    struct fake_psc f;
    fake_psc_init(&f);
    CHECK_EQ(psc_begin(fake_psc_io(&f), &C0, 15, NULL), PSC_RANGE);
    CHECK_EQ(f.nw, 0);
    CHECK_EQ(psc_begin(fake_psc_io(&f), &C0, 14, NULL), PSC_WRITTEN);
    fake_psc_init(&f);
    CHECK_EQ(psc_begin(fake_psc_io(&f), &C2, 19, NULL), PSC_WRITTEN);
    CHECK_EQ(psc_begin(fake_psc_io(&f), &C2, 20, NULL), PSC_RANGE);
}

TEST(psc_nstates_limit)
{
    struct fake_psc f;
    static const struct psc_cluster big = {0x210e20020ULL, 31};
    static const struct psc_cluster ok = {0x210e20020ULL, 30};
    static const struct psc_cluster zero = {0x210e20020ULL, 0};
    fake_psc_init(&f);
    CHECK_EQ(psc_begin(fake_psc_io(&f), &big, 30, NULL), PSC_RANGE);
    CHECK_EQ(f.nw, 0);
    CHECK_EQ(psc_begin(fake_psc_io(&f), &zero, 0, NULL), PSC_RANGE);
    CHECK_EQ(f.nw, 0);
    CHECK_EQ(psc_begin(fake_psc_io(&f), &ok, 29, NULL), PSC_WRITTEN);
    CHECK_EQ(f.nw, 1);
    CHECK_EQ(f.wlog[0].v & 0x1f, 31);
}

TEST(psc_noop)
{
    struct fake_psc f;
    fake_psc_init(&f); /* [4:0] = 6 = idx 4 + 2 */
    CHECK_EQ(psc_begin(fake_psc_io(&f), &C0, 4, NULL), PSC_NOOP);
    CHECK_EQ(f.nw, 0);
}

TEST(psc_write_pending_done)
{
    struct fake_psc f;
    fake_psc_init(&f);
    f.w[0].val = 0x0000040000800006ULL; /* [4:0] = 6, bit 23 and bit 42 set, bit 7 clear */
    f.w[0].busy_reads = 2;
    u64 cur = 0, before = f.w[0].val;
    CHECK_EQ(psc_begin(fake_psc_io(&f), &C0, 2, &cur), PSC_WRITTEN);
    CHECK_EQ(cur, before);
    CHECK_EQ(f.nw, 1);
    CHECK_EQ(f.wlog[0].pa, 0x210e20020ULL);
    CHECK_EQ(f.wlog[0].v, psc_compose(before, 2));
    CHECK(f.wlog[0].v & PSC_B23); /* bit 23 preserved */
    CHECK_EQ(psc_check(fake_psc_io(&f), &C0, 2), PSC_PENDING);
    CHECK_EQ(psc_check(fake_psc_io(&f), &C0, 2), PSC_PENDING);
    CHECK_EQ(psc_check(fake_psc_io(&f), &C0, 2), PSC_DONE);
}

TEST(psc_mismatch)
{
    struct fake_psc f;
    fake_psc_init(&f);
    f.w[1].mismatch = true;
    const struct psc_cluster c1 = {0x211e20020ULL, 15};
    CHECK_EQ(psc_begin(fake_psc_io(&f), &c1, 2, NULL), PSC_WRITTEN);
    CHECK_EQ(psc_check(fake_psc_io(&f), &c1, 2), PSC_MISMATCH);
}

TEST(psc_allowlist_refuses_cpm)
{
    u64 bad[] = {0x210e440f8ULL, 0x211e440f8ULL, 0x212e440f8ULL, 0x210e20028ULL};
    struct fake_psc f;
    fake_psc_init(&f);
    for (int i = 0; i < 4; i++) {
        struct psc_cluster c = {bad[i], 15};
        CHECK(!psc_addr_allowed(bad[i]));
        CHECK_EQ(psc_begin(fake_psc_io(&f), &c, 2, NULL), PSC_REFUSED);
        CHECK_EQ(psc_check(fake_psc_io(&f), &c, 2), PSC_REFUSED);
        CHECK_EQ(fake_psc_reads_of(&f, bad[i]), 0);
        CHECK_EQ(fake_psc_writes_of(&f, bad[i]), 0);
    }
    CHECK_EQ(f.nr, 0);
    CHECK_EQ(f.nw, 0);
    CHECK(psc_addr_allowed(0x210e20020ULL));
    CHECK(psc_addr_allowed(0x211e20020ULL));
    CHECK(psc_addr_allowed(0x212e20020ULL));
    CHECK(!psc_addr_allowed(0));
    CHECK(!psc_addr_allowed(0x210e20021ULL));
}

/* The dry store takes a struct psc_dry as ctx and the fake takes a struct fake_psc: a combined ctx
 * whose first member is the psc_dry lets one io use both. */
struct both {
    struct psc_dry d; /* must stay first: psc_dry_wr64 gets the ctx unchanged */
    struct fake_psc f;
};

static u64 both_rd(void *ctx, u64 pa)
{
    struct both *b = ctx;
    return fake_psc_io(&b->f)->rd64(&b->f, pa);
}

TEST(psc_dry_counts)
{
    struct both b;
    memset(&b, 0, sizeof(b));
    fake_psc_init(&b.f);
    struct psc_io io = {both_rd, psc_dry_wr64, &b};
    u64 cur = 0;
    CHECK_EQ(psc_begin(&io, &C0, 2, &cur), PSC_REFUSED);
    CHECK_EQ(b.d.would_write, 1);
    CHECK_EQ(b.d.last_pa, 0x210e20020ULL);
    CHECK_EQ(b.d.last_val, psc_compose(cur, 2));
    CHECK_EQ(b.f.nw, 0); /* nothing reached the fake word */
    CHECK_EQ(b.f.w[0].val, 6);
}
