// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The scratch stage 2 of "monitor cpuscan" is a pure function of plain memory: one descriptor of the shape. */
#include "dbg_test.h"
#include <stdio.h>
#include <string.h>
#include "s2probe.h"
#include <stdlib.h>
#include "el2_guest_cfg.h"

#define TABLE_ADDR 0x0000fffffffff000ULL

TEST(shapes_have_the_expected_leaf) {
    static u64 buf[S2PROBE_BUF_SIZE / 8] ALIGNED(SZ_64K);
    struct s2probe_cfg c;
    u64 ipa = 0x10004000000ULL;

    CHECK(s2probe_build(S2P_4K_L2BLK, buf, ipa, &c));
    CHECK_EQ(c.vtcr, 0x80033557);                   /* today's EL2_GUEST_VTCR */
    CHECK_EQ(s2probe_leaf(S2P_4K_L2BLK, &c, ipa) & 3, 1);                /* block */
    CHECK_EQ(s2probe_leaf(S2P_4K_L2BLK, &c, ipa) & ~0xfffULL & 0xfffffffff000ULL, ipa & ~0x1fffffULL);
    CHECK(s2probe_build(S2P_4K_L3PG, buf, ipa, &c));
    CHECK_EQ(s2probe_leaf(S2P_4K_L3PG, &c, ipa) & 3, 3);
    CHECK(s2probe_build(S2P_16K_L2BLK, buf, ipa, &c));
    CHECK_EQ(c.vtcr, 0x8003B597);                   /* TG0 16K, SL0 = start level 1, T0SZ 23 */
    CHECK_EQ(s2probe_leaf(S2P_16K_L2BLK, &c, ipa) & 3, 1);
    CHECK_EQ(s2probe_leaf(S2P_16K_L2BLK, &c, ipa) & TABLE_ADDR, ipa & ~0x1ffffffULL);
    CHECK_EQ(s2probe_leaf(S2P_16K_L2BLK, &c, ipa) & 0x7fc, 0x7fcULL); /* AF | SH | S2AP | MemAttr 0xf */
    CHECK(s2probe_build(S2P_4K_L2BLK_DEV, buf, 0x200000000ULL, &c));
    CHECK_EQ(s2probe_leaf(S2P_4K_L2BLK_DEV, &c, 0x200000000ULL) & (0xfULL << 2), 0x1ULL << 2);
    CHECK(!s2probe_build(S2P_NSHAPES, buf, ipa, &c));
}

