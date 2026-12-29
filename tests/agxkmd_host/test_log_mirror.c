// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx_logbuf.c + the log-PA publication (agx_handoff.c): the bounded guest-RAM log mirror the KMD writes and
 * OpenBoot reads back through `hwprobe agxlog` (H2-INIT6 P-LOG). The page fixture is a plain 16 KiB array; the
 * handoff publication reuses the test_handoff.c fixture shape. The append side is pure and lock-free; the WDM
 * glue serializes (a host test is single-threaded). */
#include <stdio.h>
#include <string.h>
#include "agx_test.h"
#include "fake_os.h"
#include "agx_logbuf.h"
#include "agx_handoff.h"

#define PA 0x10bff20000ULL /* the ADT gfx-handoff-base of Mac17,8 */

static uint8_t page[AGX_LOGBUF_PAGE] __attribute__((aligned(16384)));
static struct agx_logbuf lb;

static void setup(void)
{
    memset(page, 0, sizeof page);
    lb = (struct agx_logbuf){0};
}

static uint64_t q(uint32_t i)
{
    uint64_t v;
    memcpy(&v, page + 8 * i, 8);
    return v;
}

static void rec_hdr(uint32_t i, uint32_t *seq, uint16_t *len)
{
    uint32_t s;
    uint16_t l;

    memcpy(&s, page + AGX_LOGBUF_DATA_OFF + (size_t)i * AGX_LOGBUF_REC, 4);
    memcpy(&l, page + AGX_LOGBUF_DATA_OFF + (size_t)i * AGX_LOGBUF_REC + 4, 2);
    *seq = s;
    *len = l;
}

static const char *rec_text(uint32_t i)
{
    return (const char *)page + AGX_LOGBUF_DATA_OFF + (size_t)i * AGX_LOGBUF_REC + 8;
}

TEST(layout_is_16k_header_plus_80_fixed_192_byte_records)
{
    CHECK_EQ(AGX_LOGBUF_PAGE, 0x4000u);
    CHECK_EQ(AGX_LOGBUF_MAX, 80u);
    CHECK_EQ(AGX_LOGBUF_TEXT, 184u);
    CHECK_EQ(AGX_LOGBUF_REC, 192u);
    CHECK_EQ(AGX_LOGBUF_DATA_OFF, 24u);
    CHECK_EQ(AGX_LOGBUF_DATA_OFF + AGX_LOGBUF_MAX * AGX_LOGBUF_REC, 15384u); /* fits the page with 904 bytes spare */
    CHECK_EQ(AGX_LOGBUF_MAGIC, 0x4147584c4f470001ULL);
}

TEST(init_writes_the_header_only_into_a_zeroed_page)
{
    setup();
    CHECK(!agx_logbuf_armed(&lb));
    agx_logbuf_init(&lb, page, 0x80000000ULL);
    CHECK(agx_logbuf_armed(&lb));
    CHECK_EQ(lb.pa, 0x80000000ULL);
    CHECK_EQ(q(0), AGX_LOGBUF_MAGIC);
    CHECK_EQ(q(1), 0); /* next_seq */
    CHECK_EQ(q(2), 0); /* count + reserved */
    for (uint32_t i = 3; i < AGX_LOGBUF_PAGE / 8; i++)
        CHECK_EQ(q(i), 0);
}

TEST(adopt_keeps_the_records_of_an_earlier_instance_and_clears_anything_else)
{
    static uint8_t other[AGX_LOGBUF_PAGE];
    struct agx_logbuf lb2;

    setup();
    agx_logbuf_init(&lb, page, 0x80000000ULL);
    CHECK_EQ(agx_logbuf_append(&lb, "first\n", 6), 1);
    CHECK_EQ(agx_logbuf_append(&lb, "second", 6), 1);
    CHECK(agx_logbuf_adopt(&lb2, page, 0x80000000ULL)); /* a later instance finds the page as the earlier one left it */
    CHECK_EQ(lb2.count, 2);
    CHECK_EQ(lb2.next_seq, 2);
    CHECK_EQ(agx_logbuf_append(&lb2, "third", 5), 1);
    CHECK_EQ(strcmp(rec_text(2), "third"), 0);
    CHECK_EQ(strcmp(rec_text(0), "first"), 0);
    memset(page, 0xa5, sizeof page); /* not a log page: cleared like init */
    CHECK(!agx_logbuf_adopt(&lb2, page, 0x80000000ULL));
    CHECK_EQ(lb2.count, 0);
    CHECK_EQ(q(0), AGX_LOGBUF_MAGIC);
    /* the early page of one start is copied after the kept records */
    memset(other, 0, sizeof other);
    setup();
    agx_logbuf_init(&lb, page, 0x80000000ULL);
    agx_logbuf_append(&lb, "kept", 4);
    {
        struct agx_logbuf e;

        agx_logbuf_init(&e, other, 0x90000000ULL);
        agx_logbuf_append(&e, "e1", 2);
        agx_logbuf_append(&e, "e2", 2);
        CHECK_EQ(agx_logbuf_copy_records(&lb, other), 2);
    }
    CHECK_EQ(lb.count, 3);
    CHECK_EQ(strcmp(rec_text(2), "e2"), 0);
}

