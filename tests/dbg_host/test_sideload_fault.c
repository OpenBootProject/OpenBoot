// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* sideload_fault.c: the stages of the handover, the spans the image flush covers (the unmapped guard page below the main stack is cut out of them), and the text of
 * the panel a fault during the handover draws (hardware run sl-c18: a fault in the flush, a reboot nobody could read). */
#include <string.h>
#include "dbg_test.h"
#include "sideload_fault.h"

#define BASE 0x10004000000ULL
#define SPAN 0x2000000ULL /* OB_IMAGE_SPAN, layout 2 */
#define GUARD (BASE + SPAN - 0x20000ULL) /* _stack_top (openboot-raw.ld: the main stack, 0x20000, ends the span): memory.c unmaps the page there */
#define PAGE 0x4000ULL

TEST(stage_names_exist_for_every_stage_and_differ) {
    for (u32 i = 0; i < SL_ST_COUNT; i++) {
        CHECK(strlen(sl_stage_name(i)) > 3);
        for (u32 j = 0; j < i; j++)
            CHECK(strcmp(sl_stage_name(i), sl_stage_name(j)) != 0);
    }
    CHECK(strstr(sl_stage_name(SL_ST_FLUSH), "flush"));
    CHECK(strstr(sl_stage_name(SL_ST_PARK_GO), "park"));
    CHECK(strstr(sl_stage_name(SL_ST_MMU), "MMU"));
    CHECK_EQ(strcmp(sl_stage_name(SL_ST_COUNT), "?"), 0);
    CHECK_EQ(strcmp(sl_stage_name(99), "?"), 0);
}

/* The image span without the guard page: two spans that together cover everything but the page, and not a byte of it. */
TEST(flush_spans_cut_the_guard_page_out_of_the_image) {
    struct sl_span s[2];

    CHECK_EQ(sl_flush_spans(BASE, BASE + SPAN, GUARD, PAGE, s), 2);
    CHECK_EQ(s[0].base, BASE);
    CHECK_EQ(s[0].size, GUARD - BASE);
    CHECK_EQ(s[1].base, GUARD + PAGE);
    CHECK_EQ(s[1].size, BASE + SPAN - (GUARD + PAGE));
    CHECK_EQ(s[0].size + s[1].size + PAGE, SPAN);
    CHECK(s[0].base + s[0].size <= GUARD && s[1].base >= GUARD + PAGE);
}

TEST(flush_spans_edges) {
    struct sl_span s[2];

    CHECK_EQ(sl_flush_spans(BASE, BASE + SPAN, BASE + SPAN + PAGE, PAGE, s), 1); /* the hole lies past the range: whole */
    CHECK_EQ(s[0].base, BASE);
    CHECK_EQ(s[0].size, SPAN);
    CHECK_EQ(sl_flush_spans(BASE, BASE + SPAN, BASE - 2 * PAGE, PAGE, s), 1);    /* before it */
    CHECK_EQ(s[0].size, SPAN);
    CHECK_EQ(sl_flush_spans(BASE, BASE + SPAN, GUARD, 0, s), 1);                 /* a hole of no size */
    CHECK_EQ(s[0].size, SPAN);
    CHECK_EQ(sl_flush_spans(BASE, BASE + SPAN, BASE, PAGE, s), 1);               /* at the start: one span behind it */
    CHECK_EQ(s[0].base, BASE + PAGE);
    CHECK_EQ(s[0].size, SPAN - PAGE);
    CHECK_EQ(sl_flush_spans(BASE, BASE + SPAN, BASE + SPAN - PAGE, PAGE, s), 1); /* at the end: one span in front */
    CHECK_EQ(s[0].base, BASE);
    CHECK_EQ(s[0].size, SPAN - PAGE);
    CHECK_EQ(sl_flush_spans(BASE, BASE + SPAN, BASE - PAGE, SPAN + 3 * PAGE, s), 0); /* a hole over all of it */
    CHECK_EQ(sl_flush_spans(BASE, BASE + SPAN, GUARD, ~0ULL, s), 1);             /* a hole that wraps is ignored: the range stays whole */
    CHECK_EQ(s[0].size, SPAN);
    CHECK_EQ(sl_flush_spans(BASE + SPAN, BASE, GUARD, PAGE, s), 0);              /* an empty or inverted range */
    CHECK_EQ(sl_flush_spans(BASE, BASE, GUARD, PAGE, s), 0);
}

/* The ESR a DC CIVAC on an unmapped page raises at EL2: EC 0x25, IL, ISS WnR (bit 6) and CM (bit 8) set, DFSC 0x07 (translation fault, level 3). */
TEST(esr_of_a_cache_maintenance_translation_fault_reads_as_one) {
    char t[160];
    u64 esr = (0x25ULL << 26) | (1ULL << 25) | 0x147;

    sl_esr_text(esr, t, sizeof t);
    CHECK(strstr(t, "data abort"));
    CHECK(strstr(t, "translation fault"));
    CHECK(strstr(t, "level 3"));
    CHECK(strstr(t, "write"));
    CHECK(strstr(t, "cache maintenance"));
}

