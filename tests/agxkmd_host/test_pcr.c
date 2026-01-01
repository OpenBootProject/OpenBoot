// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* core/agx_pcr.c: the persistent crumb ring of the installed-Windows log (append, wrap, adoption by a later driver instance, sequence continuity, formatting from a given seq). */
#include <stdio.h>
#include <string.h>
#include "agx_test.h"
#include "agx_pcr.h"

static uint8_t ring[AGX_PCR_BYTES];

static uint32_t put(struct agx_pcr *r, const char *t)
{
    return agx_pcr_append(r, t, strlen(t), 1500);
}

TEST(fresh_ring_starts_at_seq_0_inst_1)
{
    struct agx_pcr r;

    memset(ring, 0xa5, sizeof ring);
    CHECK_EQ(agx_pcr_adopt(&r, ring, sizeof ring), 0);
    CHECK_EQ(agx_pcr_next_seq(ring), 0u);
    CHECK_EQ(agx_pcr_inst(ring), 1u);
    CHECK(agx_pcr_valid(ring, sizeof ring));
    CHECK_EQ(r.nslots, (AGX_PCR_BYTES - AGX_PCR_HDR) / AGX_PCR_REC);
    CHECK_EQ(put(&r, "first"), 0u);
    CHECK_EQ(put(&r, "second\n"), 1u);
    CHECK_EQ(agx_pcr_next_seq(ring), 2u);
}

TEST(second_instance_appends_and_continues_the_sequence)
{
    struct agx_pcr r, r2;
    char out[4096];
    uint32_t next;

    memset(ring, 0, sizeof ring);
    agx_pcr_adopt(&r, ring, sizeof ring);
    put(&r, "from instance one");
    put(&r, "and more");
    CHECK_EQ(agx_pcr_adopt(&r2, ring, sizeof ring), 1); /* the earlier lines are kept */
    CHECK_EQ(agx_pcr_inst(ring), 2u);
    CHECK_EQ(put(&r2, "from instance two"), 2u);
    CHECK_EQ(agx_pcr_adopt(&r2, ring, sizeof ring), 1);
    CHECK_EQ(put(&r2, "from instance three"), 3u);
    agx_pcr_format(ring, sizeof ring, 0, out, sizeof out, &next);
    CHECK(strstr(out, "000000 i1 1.500 from instance one\n") != NULL);
    CHECK(strstr(out, "000002 i2 1.500 from instance two\n") != NULL);
    CHECK(strstr(out, "000003 i3 1.500 from instance three\n") != NULL);
    CHECK_EQ(next, 4u);
}

TEST(a_garbage_or_resized_image_is_cleared_not_adopted)
{
    struct agx_pcr r;
    uint8_t half[0x8000];

    agx_pcr_adopt(&r, ring, sizeof ring);
    put(&r, "x");
    memcpy(half, ring, sizeof half); /* a ring of another size: the slot count in its header does not fit */
    CHECK_EQ(agx_pcr_adopt(&r, half, sizeof half), 0);
    CHECK_EQ(agx_pcr_next_seq(half), 0u);
    memset(half, 0x55, sizeof half);
    CHECK_EQ(agx_pcr_adopt(&r, half, sizeof half), 0);
    CHECK_EQ(agx_pcr_adopt(&r, half, 40), 0); /* too small: unarmed */
    CHECK(r.buf == NULL);
    CHECK_EQ(agx_pcr_append(&r, "a", 1, 0), 0xffffffffu);
}

TEST(the_ring_wraps_dropping_the_oldest_and_keeps_counting)
{
    struct agx_pcr r;
    char line[32], out[1 << 16];
    uint32_t next, ns, i, oldest;

    agx_pcr_adopt(&r, ring, sizeof ring);
    memset(ring + 8, 0, 4); /* seq back to 0 for a clean count (header only) */
    ns = r.nslots;
    for (i = 0; i < ns + 10; i++) {
        snprintf(line, sizeof line, "line %u", i);
        CHECK_EQ(put(&r, line), i);
    }
    CHECK_EQ(agx_pcr_next_seq(ring), ns + 10);
    oldest = agx_pcr_oldest_seq(ring, sizeof ring);
    CHECK_EQ(oldest, 10u);
    agx_pcr_format(ring, sizeof ring, 0, out, sizeof out, &next); /* from 0: clamped to the oldest */
    CHECK(strstr(out, " line 9\n") == NULL);
    CHECK(strstr(out, "000010 i") == out);
    CHECK_EQ(next >= 10, 1);
}

TEST(format_after_a_seq_and_chunking_continue_without_gaps_or_repeats)
{
    struct agx_pcr r;
    char out[400], all[1 << 16];
    uint32_t next = 0, i, from, total = 0;
    size_t n;

    agx_pcr_adopt(&r, ring, sizeof ring);
    memset(ring, 0, AGX_PCR_HDR); /* start over: invalid on purpose, adopt clears */
    agx_pcr_adopt(&r, ring, sizeof ring);
    for (i = 0; i < 50; i++) {
        char t[24];

        snprintf(t, sizeof t, "n%u", i);
        put(&r, t);
    }
    n = agx_pcr_format(ring, sizeof ring, 40, all, sizeof all, &next);
    CHECK_EQ(next, 50u);
    CHECK(strstr(all, "000040 ") == all);
    CHECK(strstr(all, "000039 ") == NULL);
    CHECK_EQ(n, strlen(all));
    /* a small buffer takes whole lines only and says where to go on */
    from = 0;
    while (from != 50) {
        n = agx_pcr_format(ring, sizeof ring, from, out, sizeof out, &next);
        CHECK(n > 0);
        CHECK(out[n - 1] == '\n');
        CHECK_EQ(next > from, 1);
        total += (uint32_t)(next - from);
        from = next;
    }
    CHECK_EQ(total, 50u);
}

TEST(long_and_control_text_is_cut_and_sanitised)
{
    struct agx_pcr r;
    char big[300], out[512];
    uint32_t next;

    agx_pcr_adopt(&r, ring, sizeof ring);
    memset(ring, 0, AGX_PCR_HDR);
    agx_pcr_adopt(&r, ring, sizeof ring);
    memset(big, 'z', sizeof big);
    big[299] = 0;
    put(&r, big);
    put(&r, "a\rb\tc");
    agx_pcr_format(ring, sizeof ring, 0, out, sizeof out, &next);
    CHECK(strstr(out, "a?b\tc\n") != NULL);
    CHECK(strlen(out) < 2 * (AGX_PCR_TEXT + 40));
}

TEST(a_torn_slot_is_skipped)
{
    struct agx_pcr r;
    char out[512];
    uint32_t next;
    uint8_t *rec;

    agx_pcr_adopt(&r, ring, sizeof ring);
    memset(ring, 0, AGX_PCR_HDR);
    agx_pcr_adopt(&r, ring, sizeof ring);
    put(&r, "good0");
    put(&r, "torn1");
    put(&r, "good2");
    rec = ring + AGX_PCR_HDR + 1 * AGX_PCR_REC;
    memset(rec, 0xff, 4); /* a writer was in the middle of this slot */
    agx_pcr_format(ring, sizeof ring, 0, out, sizeof out, &next);
    CHECK(strstr(out, "good0") != NULL);
    CHECK(strstr(out, "torn1") == NULL);
    CHECK(strstr(out, "good2") != NULL);
    CHECK_EQ(next, 3u);
}
