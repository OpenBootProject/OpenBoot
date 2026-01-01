// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dbg_pmp_m5b.c: the pure policy of `monitor pmp-m5b` (PMP_M5B=1, non-RELEASE builds), stage M5B of the PMP start design
 * The layout check pins the M5A-validated live image
 * (span off/size, head prefix); the whole-image CRC is not a gate (the KC boot changed it with only the two
 * per-boot tags). The span parse walks the tags with the M5A grammar and requires the exact M5A structure: 58 tags
 * in the pmp_m5b_m5a_tags key/size/value sequence, GKTS (tag 0) and ECAP (tag 37) payloads excepted; it derives
 * the write set: at most the two 32-bit payloads DIDB=0x0000000c and DIVD=0x00000001, each stored only when its
 * current LE value differs, every other tag untouched. The dart check requires the four M5A-observed words exactly.
 * No IO here: the firmware binding in dbg_mon.c supplies the guarded reads, the at most two stores, the DART
 * adoption and rtkit_boot_bounded. */
#include "dbg_test.h"
#include "dbg/dbg_pmp_m5b.h"
#include "pmp_m5a_span.h"
#include <stdio.h>
#include <string.h>

/* the M5A-validated live layout (the M5A hardware result): span words, head prefix; the CRC is not an argument */
TEST(pmp_m5b_layout_accepts_m5a)
{
    static const u8 head[64] = {0xa5, 0x00, 0x00, 0x14};
    u8 body[64];

    CHECK_EQ(pmp_m5b_layout_check(0x79670, 0x311, head, sizeof head), 0);
    /* bytes past the 4-byte prefix are image body and are not pinned */
    memset(body, 0, sizeof body);
    body[0] = 0xa5;
    body[1] = 0;
    body[2] = 0;
    body[3] = 0x14;
    body[4] = 0xff;
    CHECK_EQ(pmp_m5b_layout_check(0x79670, 0x311, body, sizeof body), 0);
}

TEST(pmp_m5b_layout_refuses)
{
    static const u8 head[64] = {0xa5, 0x00, 0x00, 0x14};

    CHECK(pmp_m5b_layout_check(0x79671, 0x311, head, sizeof head) != 0); /* offset moved */
    CHECK(pmp_m5b_layout_check(0x79670, 0x310, head, sizeof head) != 0); /* size moved */
    CHECK(pmp_m5b_layout_check(0x79670, 0x311, head, 3) != 0);            /* head too short */
    CHECK(pmp_m5b_layout_check(0x79670, 0x311, NULL, 64) != 0);           /* no head */
    {
        u8 bad[64] = {0xa5, 0x00, 0x00, 0x15};

        CHECK(pmp_m5b_layout_check(0x79670, 0x311, bad, sizeof bad) != 0); /* head prefix */
    }
}

/* the planted span is exactly the M5A observation: the raw values and the KC per-boot values both pass */
TEST(pmp_m5b_span_accepts_m5a_and_kc)
{
    u8 span[DBG_PMP_M5B_SPAN_SIZE];
    struct pmp_m5b_plan plan;

    pmp_m5a_span_plant(span, PMP_M5A_GKTS, PMP_M5A_ECAP);
    CHECK_EQ(pmp_m5b_span_parse(span, sizeof span, &plan), 0);
    CHECK_EQ(plan.ntags, DBG_PMP_M5B_NTAGS);
    /* the KC boot: only GKTS/ECAP payloads moved (and the whole-image CRC, which is not a span property) */
    pmp_m5a_span_plant(span, PMP_M5A_KC_GKTS, PMP_M5A_KC_ECAP);
    CHECK_EQ(pmp_m5b_span_parse(span, sizeof span, &plan), 0);
    CHECK_EQ(plan.ntags, DBG_PMP_M5B_NTAGS);
}

/* the regression of the pmp-m5b-layout refusal (tag 10): a span built from the probe's own tag lines, each payload
 * hex string taken as the byte string it is (memory order), is the M5A layout. The table must not be a re-typed
 * integer reading of that text. */
static u32 probe_span_build(u8 *span)
{
    u32 off = 0;

    for (u32 i = 0; i < 58; i++) {
        const char *h = pmp_m5a_probe_rows[i].hex;
        u32 size = pmp_m5a_probe_rows[i].size;

        memcpy(span + off, pmp_m5a_probe_rows[i].key, 4);
        span[off + 4] = (u8)size;
        span[off + 5] = span[off + 6] = span[off + 7] = 0;
        for (u32 k = 0; k < size; k++) {
            unsigned b = 0;

            sscanf(h + 2 * k, "%2x", &b);
            span[off + 8 + k] = (u8)b;
        }
        off += 8 + size;
    }
    return off;
}