TEST(the_other_shapes_and_the_refusals) {
    static u64 buf[S2PROBE_BUF_SIZE / 8] ALIGNED(SZ_64K);
    struct s2probe_cfg c = {1, 2};
    u64 ipa = 0x10004123000ULL;

    CHECK(s2probe_build(S2P_4K_L1BLK, buf, ipa, &c));
    CHECK_EQ(s2probe_leaf(S2P_4K_L1BLK, &c, ipa) & 3, 1);
    CHECK_EQ(s2probe_leaf(S2P_4K_L1BLK, &c, ipa) & TABLE_ADDR, ipa & ~0x3fffffffULL);
    CHECK_EQ(s2probe_leaf(S2P_4K_L1BLK, &c, ipa + (1ULL << 30)), 0); /* the next gigabyte is unmapped */
    CHECK(s2probe_build(S2P_16K_L3PG, buf, ipa, &c));
    CHECK_EQ(c.vtcr, 0x8003B597);
    CHECK_EQ(s2probe_leaf(S2P_16K_L3PG, &c, ipa) & 3, 3);
    CHECK_EQ(s2probe_leaf(S2P_16K_L3PG, &c, ipa) & TABLE_ADDR, ipa & ~0x3fffULL);
    CHECK_EQ(s2probe_leaf(S2P_16K_L3PG, &c, ipa + 0x4000), 0);
    CHECK(s2probe_build(S2P_4K_L3PG, buf, ipa, &c));
    CHECK_EQ(s2probe_leaf(S2P_4K_L3PG, &c, ipa) & TABLE_ADDR, ipa & ~0xfffULL);
    CHECK_EQ(s2probe_leaf(S2P_4K_L3PG, &c, ipa) & (3ULL << 8), 3ULL << 8); /* inner-shareable */
    CHECK_EQ(s2probe_leaf(S2P_4K_L3PG, &c, ipa) & (1ULL << 10), 1ULL << 10); /* AF */

    c = (struct s2probe_cfg){1, 2};
    CHECK(!s2probe_build(S2P_4K_L2BLK, buf, 1ULL << 41, &c));
    CHECK(!s2probe_build(S2P_4K_L2BLK, buf + 0x800 / 8, ipa, &c)); /* not 16 KiB aligned */
    CHECK(!s2probe_build(S2P_16K_L2BLK, buf + 0x2000 / 8, ipa, &c));
    CHECK_EQ(c.vtcr, 1);
    CHECK_EQ(c.vttbr, 2);
    CHECK_EQ(strcmp(s2probe_name(S2P_16K_L3PG), "16k-l3pg"), 0);
    CHECK_EQ(strcmp(s2probe_name(S2P_4K_L1BLK), "4k-l1blk"), 0);
    CHECK_EQ(strcmp(s2probe_name(S2P_NSHAPES), "?"), 0);
}

/* The image is PIE and loaded at a base that is only 16 KiB aligned (observed: scratch at 0x10004c24000). */
TEST(every_shape_builds_at_a_16k_aligned_base) {
    static u64 raw[2 * S2PROBE_BUF_SIZE / 8] ALIGNED(SZ_64K);
    static const u32 offs[] = {0x4000, 0x8000, 0xc000}; /* 16 KiB aligned, not 64 KiB aligned */

    for (u32 o = 0; o < sizeof offs / sizeof offs[0]; o++) {
        u64 *buf = raw + offs[o] / 8;
        u64 ipa = 0x10004000000ULL + S2PROBE_FREE_OFF; /* a host pointer is outside the 41-bit space */

        CHECK(((uintptr_t)buf & (SZ_64K - 1)) != 0);
        for (int sh = 0; sh < S2P_4K_PROD_BOOT; sh++) {
            struct s2probe_cfg c = {0, 0};
            u64 a = s2probe_ipa((enum s2probe_shape)sh, ipa);

            bool ok = s2probe_build((enum s2probe_shape)sh, buf, a, &c);

            CHECK(ok);
            if (!ok)
                continue;
            CHECK_EQ(c.vttbr, (u64)(uintptr_t)buf);
            CHECK(s2probe_leaf((enum s2probe_shape)sh, &c, a) != 0);
        }
    }
}

TEST(the_run_time_alignment_and_the_refusal_reasons) {
    static u64 raw[2 * S2PROBE_BUF_SIZE / 8] ALIGNED(SZ_64K);
    /* a 16 KiB base, and bases off it by 8 bytes either way (an 8-byte-aligned heap block) */
    static const u32 offs[] = {0, 0x4000, 0x8000, 0xc000, 8, 0x3ff8, 0x4008, 0x7ff8, 0xc008};
    u64 ipa = 0x10004000000ULL;

    /* scratch_raw of cpuscan.c has S2PROBE_RAW_SIZE bytes: the aligned buffer fits whatever the base is */
    for (u32 k = 0; k < sizeof offs / sizeof offs[0]; k++) {
        u64 *r = raw + offs[k] / 8, *b = s2probe_align(r);
        struct s2probe_cfg c;

        CHECK_EQ((uintptr_t)b & (S2PROBE_ALIGN - 1), 0);
        CHECK(b >= r);
        CHECK((uintptr_t)b - (uintptr_t)r < S2PROBE_ALIGN);
        CHECK((uintptr_t)b + S2PROBE_BUF_SIZE <= (uintptr_t)r + S2PROBE_RAW_SIZE);
        CHECK_EQ(s2probe_align(b), b);
        CHECK(s2probe_reject(S2P_4K_L2BLK, b, ipa) == NULL);
        CHECK(s2probe_build(S2P_16K_L3FULL, b, ipa, &c)); /* the largest user of the buffer */
        CHECK_EQ(c.vttbr, (u64)(uintptr_t)b);
    }
    CHECK_EQ(strcmp(s2probe_reject(S2P_NSHAPES, raw, ipa), "shape"), 0);
    CHECK_EQ(strcmp(s2probe_reject(S2P_4K_L2BLK, raw + 0x800 / 8, ipa), "align"), 0);
    CHECK_EQ(strcmp(s2probe_reject(S2P_4K_L2BLK, raw, 1ULL << 41), "ipa"), 0);
    CHECK_EQ(strcmp(s2probe_reject(S2P_4K_PROD_OWN, raw, ipa), "prod"), 0);
}