TEST(adopt_after_a_keep_tail_and_trim_keeps_a_bounded_verdict_tail)
{
    struct agx_logbuf lb2;
    char t[32];

    setup();
    agx_logbuf_init(&lb, page, 0x80000000ULL);
    lb.keep = 48; /* the member after next_seq: the 8-byte header write used to copy it into the high half of next_seq */
    for (int i = 0; i < 10; i++) {
        (void)snprintf(t, sizeof t, "%s %d", i % 2 ? "agxsys: v" : "other", i);
        agx_logbuf_append(&lb, t, strlen(t));
    }
    CHECK_EQ(q(1), 10); /* next_seq is the whole u64 */
    CHECK(agx_logbuf_adopt(&lb2, page, 0x80000000ULL));
    CHECK_EQ(agx_logbuf_trim(&lb2, "agxsys:", 3), 3);
    CHECK_EQ(lb2.count, 3);
    CHECK_EQ(strcmp(rec_text(0), "agxsys: v 5"), 0);
    CHECK_EQ(strcmp(rec_text(2), "agxsys: v 9"), 0);
    CHECK_EQ(q(2) & 0xffffffffu, 3);
    CHECK_EQ(agx_logbuf_append(&lb2, "agxsys: new", 11), 1);
    CHECK_EQ(strcmp(rec_text(3), "agxsys: new"), 0);
}

TEST(disarmed_append_is_a_silent_noop)
{
    setup();
    CHECK_EQ(agx_logbuf_append(&lb, "hello", 5), 0);
    for (uint32_t i = 0; i < AGX_LOGBUF_PAGE / 8; i++)
        CHECK_EQ(q(i), 0);
}

TEST(append_stores_a_bounded_record_and_updates_the_header)
{
    setup();
    agx_logbuf_init(&lb, page, 1);
    CHECK_EQ(agx_logbuf_append(&lb, "bring-up stopped at x: 42", 25), 1);
    CHECK_EQ(q(1), 1); /* next_seq */
    CHECK_EQ((uint32_t)q(2), 1u); /* count */
    CHECK_EQ((uint32_t)(q(2) >> 32), 0u); /* reserved stays 0 */
    uint32_t seq;
    uint16_t len;
    rec_hdr(0, &seq, &len);
    CHECK_EQ(seq, 0u);
    CHECK_EQ(len, 25u);
    CHECK_STR(rec_text(0), "bring-up stopped at x: 42");
}

TEST(append_strips_exactly_one_trailing_newline)
{
    setup();
    agx_logbuf_init(&lb, page, 1);
    CHECK_EQ(agx_logbuf_append(&lb, "line\n", 5), 1);
    uint32_t seq;
    uint16_t len;
    rec_hdr(0, &seq, &len);
    CHECK_EQ(len, 4u);
    CHECK_STR(rec_text(0), "line");
    CHECK_EQ(agx_logbuf_append(&lb, "a\n\n", 3), 1);
    rec_hdr(1, &seq, &len);
    CHECK_EQ(len, 2u);
    CHECK_STR(rec_text(1), "a\n"); /* one newline stripped, the second kept */
    CHECK_EQ(agx_logbuf_append(&lb, "no newline", 10), 1);
    rec_hdr(2, &seq, &len);
    CHECK_EQ(len, 10u);
    CHECK_STR(rec_text(2), "no newline");
}

TEST(append_truncates_to_183_bytes_and_nul_terminates)
{
    static const char long_line[250] = {[0 ... 249] = 'x'};
    setup();
    agx_logbuf_init(&lb, page, 1);
    CHECK_EQ(agx_logbuf_append(&lb, long_line, 250), 1);
    uint32_t seq;
    uint16_t len;
    rec_hdr(0, &seq, &len);
    CHECK_EQ(len, 183u);
    CHECK_EQ(strlen(rec_text(0)), 183u);
    CHECK_EQ(rec_text(0)[182], 'x');
    CHECK_EQ(rec_text(0)[183], 0); /* the NUL sits in the last text byte */
}