TEST(pmp_m5b_span_accepts_probe_bytes)
{
    u8 span[DBG_PMP_M5B_SPAN_SIZE];
    struct pmp_m5b_plan plan;
    static char text[512];

    CHECK_EQ(probe_span_build(span), DBG_PMP_M5B_SPAN_SIZE);
    CHECK_EQ(pmp_m5b_span_parse(span, sizeof span, &plan), 0);
    CHECK_EQ(plan.ntags, DBG_PMP_M5B_NTAGS);
    CHECK_EQ(plan.bad_tag, ~0u);
    /* ECRT is the LE word 1 */
    CHECK_EQ(span[pmp_m5a_payload_off(10)], 1);
    CHECK_EQ(span[pmp_m5a_payload_off(10) + 3], 0);
    /* the byte-reversed reading of the same text (the old table) is refused, with both sides printed */
    span[pmp_m5a_payload_off(10)] = 0;
    span[pmp_m5a_payload_off(10) + 3] = 1;
    CHECK_EQ(pmp_m5b_span_parse(span, sizeof span, &plan), 6);
    CHECK_EQ(plan.bad_tag, 10);
    CHECK_EQ(plan.bad_off, pmp_m5a_payload_off(10) - 8);
    pmp_m5b_tag_diag_format("pmp-m5b", plan.bad_tag, plan.bad_off, span, sizeof span, text, sizeof text);
    CHECK(strstr(text, "pmp-m5b: observed tag[10] off=0x07c key=ECRT (45435254) size=4 payload=0x00000001\n") != NULL);
    CHECK(strstr(text, "pmp-m5b: expect   tag[10] key=ECRT (45435254) size=4 payload=0x01000000\n") != NULL);
}

TEST(pmp_m5b_tag_diag_bounds)
{
    u8 span[DBG_PMP_M5B_SPAN_SIZE];
    struct pmp_m5b_plan plan;
    static char text[512];

    /* a cut span: the position is the end, the expectation the missing tag */
    probe_span_build(span);
    CHECK_EQ(pmp_m5b_span_parse(span, pmp_m5a_payload_off(57) - 8, &plan), 6);
    CHECK_EQ(plan.bad_tag, 57);
    pmp_m5b_tag_diag_format("pmp-m5b", plan.bad_tag, plan.bad_off, span, pmp_m5a_payload_off(57) - 8, text, sizeof text);
    CHECK(strstr(text, "observed tag[57] off=0x305: end of span, 0 bytes left\n") != NULL);
    CHECK(strstr(text, "expect   tag[57] key=ZSOI (5a534f49) size=4 payload=0x00000000\n") != NULL);
    /* an oversized size field prints only bytes inside the span */
    span[pmp_m5a_payload_off(57) - 4] = 0xff;
    CHECK_EQ(pmp_m5b_span_parse(span, sizeof span, &plan), 2);
    CHECK_EQ(plan.bad_tag, 57);
    pmp_m5b_tag_diag_format("pmp-m5b", plan.bad_tag, plan.bad_off, span, sizeof span, text, sizeof text);
    CHECK(strstr(text, "observed tag[57] off=0x305 key=ZSOI (5a534f49) size=255 payload=0x00000000\n") != NULL);
    /* a per-boot tag and a tag past the table */
    pmp_m5b_tag_diag_format("pmp-m5c", 37, ~0u, span, sizeof span, text, sizeof text);
    CHECK(strstr(text, "pmp-m5c: observed tag[37]: no position\n") != NULL);
    CHECK(strstr(text, "expect   tag[37] key=ECAP (45434150) size=8 payload=any (per-boot)\n") != NULL);
    pmp_m5b_tag_diag_format("pmp-m5c", 58, 0, span, sizeof span, text, sizeof text);
    CHECK(strstr(text, "expect   no tag[58]: exactly 58 tags filling 0x311 bytes\n") != NULL);
}

/* the firmware pin table must equal the capture-proven raw bytes. The 65345b82 table transcribed the hwprobe
 * printed hex as host-endian scalars (ECRT {0,0,0,1} instead of the captured 01 00 00 00) and refused tag 10 on
 * hardware with `refuse span: tag layout mismatch (tag 10)` on the observed 0x01000000; the pinned entries must
 * byte-compare equal to the captures, key, size and payload, with only GKTS/ECAP excepted. */