/* cpuscan prints nobuild=<reason> for what s2probe_reject names and never builds around it: build and reject agree. */
TEST(build_refuses_exactly_what_reject_names) {
    static u64 raw[2 * S2PROBE_BUF_SIZE / 8] ALIGNED(SZ_64K);
    u64 *b = raw;
    const u64 ipas[] = {0x10004940000ULL, 0x200000000ULL, 1ULL << 41};
    const u64 *bufs[] = {b, b + 0x800 / 8, b + 0x4000 / 8}; /* aligned, 0x800 off, aligned */

    for (int sh = -1; sh <= S2P_NSHAPES; sh++)
        for (u32 i = 0; i < 3; i++)
            for (u32 k = 0; k < 3; k++) {
                struct s2probe_cfg c = {1, 2};
                bool ok = s2probe_build((enum s2probe_shape)sh, (u64 *)bufs[k], ipas[i], &c);

                CHECK_EQ(ok, s2probe_reject((enum s2probe_shape)sh, bufs[k], ipas[i]) == NULL);
                if (!ok) {
                    CHECK_EQ(c.vtcr, 1);
                    CHECK_EQ(c.vttbr, 2);
                }
            }
}

TEST(group_shapes_fill_their_neighbours) {
    static u64 raw[S2PROBE_RAW_SIZE / 8];
    u64 *buf = s2probe_align(raw), *l2 = buf + SZ_16K / 8;
    u64 ipa = 0x10004940000ULL;                 /* L2 index 36, its 32 MiB group is 32..47 */
    struct s2probe_cfg c;
    CHECK(s2probe_build(S2P_4K_L2X16, buf, ipa, &c));
    for (u32 i = 0; i < 512; i++)
        CHECK_EQ(l2[i] != 0, i >= 32 && i < 48);
    CHECK_EQ(l2[33], 0x10004200000ULL | 0x7fd);
    CHECK(s2probe_build(S2P_4K_L2X15, buf, ipa, &c));
    CHECK_EQ(l2[37], 0);
    CHECK_EQ(l2[36] & 3, 1);
    CHECK(s2probe_build(S2P_4K_L2C16, buf, ipa, &c));
    CHECK_EQ(l2[40] & BIT(52), BIT(52));
    CHECK(s2probe_build(S2P_4K_L2FULL, buf, ipa, &c));
    CHECK_EQ(l2[511], 0x1003FE00000ULL | 0x7fd);
    CHECK(s2probe_build(S2P_4K_L2BLK_32A, buf, s2probe_ipa(S2P_4K_L2BLK_32A, ipa), &c));
    CHECK_EQ(s2probe_leaf(S2P_4K_L2BLK_32A, &c, 0x10004000000ULL), 0x10004000000ULL | 0x7fd);
    CHECK(s2probe_build(S2P_16K_L3FULL, buf, ipa, &c));
    CHECK_EQ(s2probe_leaf(S2P_16K_L3FULL, &c, 0x10005ffc000ULL), 0x10005ffc000ULL | 0x7ff);
    CHECK(!s2probe_build(S2P_4K_PROD_OWN, buf, ipa, &c));
}