TEST(append_accepts_an_empty_line)
{
    setup();
    agx_logbuf_init(&lb, page, 1);
    CHECK_EQ(agx_logbuf_append(&lb, "", 0), 1);
    uint32_t seq;
    uint16_t len;
    rec_hdr(0, &seq, &len);
    CHECK_EQ(len, 0u);
    CHECK_EQ(rec_text(0)[0], 0);
}

TEST(a_full_log_drops_new_lines_without_writes)
{
    setup();
    agx_logbuf_init(&lb, page, 1);
    for (uint32_t i = 0; i < AGX_LOGBUF_MAX; i++)
        CHECK_EQ(agx_logbuf_append(&lb, "x", 1), 1);
    CHECK_EQ(agx_logbuf_append(&lb, "dropped", 7), 0); /* count 80 means full: no wrapping, no overwrite */
    CHECK_EQ(q(1), AGX_LOGBUF_MAX); /* next_seq */
    CHECK_EQ((uint32_t)q(2), AGX_LOGBUF_MAX); /* count */
    uint32_t seq;
    uint16_t len;
    rec_hdr(79, &seq, &len);
    CHECK_EQ(seq, 79u);
    CHECK_EQ(len, 1u);
    for (uint32_t i = (AGX_LOGBUF_DATA_OFF + AGX_LOGBUF_MAX * AGX_LOGBUF_REC) / 8; i < AGX_LOGBUF_PAGE / 8; i++)
        CHECK_EQ(q(i), 0); /* nothing past the last record */
    /* a second dropped line still writes nothing and does not bump the header */
    CHECK_EQ(agx_logbuf_append(&lb, "dropped again", 13), 0);
    CHECK_EQ(q(1), AGX_LOGBUF_MAX);
    CHECK_EQ((uint32_t)q(2), AGX_LOGBUF_MAX);
}

TEST(a_kept_tail_takes_only_lines_with_the_prefix) {
    static uint8_t pg[AGX_LOGBUF_PAGE];
    struct agx_logbuf lb;

    memset(pg, 0, sizeof pg);
    agx_logbuf_init(&lb, pg, 0x1000);
    lb.keep = 2;
    lb.keep_prefix = "agxsys:";
    for (unsigned i = 0; i < AGX_LOGBUF_MAX; i++)
        (void)agx_logbuf_append(&lb, "noise", 5);
    CHECK_EQ(lb.count, AGX_LOGBUF_MAX - 2);
    CHECK_EQ(agx_logbuf_append(&lb, "agxsys: a", 9), 1);
    CHECK_EQ(agx_logbuf_append(&lb, "agx: b", 6), 0);
    CHECK_EQ(agx_logbuf_append(&lb, "agxsys: c", 9), 1);
    CHECK_EQ(agx_logbuf_append(&lb, "agxsys: d", 9), 0); /* full */
    CHECK_EQ(lb.count, AGX_LOGBUF_MAX);
}

TEST(seq_numbers_records_monotonically_from_zero)
{
    setup();
    agx_logbuf_init(&lb, page, 1);
    for (uint32_t i = 0; i < 5; i++)
        agx_logbuf_append(&lb, "l", 1);
    for (uint32_t i = 0; i < 5; i++) {
        uint32_t seq;
        uint16_t len;
        rec_hdr(i, &seq, &len);
        CHECK_EQ(seq, i);
    }
}

/* ---- 090: ring mode (ring_head), the quiet DbgPrint filter, the hot-path sampler ---- */