TEST(pmp_m5b_table_matches_capture)
{
    for (u32 i = 0; i < DBG_PMP_M5B_NTAGS; i++) {
        CHECK(memcmp(pmp_m5b_m5a_tags[i].key, pmp_m5a_capture_tags[i].key, 4) == 0);
        CHECK_EQ(pmp_m5b_m5a_tags[i].size, pmp_m5a_capture_tags[i].size);
        if (i == DBG_PMP_M5B_GKTS_IDX || i == DBG_PMP_M5B_ECAP_IDX)
            continue;
        CHECK(memcmp(pmp_m5b_m5a_tags[i].payload, pmp_m5a_capture_tags[i].payload, pmp_m5a_capture_tags[i].size) ==
              0);
    }
}

/* all three captured boots' spans parse: the layouts agree modulo GKTS/ECAP. tag 10 ECRT is the raw captured
 * 01 00 00 00 (hwprobe payload=0x01000000) and is accepted as-is, not a host-endian inverse of it. */
TEST(pmp_m5b_span_accepts_capture_layouts)
{
    u8 span[DBG_PMP_M5B_SPAN_SIZE];
    struct pmp_m5b_plan plan;

    for (u32 cap = 0; cap < PMP_M5A_NCAPTURES; cap++) {
        pmp_m5a_span_plant_capture(span, cap);
        CHECK_EQ(span[pmp_m5a_payload_off(10)], 0x01); /* the captured ECRT first byte */
        CHECK_EQ(pmp_m5b_span_parse(span, sizeof span, &plan), 0);
        CHECK_EQ(plan.ntags, DBG_PMP_M5B_NTAGS);
    }
}

TEST(pmp_m5b_span_write_set)
{
    u8 span[DBG_PMP_M5B_SPAN_SIZE];
    struct pmp_m5b_plan plan;

    pmp_m5a_span_plant(span, PMP_M5A_KC_GKTS, PMP_M5A_KC_ECAP);
    /* the planted span carries the M5A-observed DIDB/DIVD currents: the structural gate pins every payload except
     * GKTS/ECAP, so the write set resolves at the M5A values (both targets need a store). The no-store branch of
     * the policy stays (a target already at its goal reports ok), it is unreachable through the structural gate. */
    CHECK_EQ(pmp_m5b_span_parse(span, sizeof span, &plan), 0);
    CHECK_EQ(plan.ntags, 58);
    CHECK_EQ(plan.didb_off, pmp_m5a_payload_off(PMP_M5A_DIDB_IDX));
    CHECK_EQ(plan.divd_off, pmp_m5a_payload_off(PMP_M5A_DIVD_IDX));
    CHECK_EQ(plan.didb_cur, 0);
    CHECK_EQ(plan.divd_cur, 0);
    CHECK_EQ(plan.didb_store, 1);
    CHECK_EQ(plan.divd_store, 1);
    /* the store values are the plan constants, never anything read from the span */
    CHECK_EQ(DBG_PMP_M5B_DIDB_VALUE, 0x0000000c);
    CHECK_EQ(DBG_PMP_M5B_DIVD_VALUE, 0x00000001);
}

