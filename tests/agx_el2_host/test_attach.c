// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests of the persistent descriptor of `agxfw detach` / `agxfw attach` (win/gpu/agxkmd/core/agx_attach.c): the pure logic only (seal, check, checksum, version and layout refusal,
 * the kick-queue timestamp read-back). The capture / adopt round trip over the live structures is the hardware test. */
#include <string.h>
#include "agx_test.h"
#include "agx_attach.h"

static struct agx_desc d;

static void fresh(void)
{
    memset(&d, 0, sizeof d);
    d.boot_word = 818941774;
    d.roles_up = 3;
    d.pool_pa = 0x1000ecb0000ull;
    d.pool_bytes = 0xd180000;
    d.pool_high = 0xabcc100;
    d.mm_n = 47;
    d.layout_id = agx_attach_layout_id();
    agx_desc_seal(&d);
}

TEST(a_sealed_descriptor_checks_out) {
    const char *why = "x";

    fresh();
    CHECK_EQ(agx_desc_check(&d, agx_attach_layout_id(), &why), 0);
    CHECK(why == NULL);
    CHECK_EQ(d.magic, AGX_DESC_MAGIC);
    CHECK_EQ(d.version, AGX_DESC_VERSION);
    CHECK_EQ(d.size, sizeof d);
}

TEST(an_all_zero_block_is_absent) {
    const char *why = NULL;

    memset(&d, 0, sizeof d);
    CHECK_EQ(agx_desc_check(&d, agx_attach_layout_id(), &why), 1);
    CHECK_STR(why, "bad magic");
    CHECK_EQ(agx_desc_check(NULL, agx_attach_layout_id(), &why), 1);
}

TEST(no_single_flipped_bit_survives_the_checksum) {
    unsigned survived = 0;

    fresh();
    for (size_t i = 0; i < sizeof d; i++)
        for (unsigned bit = 0; bit < 8; bit += 7) { /* the lowest and the highest bit of every byte */
            ((uint8_t *)&d)[i] ^= (uint8_t)(1u << bit);
            survived += agx_desc_check(&d, agx_attach_layout_id(), NULL) == 0;
            ((uint8_t *)&d)[i] ^= (uint8_t)(1u << bit);
        }
    CHECK_EQ(survived, 0);
    CHECK_EQ(agx_desc_check(&d, agx_attach_layout_id(), NULL), 0); /* restored */
}

TEST(a_flipped_byte_in_the_body_is_a_checksum_error) {
    const char *why = NULL;

    fresh();
    ((uint8_t *)&d)[0x100] ^= 0x40;
    CHECK_EQ(agx_desc_check(&d, agx_attach_layout_id(), &why), 4);
    CHECK_STR(why, "checksum mismatch");
}

TEST(an_unknown_version_is_refused_even_with_a_valid_checksum) {
    const char *why = NULL;

    fresh();
    d.version = AGX_DESC_VERSION + 1;
    d.crc = 0;
    d.crc = agx_desc_crc(&d);
    CHECK_EQ(agx_desc_check(&d, agx_attach_layout_id(), &why), 2);
    CHECK_STR(why, "unknown version");
}

TEST(a_wrong_size_and_a_wrong_layout_are_refused) {
    const char *why = NULL;

    fresh();
    d.size = (uint32_t)sizeof d + 8;
    d.crc = 0;
    d.crc = agx_desc_crc(&d);
    CHECK_EQ(agx_desc_check(&d, agx_attach_layout_id(), &why), 3);
    fresh();
    d.layout_id ^= 1;
    d.crc = 0;
    d.crc = agx_desc_crc(&d);
    CHECK_EQ(agx_desc_check(&d, agx_attach_layout_id(), &why), 5);
    CHECK_STR(why, "built for a different structure layout");
}

TEST(the_crc_ignores_its_own_field_only) {
    fresh();
    {
        const uint32_t c = d.crc;

        d.crc = 0xdeadbeef;
        CHECK_EQ(agx_desc_crc(&d), c);
        d.crc = c;
    }
    d.detach_count++;
    CHECK(agx_desc_crc(&d) != d.crc);
}

TEST(the_layout_id_is_stable_and_nonzero) {
    CHECK(agx_attach_layout_id() != 0);
    CHECK_EQ(agx_attach_layout_id(), agx_attach_layout_id());
}

static void entry(uint8_t *q, unsigned slot, uint64_t ts, unsigned qid)
{
    uint64_t w = 2 | ts << 2 | (uint64_t)qid << 42;

    for (unsigned k = 0; k < 8; k++)
        q[(size_t)slot * 0x200 + k] = (uint8_t)(w >> (8 * k));
}

TEST(the_next_timestamp_is_read_back_from_the_queue_entries) {
    static uint8_t q[256 * 0x200];
    uint64_t last = 99;

    memset(q, 0, sizeof q);
    CHECK_EQ(agx_attach_ts_scan(q, 256, 0x200, &last), 1); /* nothing ever kicked */
    CHECK_EQ(last, 0);
    entry(q, 1, 1, 0);
    entry(q, 2, 2, 0);
    entry(q, 3, 3, 0);
    CHECK_EQ(agx_attach_ts_scan(q, 256, 0x200, &last), 4);
    CHECK_EQ(last, 3);
    /* the queue wrapped: slot 5 holds ts 261, the older slots 6.. still hold their first lap */
    entry(q, 5, 261, 0);
    entry(q, 6, 6, 0);
    CHECK_EQ(agx_attach_ts_scan(q, 256, 0x200, &last), 262);
    CHECK_EQ(last, 261);
    /* an entry whose timestamp does not belong to its slot is not one of ours (stale or foreign) */
    entry(q, 9, 1000, 0);
    CHECK_EQ(agx_attach_ts_scan(q, 256, 0x200, &last), 262);
    CHECK(agx_attach_ts_scan(NULL, 256, 0x200, &last) == 1);
}
