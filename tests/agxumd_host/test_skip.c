// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The skip / refusal ledger (agxumd_skip.h, TOOLSKIP.md): codes, detail slugs, the AGXSKIP line the harness parses. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_skip.h"

static unsigned long long field(const char *line, const char *key)
{
    char pat[96];
    const char *p;

    snprintf(pat, sizeof pat, " %s=", key);
    p = strstr(line, pat);
    return p ? strtoull(p + strlen(pat), NULL, 10) : (unsigned long long)-1;
}

TEST(an_empty_ledger_formats_as_a_line_with_only_the_pid)
{
    char b[512];

    agx_skip_reset();
    CHECK(agx_skip_format(b, sizeof b, 4242) > 0);
    CHECK_STR(b, "AGXSKIP v1 pid=4242");
    CHECK_EQ(agx_skip_total(), 0);
}

TEST(counts_add_up_and_the_line_names_each_code_once)
{
    char b[1024];

    agx_skip_reset();
    agx_skip_note(AGX_SK_DRAW_NOVS);
    agx_skip_note(AGX_SK_DRAW_NOVS);
    agx_skip_note_n(AGX_SK_DRAW_CB_HIGH, 5);
    agx_skip_note(AGX_SK_DEVICE_ERROR);
    agx_skip_note(0);                       /* AGX_SK_NONE and out of range count nothing */
    agx_skip_note(AGX_SK_COUNT);
    agx_skip_note(-3);
    CHECK_EQ(agx_skip_total(), 8);
    CHECK(agx_skip_format(b, sizeof b, 7) > 0);
    CHECK_EQ(field(b, "draw.novs"), 2);
    CHECK_EQ(field(b, "draw.cb_high"), 5);
    CHECK_EQ(field(b, "device.error"), 1);
    CHECK(strstr(b, "draw.nops") == NULL);
    CHECK(strncmp(b, "AGXSKIP v1 pid=7 ", 17) == 0);
}

TEST(the_generation_moves_on_every_note)
{
    unsigned long g;

    agx_skip_reset();
    g = agx_skip_generation();
    agx_skip_note(AGX_SK_DRAW_NOPS);
    CHECK(agx_skip_generation() != g);
    g = agx_skip_generation();
    agx_skip_note_why(AGX_SK_RES_MEMONLY, "x");
    CHECK(agx_skip_generation() != g);
}

TEST(a_reason_text_becomes_a_short_stable_slug)
{
    char s[32];

    agx_skip_slug("format has no front byte size", s, sizeof s);
    CHECK_STR(s, "format_has_no_front_byte_siz");
    agx_skip_slug("  A/B -- C!!", s, sizeof s);
    CHECK_STR(s, "a_b_c");
    agx_skip_slug("", s, sizeof s);
    CHECK_STR(s, "none");
    agx_skip_slug(NULL, s, sizeof s);
    CHECK_STR(s, "none");
}

TEST(details_of_a_code_are_counted_apart_and_keep_the_code_prefix)
{
    char b[1024];

    agx_skip_reset();
    agx_skip_note_why(AGX_SK_RES_MEMONLY, "typeless resource");
    agx_skip_note_why(AGX_SK_RES_MEMONLY, "typeless resource");
    agx_skip_note_why(AGX_SK_RES_MEMONLY, "format has no front byte size");
    CHECK(agx_skip_format(b, sizeof b, 1) > 0);
    CHECK_EQ(field(b, "res.memonly:typeless_resource"), 2);
    CHECK_EQ(field(b, "res.memonly:format_has_no_front_byte_siz"), 1);
    CHECK_EQ(agx_skip_total(), 3);
}

TEST(more_details_than_the_table_holds_land_in_other_dyn)
{
    char b[8192], why[32];
    unsigned i;

    agx_skip_reset();
    for (i = 0; i < AGX_SKIP_DYN_MAX + 5u; i++) {
        snprintf(why, sizeof why, "reason number %u", i);
        agx_skip_note_why(AGX_SK_DRAW_MEMONLY, why);
    }
    CHECK(agx_skip_format(b, sizeof b, 1) > 0);
    CHECK_EQ(field(b, "other.dyn"), 5);
    CHECK_EQ(agx_skip_total(), AGX_SKIP_DYN_MAX + 5u);
}

TEST(a_buffer_that_is_too_small_gives_zero_not_a_cut_line)
{
    char b[24];

    agx_skip_reset();
    agx_skip_note(AGX_SK_DRAW_NOVS);
    CHECK_EQ(agx_skip_format(b, sizeof b, 1), 0);
}

TEST(every_code_has_a_unique_token_safe_name)
{
    int i, j;

    for (i = 1; i < AGX_SK_COUNT; i++) {
        const char *n = agx_skip_name(i);

        CHECK(strlen(n) > 2);
        CHECK(strpbrk(n, " =:\t\n") == NULL);
        for (j = i + 1; j < AGX_SK_COUNT; j++)
            CHECK(strcmp(n, agx_skip_name(j)) != 0);
    }
}