/* The group shapes differ from each other only in the one property each is there to test. */
TEST(group_shapes_differ_in_one_property) {
    static u64 raw[S2PROBE_RAW_SIZE / 8];
    u64 *buf = s2probe_align(raw), *l2 = buf + SZ_16K / 8;
    u64 ipa = 0x10004940000ULL, x16[512];
    struct s2probe_cfg c;

    CHECK(s2probe_build(S2P_4K_L2X16, buf, ipa, &c));
    memcpy(x16, l2, sizeof x16);
    CHECK(s2probe_build(S2P_4K_L2X15, buf, ipa, &c));
    for (u32 i = 0; i < 512; i++)
        CHECK_EQ(l2[i], i == 37 ? 0 : x16[i]);
    CHECK(s2probe_build(S2P_4K_L2C16, buf, ipa, &c));
    for (u32 i = 0; i < 512; i++)
        CHECK_EQ(l2[i], x16[i] | (x16[i] ? BIT(52) : 0));
    CHECK(s2probe_build(S2P_4K_L2FULL, buf, ipa, &c));
    for (u32 i = 32; i < 48; i++)
        CHECK_EQ(l2[i], x16[i]); /* the full table holds the group's blocks unchanged */
    CHECK(s2probe_build(S2P_4K_L2X15, buf, ipa ^ BIT(21), &c)); /* the odd neighbour: index 37 is the walked one */
    CHECK_EQ(l2[36], 0);
    CHECK(l2[37] != 0);
    CHECK_EQ(c.vtcr, 0x80033557);
}

TEST(prod_shapes_walk_the_production_map) {
    struct el2_s2 *s = aligned_alloc(SZ_16K, sizeof *s);
    struct s2probe_cfg c;
    CHECK(s2probe_build_prod(s, &c));
    CHECK_EQ(c.vtcr, EL2_GUEST_VTCR);
    CHECK_EQ(c.vttbr, (u64)(uintptr_t)s->l1);
    CHECK_EQ(s2probe_leaf(S2P_4K_PROD_OWN, &c, 0x10004940000ULL), 0x10004800000ULL | 0x7fd);
    CHECK_EQ(s2probe_leaf(S2P_4K_PROD_DEV, &c, 0x200000000ULL) & 0xfffffffff003ULL, 0x200000001ULL);
    CHECK_EQ(s2probe_hcr(S2P_CTX_GUEST), 0x32480000039ULL);
    CHECK_EQ(s2probe_hcr(S2P_CTX_BARE), 0x480000001ULL);
    CHECK(s2probe_is_prod(S2P_4K_PROD_BOOT) && !s2probe_is_prod(S2P_4K_L2FULL));
    free(s);
}

TEST(prod_build_needs_a_16k_aligned_table_and_walks_beyond_the_map_end) {
    struct el2_s2 *s = aligned_alloc(SZ_16K, sizeof *s);
    struct s2probe_cfg c = {1, 2};

    CHECK(!s2probe_build_prod((struct el2_s2 *)((char *)s + 8), &c));
    CHECK_EQ(c.vtcr, 1);
    CHECK_EQ(c.vttbr, 2);
    CHECK(s2probe_build_prod(s, &c));
    CHECK_EQ(s2probe_leaf(S2P_4K_PROD_OWN, &c, EL2_S2_DRAM_END), 0);       /* no L1 entry above the DRAM window */
    CHECK_EQ(s2probe_leaf(S2P_4K_PROD_OWN, &c, 1ULL << 41), 0);            /* outside the 41-bit space */
    CHECK(s2probe_leaf(S2P_4K_PROD_OWN, &c, EL2_S2_DRAM_END - 1) != 0);
    free(s);
}

