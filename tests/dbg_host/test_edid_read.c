// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* edid_read.h: the E-DDC chunk / segment / offset planner, the block checksum and the extension count (synthetic EDID only). */
#include "dbg_test.h"

#include "edid_read.h"

#include <string.h>

/* synthetic EDID of `ext` extension blocks: header, a counted pattern, byte 126 = ext, valid checksums */
static void synth(uint8_t *e, unsigned ext)
{
    unsigned b, i;

    for (b = 0; b <= ext; b++) {
        uint8_t s = 0;

        for (i = 0; i < 127; i++)
            e[b * 128 + i] = (uint8_t)(b * 31 + i * 7 + 3);
        e[b * 128 + 126] = b == 0 ? (uint8_t)ext : (uint8_t)(b * 31 + 126 * 7 + 3);
        for (i = 0; i < 127; i++)
            s = (uint8_t)(s + e[b * 128 + i]);
        e[b * 128 + 127] = (uint8_t)(0 - s);
    }
}

/* one request: kind, i2c, segment, offset, len */
static int req_is(unsigned nblocks, unsigned i, int kind, unsigned i2c, unsigned seg, unsigned off, unsigned len)
{
    struct edid_req r;

    if (edid_plan(nblocks, i, &r))
        return 0;
    return r.kind == kind && r.i2c == i2c && r.segment == seg && r.offset == off && r.len == len;
}

TEST(plan_1_block)
{
    unsigned i;

    CHECK_EQ(edid_plan_count(1), 8u);
    for (i = 0; i < 8; i++)
        CHECK(req_is(1, i, EDID_REQ_RD, 0x50, 0, i * 16, 16));
    CHECK(!req_is(1, 8, EDID_REQ_RD, 0x50, 0, 0, 16)); /* out of range */
}

TEST(plan_2_blocks)
{
    unsigned i;

    CHECK_EQ(edid_plan_count(2), 16u);
    CHECK(req_is(2, 7, EDID_REQ_RD, 0x50, 0, 112, 16));
    CHECK(req_is(2, 8, EDID_REQ_RD, 0x50, 0, 128, 16)); /* block 1: offset byte 128, still segment 0, no segment write */
    CHECK(req_is(2, 15, EDID_REQ_RD, 0x50, 0, 240, 16));
    for (i = 0; i < 16; i++) {
        struct edid_req r;

        CHECK_EQ(edid_plan(2, i, &r), 0);
        CHECK_EQ(r.kind, EDID_REQ_RD);
    }
}

TEST(plan_4_blocks)
{
    CHECK_EQ(edid_plan_count(4), 8u + 8u + 16u + 16u);
    /* block 2 = requests 16..31: segment write 0x30 (seg 1) then read at offset 0, 16, ... */
    CHECK(req_is(4, 16, EDID_REQ_SEG_WR, 0x30, 1, 0, 1));
    CHECK(req_is(4, 17, EDID_REQ_RD, 0x50, 1, 0, 16));
    CHECK(req_is(4, 18, EDID_REQ_SEG_WR, 0x30, 1, 0, 1));
    CHECK(req_is(4, 19, EDID_REQ_RD, 0x50, 1, 16, 16));
    CHECK(req_is(4, 31, EDID_REQ_RD, 0x50, 1, 112, 16));
    /* block 3: the second half of segment 1 */
    CHECK(req_is(4, 32, EDID_REQ_SEG_WR, 0x30, 1, 0, 1));
    CHECK(req_is(4, 33, EDID_REQ_RD, 0x50, 1, 128, 16));
    CHECK(req_is(4, 47, EDID_REQ_RD, 0x50, 1, 240, 16));
    CHECK(!req_is(4, 48, EDID_REQ_RD, 0x50, 1, 0, 16));
}

TEST(plan_6_blocks)
{
    unsigned i, nr = 0, nw = 0;
    struct edid_req r;

    CHECK_EQ(edid_plan_count(6), 8u + 8u + 4 * 16u);
    for (i = 0; i < edid_plan_count(6); i++) {
        CHECK_EQ(edid_plan(6, i, &r), 0);
        if (r.kind == EDID_REQ_SEG_WR) {
            nw++;
            CHECK_EQ(r.i2c, 0x30);
            CHECK_EQ(r.len, 1);
            CHECK(r.segment >= 1 && r.segment <= 2);
        } else {
            nr++;
            CHECK_EQ(r.i2c, 0x50);
            CHECK_EQ(r.len, 16);
        }
    }
    CHECK_EQ(nr, 48u); /* 768 bytes in 16-byte reads */
    CHECK_EQ(nw, 32u);
    CHECK(req_is(6, 48, EDID_REQ_SEG_WR, 0x30, 2, 0, 1)); /* block 4 = requests 48..63: segment 2, offsets 0.. */
    CHECK(req_is(6, 49, EDID_REQ_RD, 0x50, 2, 0, 16));
    CHECK(req_is(6, 65, EDID_REQ_RD, 0x50, 2, 128, 16)); /* block 5 = requests 64..79 */
    CHECK(req_is(6, 79, EDID_REQ_RD, 0x50, 2, 240, 16));
    CHECK(!req_is(6, 80, EDID_REQ_RD, 0x50, 2, 0, 16));
}

TEST(plan_per_block_matches_whole)
{
    unsigned b, i, k = 0;
    struct edid_req a, c;

    for (b = 0; b < EDID_MAX_BLOCKS; b++)
        for (i = 0; i < edid_plan_block_count(b); i++, k++) {
            CHECK_EQ(edid_plan_block(b, i, &a), 0);
            CHECK_EQ(edid_plan(EDID_MAX_BLOCKS, k, &c), 0);
            CHECK(!memcmp(&a, &c, sizeof a));
        }
    CHECK_EQ(k, edid_plan_count(EDID_MAX_BLOCKS));
    CHECK(edid_plan_block(8, 0, &a) != 0);
    CHECK(edid_plan_block(1, 8, &a) != 0);
    CHECK(edid_plan_block(2, 16, &a) != 0);
}

TEST(checksum)
{
    uint8_t e[1024];
    unsigned b;

    synth(e, 7);
    for (b = 0; b < 8; b++)
        CHECK(edid_block_sum_ok(e + b * 128));
    e[5 * 128 + 40] ^= 1;
    CHECK(!edid_block_sum_ok(e + 5 * 128));
    CHECK(edid_block_sum_ok(e + 4 * 128));
    memset(e, 0, 128);
    CHECK(edid_block_sum_ok(e)); /* all zero sums to zero: the caller also checks the header */
}

TEST(ext_count)
{
    uint8_t e[1024];

    synth(e, 5);
    CHECK_EQ(edid_ext_count(e), 5u);
    e[126] = 0;
    CHECK_EQ(edid_ext_count(e), 0u);
    e[126] = 7;
    CHECK_EQ(edid_ext_count(e), 7u);
    e[126] = 8;
    CHECK_EQ(edid_ext_count(e), 7u);
    e[126] = 0xff;
    CHECK_EQ(edid_ext_count(e), 7u);
    CHECK_EQ(edid_plan_count(1 + edid_ext_count(e)), 112u); /* 1024 bytes: 8 + 8 + 6 * 16 requests */
}