TEST(pmp_m5b_span_refuses_structure)
{
    u8 span[DBG_PMP_M5B_SPAN_SIZE];
    struct pmp_m5b_plan plan;
    u32 off10 = pmp_m5a_payload_off(10) - 8; /* the ECRT header */
    u32 off30 = pmp_m5a_payload_off(30) - 8; /* the SVSD header */

    /* a key change is a refusal, named by its index */
    pmp_m5a_span_plant(span, PMP_M5A_GKTS, PMP_M5A_ECAP);
    span[off10] ^= 1;
    CHECK_EQ(pmp_m5b_span_parse(span, sizeof span, &plan), 6);
    CHECK_EQ(plan.bad_tag, 10);
    /* a payload-size change */
    pmp_m5a_span_plant(span, PMP_M5A_GKTS, PMP_M5A_ECAP);
    span[off10 + 4] = 2;
    CHECK_EQ(pmp_m5b_span_parse(span, sizeof span, &plan), 6);
    CHECK_EQ(plan.bad_tag, 10);
    /* a pinned payload value change */
    pmp_m5a_span_plant(span, PMP_M5A_GKTS, PMP_M5A_ECAP);
    span[pmp_m5a_payload_off(10)] ^= 1;
    CHECK_EQ(pmp_m5b_span_parse(span, sizeof span, &plan), 6);
    CHECK_EQ(plan.bad_tag, 10);
    /* a neighbour's pinned payload value change is equally a refusal */
    pmp_m5a_span_plant(span, PMP_M5A_GKTS, PMP_M5A_ECAP);
    span[pmp_m5a_payload_off(30)] ^= 1;
    CHECK_EQ(pmp_m5b_span_parse(span, sizeof span, &plan), 6);
    CHECK_EQ(plan.bad_tag, 30);
    (void)off30;
    /* swapped order: exchange the two tag headers */
    pmp_m5a_span_plant(span, PMP_M5A_GKTS, PMP_M5A_ECAP);
    {
        u8 hdr[8];
        u32 off5 = pmp_m5a_payload_off(5) - 8, off6 = pmp_m5a_payload_off(6) - 8;

        memcpy(hdr, span + off5, sizeof hdr);
        memcpy(span + off5, span + off6, sizeof hdr);
        memcpy(span + off6, hdr, sizeof hdr);
        CHECK_EQ(pmp_m5b_span_parse(span, sizeof span, &plan), 6);
        CHECK_EQ(plan.bad_tag, 5);
    }
    /* a short count: a prefix ending exactly at a tag boundary is not the M5A structure */
    pmp_m5a_span_plant(span, PMP_M5A_GKTS, PMP_M5A_ECAP);
    CHECK_EQ(pmp_m5b_span_parse(span, pmp_m5a_payload_off(57) - 8, &plan), 6);
    CHECK_EQ(plan.bad_tag, 57);
    /* GKTS and ECAP payloads are the only values allowed to move */
    pmp_m5a_span_plant(span, 0, 0);
    CHECK_EQ(pmp_m5b_span_parse(span, sizeof span, &plan), 0);
    pmp_m5a_span_plant(span, ~0ULL, 0x1122334455667788ULL);
    CHECK_EQ(pmp_m5b_span_parse(span, sizeof span, &plan), 0);
}

/* the malformed-span refusals stay: trunc, overflow, a non-printable key, a missing or duplicated patch target */
TEST(pmp_m5b_span_refuses_malformed)
{
    u8 span[DBG_PMP_M5B_SPAN_SIZE];
    struct pmp_m5b_plan plan;
    u32 off9 = pmp_m5a_payload_off(PMP_M5A_DIDB_IDX) - 8;  /* the DIDB header */
    u32 off57 = pmp_m5a_payload_off(57) - 8;               /* the ZSOI header */

    pmp_m5a_span_plant(span, PMP_M5A_GKTS, PMP_M5A_ECAP);
    CHECK_EQ(pmp_m5b_span_parse(span, sizeof span - 5, &plan), 1); /* the last tag is cut mid-payload */
    pmp_m5a_span_plant(span, PMP_M5A_GKTS, PMP_M5A_ECAP);
    span[off57 + 4] = 0xff; /* the last tag claims a payload past the span */
    CHECK_EQ(pmp_m5b_span_parse(span, sizeof span, &plan), 2);
    pmp_m5a_span_plant(span, PMP_M5A_GKTS, PMP_M5A_ECAP);
    span[off9] = 0x7f; /* a non-printable key byte */
    CHECK_EQ(pmp_m5b_span_parse(span, sizeof span, &plan), 3);
    pmp_m5a_span_plant(span, PMP_M5A_GKTS, PMP_M5A_ECAP);
    memcpy(span + off9, "XIDB", 4); /* the DIDB key is gone */
    CHECK(pmp_m5b_span_parse(span, sizeof span, &plan) != 0);
    pmp_m5a_span_plant(span, PMP_M5A_GKTS, PMP_M5A_ECAP);
    memcpy(span + pmp_m5a_payload_off(30) - 8, "DIDB", 4); /* a duplicated DIDB in a neighbour slot */
    CHECK_EQ(pmp_m5b_span_parse(span, sizeof span, &plan), 6);
    CHECK_EQ(plan.bad_tag, 30);
    pmp_m5a_span_plant(span, PMP_M5A_GKTS, PMP_M5A_ECAP);
    span[off9 + 4] = 8; /* a patch target whose payload is not exactly 4 bytes */
    CHECK(pmp_m5b_span_parse(span, sizeof span, &plan) != 0);
}

/* the write set stays at most the two stores whatever the per-boot values: GKTS/ECAP cycle over arbitrary values,
 * the pinned neighbours and the M5A DIDB/DIVD currents stay untouched, both targets need their store */