TEST(names_contexts_and_ipas) {
    CHECK_EQ(strcmp(s2probe_name(S2P_4K_L2BLK_32A), "4k-l2blk-32a"), 0);
    CHECK_EQ(strcmp(s2probe_name(S2P_16K_L3FULL), "16k-l3full"), 0);
    CHECK_EQ(strcmp(s2probe_name(S2P_4K_PROD_BOOT), "4k-prod-boot"), 0);
    CHECK_EQ(strcmp(s2probe_name(S2P_4K_PROD_DEV), "4k-prod-dev"), 0);
    for (int sh = 0; sh < S2P_NSHAPES; sh++)
        CHECK(strcmp(s2probe_name((enum s2probe_shape)sh), "?") != 0);
    CHECK_EQ(strcmp(s2probe_ctx_name(S2P_CTX_BARE), "bare"), 0);
    CHECK_EQ(strcmp(s2probe_ctx_name(S2P_CTX_GUEST), "guest"), 0);
    CHECK_EQ(strcmp(s2probe_ctx_name(S2P_NCTX), "?"), 0);
    CHECK_EQ(s2probe_ipa(S2P_4K_L2BLK_DEV, 0x10004940000ULL), 0x200000000ULL);
    CHECK_EQ(s2probe_ipa(S2P_4K_PROD_DEV, 0x10004940000ULL), 0x200000000ULL);
    CHECK_EQ(s2probe_ipa(S2P_4K_L2BLK_32A, 0x10004940000ULL), 0x10004000000ULL);
    CHECK_EQ(s2probe_ipa(S2P_4K_PROD_OWN, 0x10004940000ULL), 0x10004940000ULL);
    CHECK_EQ(S2P_FIRST_PROD_SET, S2P_4K_L2BLK_32A);
    CHECK(s2probe_is_16k(S2P_16K_L3FULL) && s2probe_is_16k(S2P_16K_L2BLK) && !s2probe_is_16k(S2P_4K_L2C16));
}

static void fill_rows(struct s2probe_row rows[S2P_NSHAPES][S2P_NCTX])
{
    for (int i = 0; i < S2P_NSHAPES; i++)
        for (int x = 0; x < S2P_NCTX; x++)
            rows[i][x] = (struct s2probe_row){.r = 0xa05, .w = 0xa05, .leaf = 0x10004800000ULL | 0x7fd,
                                              .vtcr = i == S2P_16K_L3FULL ? 0x8003b597 : 0x80033557,
                                              .hcr = s2probe_hcr((enum s2probe_ctx)x)};
}

TEST(prod_reply_lines) {
    struct s2probe_row rows[S2P_NSHAPES][S2P_NCTX];
    char out[2048];
    u32 len;

    fill_rows(rows);
    rows[S2P_4K_L2C16][S2P_CTX_GUEST].r = 0xff10004940000b80ULL;
    rows[S2P_4K_L2C16][S2P_CTX_GUEST].w = 0xff10004940000b81ULL;
    len = s2probe_format_prod(15, rows, out, sizeof out);
    CHECK_EQ(len, strlen(out));
    CHECK(strncmp(out, "cpuscan cpu=15 set=prod vtcr4=0x80033557 vtcr16=0x8003b597 hcr_bare=0x480000001 "
                       "hcr_guest=0x32480000039\ns2shape cpu=15 shape=4k-l2blk-32a ctx=bare leaf=0x100048007fd r=0xa05\n"
                       "s2shape cpu=15 shape=4k-l2blk-32a ctx=guest leaf=0x100048007fd r=0xa05\n",
                  strlen("cpuscan cpu=15 set=prod vtcr4=0x80033557 vtcr16=0x8003b597 hcr_bare=0x480000001 "
                         "hcr_guest=0x32480000039\ns2shape cpu=15 shape=4k-l2blk-32a ctx=bare leaf=0x100048007fd r=0xa05\n"
                         "s2shape cpu=15 shape=4k-l2blk-32a ctx=guest leaf=0x100048007fd r=0xa05\n")) == 0);
    CHECK(strstr(out, "\ns2shape cpu=15 shape=4k-l2blk-32a ctx=bare leaf=0x100048007fd r=0xa05\n"));
    CHECK(strstr(out, "shape=16k-l3full ctx=guest leaf=0x100048007fd r=0xa05\n"));
    CHECK(strstr(out, "shape=4k-l2c16 ctx=guest leaf=0x100048007fd r=0xff10004940000b80 w=0xff10004940000b81\n"));
    CHECK(!strstr(out, "vtcr=")); /* every readback equals the first row's */
    CHECK(!strstr(out, "hcr="));
    CHECK(len < sizeof out);
    {
        u32 n = 0;

        for (const char *p = out; (p = strchr(p, '\n')); p++)
            n++;
        CHECK_EQ(n, 18); /* 9 prod-set shapes x 2 contexts */
    }
}