TEST(ring_mode_keeps_the_head_and_rotates_the_tail_in_steps_of_eight)
{
    char t[16];
    uint32_t seq;
    uint16_t len;

    setup();
    agx_logbuf_init(&lb, page, 1);
    lb.ring_head = 40;
    for (uint32_t i = 0; i < AGX_LOGBUF_MAX; i++) {
        snprintf(t, sizeof t, "l%u", i);
        CHECK_EQ(agx_logbuf_append(&lb, t, strlen(t)), 1);
    }
    CHECK_EQ(agx_logbuf_append(&lb, "new", 3), 1); /* full: records 40..47 go, 48..79 move to 40..71, "new" is 72 */
    CHECK_EQ(lb.count, AGX_LOGBUF_MAX - AGX_LOGBUF_RING_DROP + 1);
    CHECK_EQ((uint32_t)q(2), lb.count);
    CHECK_EQ(q(1), AGX_LOGBUF_MAX + 1); /* next_seq keeps counting */
    CHECK_EQ(strcmp(rec_text(39), "l39"), 0);
    CHECK_EQ(strcmp(rec_text(40), "l48"), 0);
    rec_hdr(40, &seq, &len);
    CHECK_EQ(seq, 48u); /* the gap is visible to the reader */
    CHECK_EQ(strcmp(rec_text(71), "l79"), 0);
    CHECK_EQ(strcmp(rec_text(72), "new"), 0);
    rec_hdr(72, &seq, &len);
    CHECK_EQ(seq, 80u);
    for (uint32_t i = 0; i < 200; i++)
        CHECK_EQ(agx_logbuf_append(&lb, "more", 4), 1); /* never full again */
    CHECK(lb.count <= AGX_LOGBUF_MAX);
    CHECK_EQ(strcmp(rec_text(0), "l0"), 0);
    CHECK_EQ(strcmp(rec_text(39), "l39"), 0);
    CHECK_EQ(strcmp(rec_text(lb.count - 1), "more"), 0);
}

TEST(ring_mode_off_or_out_of_range_is_the_old_append_only_page)
{
    setup();
    agx_logbuf_init(&lb, page, 1);
    lb.ring_head = AGX_LOGBUF_MAX - AGX_LOGBUF_RING_DROP + 1; /* no room to drop: append-only */
    for (uint32_t i = 0; i < AGX_LOGBUF_MAX; i++)
        (void)agx_logbuf_append(&lb, "x", 1);
    CHECK_EQ(agx_logbuf_append(&lb, "dropped", 7), 0);
    CHECK_EQ(lb.count, AGX_LOGBUF_MAX);
}

TEST(ring_mode_with_a_kept_prefix_still_refuses_foreign_lines_in_the_tail)
{
    setup();
    agx_logbuf_init(&lb, page, 1);
    lb.ring_head = 40;
    lb.keep = 48;
    lb.keep_prefix = "agxkmd:";
    for (uint32_t i = 0; i < AGX_LOGBUF_MAX; i++)
        (void)agx_logbuf_append(&lb, "agxkmd: a", 9);
    CHECK_EQ(agx_logbuf_append(&lb, "noise", 5), 0);
    CHECK_EQ(lb.count, AGX_LOGBUF_MAX);
    CHECK_EQ(agx_logbuf_append(&lb, "agxkmd: 2B full", 15), 1);
    CHECK_EQ(strcmp(rec_text(lb.count - 1), "agxkmd: 2B full"), 0);
}

TEST(adopt_clears_ring_mode)
{
    setup();
    agx_logbuf_init(&lb, page, 1);
    lb.ring_head = 40;
    CHECK_EQ(agx_logbuf_adopt(&lb, page, 1), 1);
    CHECK_EQ(lb.ring_head, 0u);
}

TEST(error_filter_ignores_zero_counters_and_keeps_real_failures)
{
    /* the 088 flood line */
    CHECK_EQ(agx_log_is_error("agxkmd: process FFFFCC019A3CC000 unbound from user context 4: 3 extent(s) unmapped (0 failed), recorded for the next context"), 0);
    CHECK_EQ(agx_log_is_error("DestroyProcess: 3 extent(s) still mapped in context 4's tables were unmapped (0 failed)"), 0);
    CHECK_EQ(agx_log_is_error("copies 5, failed 0, done"), 0);
    CHECK_EQ(agx_log_is_error("errors: 0"), 0);
    CHECK_EQ(agx_log_is_error("0 error(s)"), 0);
    CHECK_EQ(agx_log_is_error("agxkmd: health: submits/s 120, ctx/s +3 -3"), 0);
    CHECK_EQ(agx_log_is_error("agxkmd: 2B full (084): live, frames 10 flips 9 done 9 boot 1 2A 0, maps 3 evict 0 refused 0"), 0);
    CHECK_EQ(agx_log_is_error("unmapped (2 failed)"), 1);
    CHECK_EQ(agx_log_is_error("unmapped (10 failed)"), 1);
    CHECK_EQ(agx_log_is_error("unmapped (20 failed)"), 1);
    CHECK_EQ(agx_log_is_error("map of 0x1000 failed part way"), 1);
    CHECK_EQ(agx_log_is_error("job HUNG at fence 5"), 1);
    CHECK_EQ(agx_log_is_error("FAILED"), 1);
    CHECK_EQ(agx_log_is_error("a TDR started"), 1);
    CHECK_EQ(agx_log_is_error("protocol error 0x5"), 1);
    CHECK_EQ(agx_log_is_error("error 0"), 0);
    CHECK_EQ(agx_log_is_error("failed 0x0"), 1); /* a status, not a counter */
    CHECK_EQ(agx_log_is_error("0 failed, then 1 error"), 1);
}