TEST(pmp_m5b_write_set_bounds)
{
    u8 span[DBG_PMP_M5B_SPAN_SIZE];
    struct pmp_m5b_plan plan;

    for (u32 round = 0; round < 200; round++) {
        u64 gkts = (u64)round * 0x9e3779b97f4a7c15ULL;
        u64 ecap = ~gkts;

        pmp_m5a_span_plant(span, gkts, ecap);
        CHECK_EQ(pmp_m5b_span_parse(span, sizeof span, &plan), 0);
        CHECK_EQ(plan.ntags, 58);
        CHECK_EQ(plan.didb_cur, 0);
        CHECK_EQ(plan.divd_cur, 0);
        CHECK_EQ(plan.didb_store, 1);
        CHECK_EQ(plan.divd_store, 1);
        CHECK_EQ(plan.didb_off, pmp_m5a_payload_off(PMP_M5A_DIDB_IDX));
        CHECK_EQ(plan.divd_off, pmp_m5a_payload_off(PMP_M5A_DIVD_IDX));
    }
}

TEST(pmp_m5b_dart_matches_checks)
{
    /* the M5A-observed dart-pmp0 words, all four exact */
    CHECK(pmp_m5b_dart_matches(1, 0x10bffadd, 0xe7, 3));
    CHECK(!pmp_m5b_dart_matches(0, 0x10bffadd, 0xe7, 3));   /* translation off */
    CHECK(!pmp_m5b_dart_matches(1, 0x10bffadc, 0xe7, 3));   /* TTBR moved */
    CHECK(!pmp_m5b_dart_matches(1, 0x10bffadd, 0xe6, 3));   /* protect moved */
    CHECK(!pmp_m5b_dart_matches(1, 0x10bffadd, 0x000000e7, 2)); /* stream 0 not enabled */
    CHECK(!pmp_m5b_dart_matches(3, 0, 0, 0));               /* neither */
}

TEST(pmp_m5b_plan_format_text)
{
    u8 span[DBG_PMP_M5B_SPAN_SIZE];
    struct pmp_m5b_plan plan;
    char want[128], buf[256];
    size_t n;

    pmp_m5a_span_plant(span, PMP_M5A_GKTS, PMP_M5A_ECAP);
    CHECK_EQ(pmp_m5b_span_parse(span, sizeof span, &plan), 0);
    n = pmp_m5b_plan_format(&plan, buf, sizeof buf);
    CHECK_EQ(n, strlen(buf));
    snprintf(want, sizeof want,
             "pmp-m5b: patch DIDB pa=0x%lx cur=0x00000000 -> 0x0000000c store\n",
             (unsigned long)(DBG_PMP_M5A_SRAM_PA + DBG_PMP_M5B_SPAN_OFF + pmp_m5a_payload_off(PMP_M5A_DIDB_IDX)));
    CHECK(strstr(buf, want) != NULL);
    snprintf(want, sizeof want,
             "pmp-m5b: patch DIVD pa=0x%lx cur=0x00000000 -> 0x00000001 store\n",
             (unsigned long)(DBG_PMP_M5A_SRAM_PA + DBG_PMP_M5B_SPAN_OFF + pmp_m5a_payload_off(PMP_M5A_DIVD_IDX)));
    CHECK(strstr(buf, want) != NULL);
    CHECK(strstr(buf, "pmp-m5b: 58 tags, 2 stores\n") != NULL);
    memset(buf, 'x', sizeof buf);
    CHECK_EQ(pmp_m5b_plan_format(&plan, buf, 0), 0);
    CHECK(buf[0] == 'x');
    CHECK_EQ(pmp_m5b_plan_format(&plan, buf, 1), 0);
    CHECK(buf[0] == 0);
    memset(buf, 'x', sizeof buf);
    n = pmp_m5b_plan_format(&plan, buf, 2);
    CHECK(n < 2 && buf[n] == 0 && n > 0 && buf[n - 1] == '\n');
}

TEST(pmp_m5b_attempt_latch)
{
    struct pmp_m5b_attempt st = {0};

    CHECK(pmp_m5b_attempt_begin(&st));
    CHECK(!pmp_m5b_attempt_begin(&st)); /* the second invocation refuses */
    CHECK(!pmp_m5b_attempt_begin(&st));
    memset(&st, 0, sizeof st); /* one attempt per image: a fresh state (new boot) may try */
    CHECK(pmp_m5b_attempt_begin(&st));
}