TEST(prod_reply_readback_differences_and_nobuild) {
    struct s2probe_row rows[S2P_NSHAPES][S2P_NCTX];
    char out[2048];

    fill_rows(rows);
    /* the production table could not be allocated: no readback of those rows, the references come from the others */
    for (int x = 0; x < S2P_NCTX; x++) {
        rows[S2P_4K_PROD_BOOT][x].nobuild = "alloc";
        rows[S2P_4K_PROD_OWN][x].nobuild = "alloc";
        rows[S2P_4K_PROD_DEV][x].nobuild = "align";
    }
    rows[S2P_4K_L2X16][S2P_CTX_BARE].vtcr = 0x80033556;   /* differs from the 4 KiB reference */
    rows[S2P_4K_L2X15][S2P_CTX_GUEST].hcr = 0x1234;       /* differs from the guest reference */
    rows[S2P_16K_L3FULL][S2P_CTX_GUEST].vtcr = 0xdead;    /* faulted before the readback */
    s2probe_format_prod(1, rows, out, sizeof out);
    CHECK(strstr(out, "s2shape cpu=1 shape=4k-prod-boot ctx=bare nobuild=alloc\n"));
    CHECK(strstr(out, "s2shape cpu=1 shape=4k-prod-own ctx=guest nobuild=alloc\n"));
    CHECK(strstr(out, "s2shape cpu=1 shape=4k-prod-dev ctx=guest nobuild=align"));
    CHECK(!strstr(out, "nobuild=alloc r="));
    CHECK(strstr(out, "shape=4k-l2x16 ctx=bare leaf=0x100048007fd r=0xa05 vtcr=0x80033556\n"));
    CHECK(strstr(out, "shape=4k-l2x15 ctx=guest leaf=0x100048007fd r=0xa05 hcr=0x1234\n"));
    CHECK(strstr(out, "shape=16k-l3full ctx=guest leaf=0x100048007fd r=0xa05 vtcr=0xdead\n"));
    CHECK(strstr(out, "vtcr16=0x8003b597")); /* the reference is the first 16 KiB row (bare), not the faulted one */

    /* nothing built at all: the readbacks print 0, no row line prints a value */
    for (int i = S2P_FIRST_PROD_SET; i < S2P_NSHAPES; i++)
        for (int x = 0; x < S2P_NCTX; x++)
            rows[i][x].nobuild = "shape";
    s2probe_format_prod(1, rows, out, sizeof out);
    CHECK(strncmp(out, "cpuscan cpu=1 set=prod vtcr4=0x0 vtcr16=0x0 hcr_bare=0x0 hcr_guest=0x0\n", 70) == 0);
}