TEST(hot_sampler_passes_the_first_four_then_every_256th)
{
    unsigned n = 0, passed = 0;

    for (unsigned i = 1; i <= 1024; i++)
        if (agx_log_hot_pass(&n)) {
            passed++;
            CHECK(i <= AGX_LOG_HOT_FIRST || i % AGX_LOG_HOT_EVERY == 0);
        }
    CHECK_EQ(passed, AGX_LOG_HOT_FIRST + 1024 / AGX_LOG_HOT_EVERY);
}

static unsigned hot_lines;
static void hot_log(agx_os *os, const char *fmt, ...)
{
    (void)os;
    (void)fmt;
    hot_lines++;
}

TEST(agx_log_hot_samples_per_call_site)
{
    agx_os os = {0};

    os.log = hot_log;
    hot_lines = 0;
    for (unsigned i = 0; i < 512; i++)
        agx_log_hot(&os, "site a %u\n", i);
    CHECK_EQ(hot_lines, AGX_LOG_HOT_FIRST + 2);
    for (unsigned i = 0; i < 3; i++)
        agx_log_hot(&os, "site b %u\n", i); /* its own counter */
    CHECK_EQ(hot_lines, AGX_LOG_HOT_FIRST + 2 + 3);
}

/* ---- the PA publication (agx_handoff_publish_logbuf): handoff+0x10, the same rules as the magic-qword builder ---- */

static fake_os f;
static agx_dev dev;
static uint64_t hoff[AGX_HANDOFF_PAGE / 8] __attribute__((aligned(16384)));
static unsigned maps, unmaps;
static int map_fails;
static struct agx_handoff h;

static void *map_hoff(agx_os *os, uint64_t pa, size_t bytes)
{
    maps++;
    return map_fails ? NULL : (char *)hoff + (pa - PA);
}

static void unmap_hoff(agx_os *os, void *va, size_t bytes) { unmaps++; }

static void setup_hoff(void)
{
    fake_os_init(&f);
    dev = (agx_dev){.os = &f.os};
    memset(hoff, 0, sizeof hoff);
    h = (struct agx_handoff){.pa = PA, .size = AGX_HANDOFF_PAGE, .map_phys = map_hoff, .unmap_phys = unmap_hoff};
    maps = unmaps = 0;
    map_fails = 0;
}

TEST(publish_writes_the_log_pa_at_0x10_and_every_other_byte_stays_zero)
{
    setup_hoff();
    hoff[0] = AGX_HANDOFF_MAGIC; /* the ladder order: agx_handoff_init/verify ran first */
    hoff[1] = AGX_HANDOFF_MAGIC;
    CHECK_EQ(agx_handoff_publish_logbuf(&dev, &h, 0x80000000ULL), AGX_OK);
    CHECK_EQ(hoff[2], 0x80000000ULL); /* +0x10 */
    CHECK_EQ(hoff[0], AGX_HANDOFF_MAGIC);
    CHECK_EQ(hoff[1], AGX_HANDOFF_MAGIC);
    for (unsigned i = 3; i < AGX_HANDOFF_PAGE / 8; i++)
        CHECK_EQ(hoff[i], 0);
    CHECK_EQ(maps, 1);
    CHECK_EQ(unmaps, 1);
    CHECK(strstr(f.last_log, "log PA 0x80000000 published at +0x10") != NULL);
}

TEST(publish_is_idempotent_for_the_same_pa_and_refuses_a_foreign_value)
{
    setup_hoff();
    CHECK_EQ(agx_handoff_publish_logbuf(&dev, &h, 0x80000000ULL), AGX_OK);
    size_t n = f.nwrites;
    CHECK_EQ(agx_handoff_publish_logbuf(&dev, &h, 0x80000000ULL), AGX_OK); /* same-value: nothing stored again */
    CHECK_EQ(f.nwrites, n);
    CHECK_EQ(agx_handoff_publish_logbuf(&dev, &h, 0x90000000ULL), AGX_EUNRESOLVED);
    CHECK_EQ(hoff[2], 0x80000000ULL); /* the foreign value did not overwrite */
}

