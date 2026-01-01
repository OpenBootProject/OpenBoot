// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* smc_proto.c: read-only SMC message codec, reply decode, FourCC. */
#include "dbg_test.h"
#include "smc_proto.h"
#include <string.h>

TEST(enc_read_key_mtpl)
{
    u64 c = 0;
    CHECK_EQ(smc_enc_read_key(smc_fourcc("mTPL"), 4, &c), 0);
    CHECK_EQ(c, 0x6d54504c00040010ULL);
    CHECK_EQ(smc_with_id(c, 3), 0x6d54504c00043010ULL);
    CHECK_EQ(smc_with_id(smc_with_id(c, 3), 0), c);
    CHECK_EQ(smc_with_id(c, 0x1f), smc_with_id(c, 0xf));
}

TEST(enc_by_index)
{
    u64 c = 0;
    CHECK_EQ(smc_enc_get_key_by_index(5, &c), 0);
    CHECK_EQ(c, 0x0000000500000012ULL);
}

TEST(enc_key_info)
{
    u64 c = 0;
    CHECK_EQ(smc_enc_get_key_info(smc_fourcc("#KEY"), &c), 0);
    CHECK_EQ(c, 0x234b455900000013ULL);
}

TEST(enc_size_bounds)
{
    u64 c = 0x55;
    CHECK_EQ(smc_enc_read_key(1, 0, &c), SMC_PROTO_EINVAL);
    CHECK_EQ(smc_enc_read_key(1, 121, &c), SMC_PROTO_EINVAL);
    CHECK_EQ(c, 0x55);
    CHECK_EQ(smc_enc_read_key(1, 1, &c), 0);
    CHECK_EQ(smc_enc_read_key(1, 32, &c), 0);
    CHECK_EQ((c >> 16) & 0xffff, 32);
    CHECK_EQ(smc_enc_read_key(1, 120, &c), 0);
    CHECK_EQ((c >> 16) & 0xffff, 120);
}

TEST(allowlist_exact)
{
    for (u32 op = 0; op < 256; op++) {
        bool want = op == 0x10 || op == 0x12 || op == 0x13;
        CHECK_EQ(smc_op_allowed((u8)op), want);
    }
    CHECK(!smc_op_allowed(0x11));
    CHECK(!smc_op_allowed(0x17));
    CHECK(!smc_op_allowed(0x20));
}

TEST(dec_reply)
{
    struct smc_reply r;
    smc_dec_reply(0x1234567800041a00ULL, &r);
    CHECK_EQ(r.result, 0);
    CHECK_EQ(r.id, 1);
    CHECK_EQ(r.size_raw, 4);
    CHECK_EQ(r.value, 0x12345678);
    CHECK(!smc_reply_is_notification(&r));
    smc_dec_reply(0x0000000000000018ULL, &r);
    CHECK_EQ(r.result, 0x18);
    CHECK(smc_reply_is_notification(&r));
}

TEST(by_index_name)
{
    char s[5];
    smc_fourcc_str(smc_key_from_index_value(0x4c50546d), s);
    CHECK_STR(s, "mTPL");
}

TEST(fourcc_roundtrip)
{
    char s[5];
    smc_fourcc_str(smc_fourcc("TC0P"), s);
    CHECK_STR(s, "TC0P");
    u32 k = 0x41004a7fu;
    smc_fourcc_str(k, s);
    CHECK_STR(s, "A?J?");
    CHECK_EQ(smc_fourcc("abcd"), 0x61626364);
}

TEST(small_data)
{
    u8 o[4] = {0xee, 0xee, 0xee, 0xee};
    smc_small_data(0x44332211, 2, o);
    CHECK_EQ(o[0], 0x11);
    CHECK_EQ(o[1], 0x22);
    CHECK_EQ(o[2], 0xee);
    CHECK_EQ(o[3], 0xee);
    smc_small_data(0x44332211, 9, o);
    CHECK_EQ(o[3], 0x44);
}

TEST(reply_len_low_byte)
{
    struct smc_reply r;
    smc_dec_reply(0x42360000ull << 32 | 0x7f04ull << 16, &r);
    CHECK_EQ(smc_reply_len(&r), 4);
    smc_dec_reply(0x0000ull << 16, &r);
    CHECK_EQ(smc_reply_len(&r), 0);
    smc_dec_reply(0x0102ull << 16, &r);
    CHECK_EQ(smc_reply_len(&r), 2);
}