TEST(esr_other_classes) {
    char t[160];

    sl_esr_text((0x21ULL << 26) | 0x0e, t, sizeof t); /* instruction abort, permission fault level 2 */
    CHECK(strstr(t, "instruction abort") && strstr(t, "permission fault") && strstr(t, "level 2"));
    CHECK(!strstr(t, "write") && !strstr(t, "read"));
    sl_esr_text((0x25ULL << 26) | 0x10, t, sizeof t); /* a synchronous external abort on a read: no level */
    CHECK(strstr(t, "synchronous external abort") && strstr(t, "read") && !strstr(t, "level"));
    CHECK(strstr(t, "0x10"));
    sl_esr_text((0x25ULL << 26) | 0x4b, t, sizeof t); /* access flag fault level 3, write */
    CHECK(strstr(t, "access flag fault") && strstr(t, "level 3") && strstr(t, "write"));
    sl_esr_text(0x2fULL << 26, t, sizeof t);
    CHECK_EQ(strcmp(t, "SError"), 0);
    sl_esr_text(0x3fULL << 26, t, sizeof t);
    CHECK(strstr(t, "other class"));
    sl_esr_text(0, t, sizeof t);
    CHECK(strstr(t, "unknown"));
    sl_esr_text(0x25ULL << 26, t, 8); /* a small buffer: cut, terminated, nothing written past it */
    CHECK(strlen(t) <= 7);
    sl_esr_text(0x25ULL << 26, t, 0);
}

TEST(panel_names_the_stage_the_registers_and_where_in_the_image) {
    char lines[SL_FAULT_LINES][SL_FAULT_LINE_LEN];
    struct sl_fault f = {.stage = SL_ST_FLUSH,
                         .esr = (0x25ULL << 26) | (1ULL << 25) | 0x147,
                         .far = GUARD + 0x40,
                         .elr = BASE + 0x1234,
                         .spsr = 0x3c9,
                         .sctlr = 0x30d0199d,
                         .sp = BASE + 0xdf0000,
                         .lr = BASE + 0x5678,
                         .x = {1, 2, 0xdead, 0},
                         .image_base = BASE,
                         .image_size = SPAN};
    u32 n = sl_fault_lines(&f, lines, SL_FAULT_LINES);

    CHECK_EQ(n, SL_FAULT_LINES);
    CHECK(strstr(lines[0], "SIDELOAD HANDOVER FAULT"));
    CHECK(strstr(lines[1], "stage 4 of 12") && strstr(lines[1], "flush"));
    CHECK(strstr(lines[2], "ESR 0x96000147"));
    CHECK(strstr(lines[2], "translation fault") && strstr(lines[2], "cache maintenance"));
    CHECK(strstr(lines[3], "FAR 0x10005fe0040") && strstr(lines[3], "image+0x1fe0040")); /* inside the guard page, by offset */
    CHECK(strstr(lines[4], "ELR 0x10004001234") && strstr(lines[4], "image+0x1234"));
    CHECK(strstr(lines[5], "SPSR 0x3c9") && strstr(lines[5], "SCTLR_EL2 0x30d0199d") && strstr(lines[5], "MMU on"));
    CHECK(strstr(lines[6], "x0 0x1 x1 0x2 x2 0xdead x3 0x0"));
    CHECK(strstr(lines[7], "LR 0x10004005678 (image+0x5678)") && strstr(lines[7], "SP 0x10004df0000"));
    for (u32 i = 0; i < n; i++)
        CHECK(strlen(lines[i]) < SL_FAULT_LINE_LEN);
}

TEST(panel_without_the_mmu_outside_the_image_and_with_few_lines) {
    char lines[SL_FAULT_LINES][SL_FAULT_LINE_LEN];
    struct sl_fault f = {.stage = SL_ST_JUMP, .esr = 0x25ULL << 26, .far = 0x1000, .elr = 0x2000, .sctlr = 0x30d01998, .image_base = BASE, .image_size = SPAN};
    u32 n = sl_fault_lines(&f, lines, SL_FAULT_LINES);

    CHECK(strstr(lines[1], "stage 12 of 12"));
    CHECK(strstr(lines[3], "FAR 0x1000") && !strstr(lines[3], "image+"));
    CHECK(strstr(lines[5], "MMU off"));
    CHECK_EQ(sl_fault_lines(&f, lines, 2), 2);
    CHECK_EQ(sl_fault_lines(&f, lines, 0), 0);
    f.stage = 77; /* a stage past the list: "?" and no overrun */
    CHECK(sl_fault_lines(&f, lines, SL_FAULT_LINES) == n && strstr(lines[1], "?"));
    f.image_size = 0; /* no image known: no offsets */
    CHECK(sl_fault_lines(&f, lines, SL_FAULT_LINES) == n && !strstr(lines[4], "image+"));
}