TEST(publish_refuses_every_error_before_any_write)
{
    setup_hoff();
    CHECK_EQ(agx_handoff_publish_logbuf(NULL, &h, 0x80000000ULL), AGX_EINVAL);
    CHECK_EQ(agx_handoff_publish_logbuf(&dev, NULL, 0x80000000ULL), AGX_EINVAL);
    CHECK_EQ(agx_handoff_publish_logbuf(&dev, &h, 0), AGX_EINVAL); /* no PA to publish */
    h.pa = h.size = 0;
    CHECK_EQ(agx_handoff_publish_logbuf(&dev, &h, 0x80000000ULL), AGX_EUNRESOLVED);
    h.pa = PA;
    h.size = 0x1000;
    CHECK_EQ(agx_handoff_publish_logbuf(&dev, &h, 0x80000000ULL), AGX_EINVAL);
    h.size = AGX_HANDOFF_PAGE;
    h.map_phys = NULL;
    CHECK_EQ(agx_handoff_publish_logbuf(&dev, &h, 0x80000000ULL), AGX_EINVAL);
    CHECK_EQ(maps, 0);
    for (unsigned i = 0; i < AGX_HANDOFF_PAGE / 8; i++)
        CHECK_EQ(hoff[i], 0);
    setup_hoff();
    map_fails = 1;
    CHECK_EQ(agx_handoff_publish_logbuf(&dev, &h, 0x80000000ULL), AGX_ENOMEM);
    CHECK_EQ(unmaps, 0);
}

/* the comment contract: the +0x10 write set and the refusal rules are the spec the WDDM glue and the reader rely on */
static char *read_core_file(const char *name)
{
    static char buf[65536];
    char path[512];
    FILE *fp;
    size_t n;

    snprintf(path, sizeof path, "%s/%s", AGX_CORE_DIR, name);
    fp = fopen(path, "rb");
    if (!fp) {
        snprintf(path, sizeof path, "%s/%s", AGX_SHARED_DIR, name);
        fp = fopen(path, "rb");
    }
    if (!fp)
        return NULL;
    n = fread(buf, 1, sizeof buf - 1, fp);
    fclose(fp);
    buf[n] = 0;
    return buf;
}

TEST(header_documents_the_log_pa_publication)
{
    char *t = read_core_file("agx_handoff.h");

    CHECK(t != NULL);
    if (!t)
        return;
    CHECK(strstr(t, "AGX_HANDOFF_OFF_LOGBUF") != NULL);
    CHECK(strstr(t, "agx_handoff_publish_logbuf") != NULL);
    t = read_core_file("agx_logbuf.h");
    CHECK(t != NULL);
    if (!t)
        return;
    CHECK(strstr(t, "0x4147584c4f470001") != NULL);
    CHECK(strstr(t, "count 80 means full") != NULL);
}

/* TOOLSKIP: the extended-log timestamp prefix ("[seconds.millis] ", ms since boot) */
TEST(log_stamp_is_seconds_dot_millis_padded_to_five_digits)
{
    char b[32];
    size_t n;

    n = agx_log_stamp(b, sizeof b, 12345);
    CHECK_EQ(n, 12);
    CHECK(memcmp(b, "[   12.345] ", 12) == 0);
    n = agx_log_stamp(b, sizeof b, 0);
    CHECK(memcmp(b, "[    0.000] ", 12) == 0);
    n = agx_log_stamp(b, sizeof b, 7);
    CHECK(memcmp(b, "[    0.007] ", 12) == 0);
    n = agx_log_stamp(b, sizeof b, 99999999ull);
    CHECK_EQ(n, 12);
    CHECK(memcmp(b, "[99999.999] ", 12) == 0);
    n = agx_log_stamp(b, sizeof b, 100000000ull);                  /* the seconds grow a digit, nothing is cut */
    CHECK_EQ(n, 13);
    CHECK(memcmp(b, "[100000.000] ", 13) == 0);
}

TEST(log_stamp_with_too_small_a_buffer_writes_nothing)
{
    char b[8];

    memset(b, 'x', sizeof b);
    CHECK_EQ(agx_log_stamp(b, 11, 12345), 0);
    CHECK(b[0] == 'x');
}
