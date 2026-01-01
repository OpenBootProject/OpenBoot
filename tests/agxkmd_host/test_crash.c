// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "agx_test.h"
#include "agx_crash.h"

/* S12: the crash log parser (core/agx_crash.c), pure: bytes in, struct out. The samples are the ones the monitor tests already carry (test_fwboot.c: the stop with a
 * crashlog offer, the gfx1 panic text; test_dvfs.c: the lq5-e2 GFX1 abort). */

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

static uint8_t lq5[AGX_CRASH_BYTES];
static void lq5_e2(void)
{
    uint8_t *cl = lq5;

    memset(cl, 0, sizeof lq5);
    put32(cl, 0x434c4845); put32(cl + 4, 0x303); put32(cl + 8, 0x9c0); put32(cl + 12, 0x804);
    put32(cl + 0x20, 0x43766572); put32(cl + 0x28, 0x300); put32(cl + 0x2c, 0x80);
    memcpy(cl + 0x40, "RTKit_OS-3514.60.8", 18);
    put32(cl + 0xa0, 0x4374696d); put32(cl + 0xa8, 0x100); put32(cl + 0xac, 0x20);
    put32(cl + 0xc0, 0x43726738); put32(cl + 0xc8, 0x401); put32(cl + 0xcc, 0x360);
    put32(cl + 0xd8, 0x64); put32(cl + 0xe0, 0x4000001a);
    put32(cl + 0x1c8, 0x0001ab40); put32(cl + 0x1cc, 0x63d03000);
    put32(cl + 0x1d8, 0x0001a9c8); put32(cl + 0x1dc, 0xfffffc00);
    put32(cl + 0x400, 0x001030e8); put32(cl + 0x404, 0xfffffc04); put32(cl + 0x410, 0x96000006);
}

TEST(good_log_with_a_register_section_decodes_the_exception) {
    struct agx_crash c;

    lq5_e2();
    CHECK_EQ(agx_crash_parse(lq5, sizeof lq5, &c), 1);
    CHECK_EQ(c.kind, AGX_CRASH_HDR);
    CHECK_EQ(c.version, 0x303);
    CHECK_EQ(c.size, 0x9c0);
    CHECK_EQ(c.flags, 0x804);
    CHECK_EQ(c.limit, 0x9c0);
    CHECK_EQ(c.dump_end, 0x800);
    CHECK(c.crashed);
    CHECK_EQ(c.crg8_off, 0xc0);
    CHECK(c.pc == 0xfffffc000001a9c8ull);
    CHECK(c.lr == 0x63d030000001ab40ull);
    CHECK(c.far_addr == 0xfffffc04001030e8ull);
    CHECK_EQ(c.esr, 0x96000006);
    CHECK(c.x0 == 0x64);
    CHECK(c.x4 == 0);
}

TEST(a_small_log_has_no_register_section_and_the_dump_covers_all_of_it) {
    static uint8_t b[AGX_CRASH_BYTES];
    struct agx_crash c;

    memset(b, 0, sizeof b);
    put32(b, 0x434c4845); put32(b + 4, 2); put32(b + 8, 16 + 48 + 32); put32(b + 12, 0);
    put32(b + 16, 0x43737472); put32(b + 20, 1); put32(b + 24, 48); put32(b + 28, 0); put32(b + 32, 7);
    memcpy(b + 36, "panic: Host and FW mismatch", 27);
    put32(b + 64, 0x43726738); put32(b + 68, 1); put32(b + 72, 32); put32(b + 76, 0); /* a Crg8 header too short to hold registers */
    CHECK_EQ(agx_crash_parse(b, sizeof b, &c), 1);
    CHECK_EQ(c.version, 2);
    CHECK_EQ(c.size, 0x60);
    CHECK_EQ(c.limit, 0x60);
    CHECK_EQ(c.dump_end, 0x60);
    CHECK(!c.crashed);
    CHECK_EQ(c.pc, 0);
}

TEST(a_register_section_with_pc_zero_is_not_a_crash) {
    struct agx_crash c;

    lq5_e2();
    put32(lq5, 0x434c4845);
    put32(lq5 + 0x1d8, 0);
    put32(lq5 + 0x1dc, 0);
    CHECK_EQ(agx_crash_parse(lq5, sizeof lq5, &c), 1);
    CHECK(!c.crashed);
}

TEST(a_size_larger_than_the_buffer_is_clamped_and_hides_a_section_that_does_not_fit) {
    struct agx_crash c;

    lq5_e2();
    put32(lq5 + 8, 0x100000);
    CHECK_EQ(agx_crash_parse(lq5, sizeof lq5, &c), 1);
    CHECK_EQ(c.size, 0x100000);
    CHECK_EQ(c.limit, AGX_CRASH_BYTES);
    CHECK(c.crashed);
    CHECK_EQ(agx_crash_parse(lq5, 0x300, &c), 1); /* the buffer ends inside the register section: its words are not read */
    CHECK_EQ(c.limit, 0x300);
    CHECK(!c.crashed);
    CHECK(c.pc == 0);
    CHECK_EQ(agx_crash_parse(lq5, 0x418, &c), 1); /* exactly one register section fits */
    CHECK(c.crashed);
    CHECK_EQ(agx_crash_parse(lq5, 0x417, &c), 1);
    CHECK(!c.crashed);
}