/* The reply holds 2048 bytes; a reply that does not fit ends at a line boundary with a marker line. */
TEST(prod_reply_budget_and_truncation) {
    struct s2probe_row rows[S2P_NSHAPES][S2P_NCTX];
    char out[2048], small[300];
    u32 len, lines = 0;

    fill_rows(rows);
    for (int i = S2P_FIRST_PROD_SET; i < S2P_NSHAPES; i++)
        for (int x = 0; x < S2P_NCTX; x++)
            rows[i][x].r = rows[i][x].w = 0xff10004940000b80ULL;
    len = s2probe_format_prod(15, rows, out, sizeof out);
    CHECK(len < 1800); /* the typical successful reply, w equal to r, leaves room to spare */
    CHECK(!strstr(out, "truncated"));
    CHECK(strstr(out, "shape=4k-prod-dev ctx=guest"));
    for (int i = S2P_FIRST_PROD_SET; i < S2P_NSHAPES; i++)
        for (int x = 0; x < S2P_NCTX; x++) {
            rows[i][x].w = 0xff10004940000b81ULL;
            rows[i][x].vtcr = 0x80033556 + (u64)i;
            rows[i][x].hcr = 0x32480000039ULL + (u64)i + 1;
        }
    len = s2probe_format_prod(15, rows, out, sizeof out);
    CHECK_EQ(len, strlen(out));
    CHECK(len <= sizeof out - 1);
    /* the worst case does not fit: whole rows only, then the marker, and the last row before it is complete */
    CHECK(strstr(out, "\ncpuscan: truncated") == out + len - strlen("\ncpuscan: truncated"));
    for (const char *p = out; (p = strstr(p, "\ns2shape cpu=15 ")); p++)
        lines++;
    CHECK(lines >= 14 && lines < 18);
    {
        char *marker = strstr(out, "\ncpuscan: truncated");
        char *prev = marker;

        while (prev > out && strncmp(prev, "\ns2shape", 9) != 0)
            prev--;
        CHECK(strstr(prev, " hcr=0x") && strstr(prev, " hcr=0x") < marker); /* the row before the marker ends in its last field */
    }
    len = s2probe_format_prod(15, rows, small, sizeof small);
    CHECK_EQ(len, strlen(small));
    CHECK(len < sizeof small);
    CHECK_EQ(strcmp(small + len - 19, "\ncpuscan: truncated"), 0);
    CHECK(strchr(small, '\n')); /* a header fits in 300 bytes and no row line is cut mid-field */
    len = s2probe_format_prod(15, rows, small, 30); /* not even the header fits: only the marker */
    CHECK_EQ(strcmp(small, "cpuscan: truncated"), 0);
    CHECK_EQ(len, strlen(small));
    len = s2probe_format_prod(15, rows, small, 5); /* below the marker: cut hard, still terminated */
    CHECK_EQ(len, strlen(small));
    CHECK(len <= 4);
    CHECK_EQ(s2probe_put(small, 5, 5, "x"), 5); /* a full buffer takes nothing */
}

/* A row whose msr or readback faulted is never the reference of the header. */
TEST(prod_reply_dead_readbacks_are_not_references) {
    struct s2probe_row rows[S2P_NSHAPES][S2P_NCTX];
    char out[2048];

    fill_rows(rows);
    rows[S2P_4K_L2BLK_32A][S2P_CTX_BARE].vtcr = 0xdead;
    rows[S2P_4K_L2BLK_32A][S2P_CTX_BARE].hcr = 0xdead;
    s2probe_format_prod(6, rows, out, sizeof out);
    CHECK(strstr(out, "set=prod vtcr4=0x80033557 vtcr16=0x8003b597 hcr_bare=0x480000001 hcr_guest=0x32480000039\n"));
    CHECK(strstr(out, "shape=4k-l2blk-32a ctx=bare leaf=0x100048007fd r=0xa05 vtcr=0xdead hcr=0xdead\n"));
}