TEST(truncated_and_garbage_input_never_reads_past_the_end_and_decodes_nothing) {
    static uint8_t b[64];
    struct agx_crash c;

    memset(b, 0xef, sizeof b); /* the fill of a buffer that never held a crash */
    CHECK_EQ(agx_crash_parse(b, sizeof b, &c), 0);
    CHECK_EQ(c.kind, AGX_CRASH_NOHDR);
    CHECK_EQ(c.first[0], 0xefefefefu);
    CHECK_EQ(c.first[1], 0xefefefefu);
    CHECK(!c.crashed);
    CHECK_EQ(agx_crash_parse(NULL, 100, &c), 0);
    CHECK_EQ(c.first[0], 0);
    CHECK_EQ(agx_crash_parse(b, 3, &c), 0);
    CHECK_EQ(c.first[0], 0);
    CHECK_EQ(agx_crash_parse(b, 0, &c), 0);
    /* only the magic, nothing else: size, version and flags read as 0 */
    put32(b, 0x434c4845);
    CHECK_EQ(agx_crash_parse(b, 4, &c), 1);
    CHECK_EQ(c.version, 0);
    CHECK_EQ(c.size, 0);
    CHECK_EQ(c.limit, 0);
    CHECK(!c.crashed);
    CHECK_EQ(agx_crash_parse(b, 8, &c), 1);
    CHECK_EQ(c.version, 0xefefefefu); /* the second word is inside */
    CHECK_EQ(c.size, 0);              /* the third is not */
    /* a header whose size field is garbage and whose body is garbage */
    memset(b, 0xa5, sizeof b);
    put32(b, 0x434c4845);
    CHECK_EQ(agx_crash_parse(b, sizeof b, &c), 1);
    CHECK_EQ(c.limit, sizeof b);
    CHECK(!c.crashed);
}

TEST(word_reads_are_little_endian_and_zero_outside_the_buffer) {
    static const uint8_t b[8] = {1, 2, 3, 4, 5, 6, 7, 8};

    CHECK_EQ(agx_crash_word(b, 8, 0), 0x04030201u);
    CHECK_EQ(agx_crash_word(b, 8, 4), 0x08070605u);
    CHECK_EQ(agx_crash_word(b, 8, 5), 0);
    CHECK_EQ(agx_crash_word(b, 7, 4), 0);
    CHECK_EQ(agx_crash_word(b, 8, (size_t)-1), 0);
    CHECK_EQ(agx_crash_word(NULL, 8, 0), 0);
}

struct runs {
    unsigned n;
    char s[8][200];
};

static void collect(void *ctx, const char *run)
{
    struct runs *r = ctx;

    if (r->n < 8)
        strncpy(r->s[r->n], run, 199);
    r->n++;
}

TEST(text_runs_are_the_printable_runs_of_four_or_more_characters) {
    static const uint8_t b[] = "ab\0panic: Host and FW mismatch\0\x01xyz\0wxyz\x7f" "abcd";
    struct runs r = {0};

    CHECK_EQ(agx_crash_text_runs(b, sizeof b - 1, collect, &r), 3);
    CHECK_STR(r.s[0], "panic: Host and FW mismatch");
    CHECK_STR(r.s[1], "wxyz");
    CHECK_STR(r.s[2], "abcd");
    CHECK_EQ(agx_crash_text_runs(b, 0, collect, &r), 0);
    CHECK_EQ(agx_crash_text_runs(NULL, 10, collect, &r), 0);
    CHECK_EQ(agx_crash_text_runs(b, sizeof b - 1, NULL, NULL), 3); /* counting only */
}

TEST(a_run_ends_at_the_end_of_the_buffer_and_a_long_run_is_cut_at_160) {
    static uint8_t b[400];
    struct runs r = {0};

    memcpy(b, "tail", 4);
    CHECK_EQ(agx_crash_text_runs(b, 4, collect, &r), 1);
    CHECK_STR(r.s[0], "tail");
    memset(b, 'A', 400);
    memset(r.s, 0, sizeof r.s);
    r.n = 0;
    CHECK_EQ(agx_crash_text_runs(b, 400, collect, &r), 3); /* 160 + 160 + 80 */
    CHECK_EQ(strlen(r.s[0]), 160);
    CHECK_EQ(strlen(r.s[1]), 160);
    CHECK_EQ(strlen(r.s[2]), 80);
}
