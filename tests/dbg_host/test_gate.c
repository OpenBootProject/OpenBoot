// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The verdicts of the altboot glue (altboot_gate.c) with no hardware: which facts stop a write, in which order,
 * and what the maintainer is told. bootmac.c only gathers the facts and prints the text. */
#include <string.h>
#include "dbg_test.h"
#include "altboot_gate.h"
#include "nor_flash.h"
#include "nvram_build.h"

#define COUNT 12

static struct nvram_bank banks[COUNT];

/* The M5 ring of the 2026-11-07 read: banks 0..11 hold generations 181..188, 177..180 (bank8 = 177 ... bank7 = 188). */
static void ring(void)
{
    for (uint32_t i = 0; i < COUNT; i++)
        banks[i] = (struct nvram_bank){.fmt = NVRAM_FMT_V3, .valid = true, .state = 0xfe, .generation = 177 + (i + 4) % COUNT,
                                       .size = 0x10000};
}

static struct ab_pre good(void)
{
    int active = nvram_pick_active(banks, COUNT);

    return (struct ab_pre){.jedec = NOR_JEDEC_M5, .active = active, .cur_bank = (uint32_t)active, .parse_err = 0,
                           .crc_bad = 0, .boot_volume = true, .target = nvram_pick_target(banks, COUNT, active),
                           .banks = banks, .count = COUNT};
}

TEST(the_m5_ring_passes_every_gate_with_bank8_as_the_target)
{
    struct ab_pre p;

    ring();
    p = good();
    CHECK_EQ(p.active, 7);
    CHECK_EQ(banks[7].generation, 188);
    CHECK_EQ(banks[8].generation, 177);
    CHECK_EQ(p.target, 8);
    CHECK_EQ(ab_pre_check(&p), AB_GO);
}

TEST(each_fact_that_does_not_fit_stops_the_write_and_the_first_one_names_the_reason)
{
    struct ab_pre p;

    ring();
    p = good();
    p.jedec = 0xC88316;
    CHECK_EQ(ab_pre_check(&p), AB_STOP_JEDEC);
    p = good();
    p.jedec = 0;
    CHECK_EQ(ab_pre_check(&p), AB_STOP_JEDEC);

    p = good();
    p.cur_bank = 6; /* the ADT says iBoot used another bank */
    CHECK_EQ(ab_pre_check(&p), AB_STOP_CUR);
    p = good();
    p.cur_bank = ~0u; /* the ADT does not say */
    CHECK_EQ(ab_pre_check(&p), AB_STOP_CUR);
    p = good();
    p.active = -1;
    CHECK_EQ(ab_pre_check(&p), AB_STOP_CUR);

    p = good();
    p.parse_err = -1;
    CHECK_EQ(ab_pre_check(&p), AB_STOP_ACTIVE);
    p = good();
    p.crc_bad = 1;
    CHECK_EQ(ab_pre_check(&p), AB_STOP_ACTIVE);
    p = good();
    p.boot_volume = false;
    CHECK_EQ(ab_pre_check(&p), AB_STOP_ACTIVE);

    /* the order: the flash id before everything, then the ADT, then the bank, then the target */
    p = good();
    p.jedec = 1, p.cur_bank = 0, p.crc_bad = 3, p.target = -1;
    CHECK_EQ(ab_pre_check(&p), AB_STOP_JEDEC);
    p.jedec = NOR_JEDEC_M5;
    CHECK_EQ(ab_pre_check(&p), AB_STOP_CUR);
    p.cur_bank = 7;
    CHECK_EQ(ab_pre_check(&p), AB_STOP_ACTIVE);
    p.crc_bad = 0;
    CHECK_EQ(ab_pre_check(&p), AB_STOP_TARGET);
}

/* S1 in the glue: the target is checked again on its own, whatever nvram_pick_target() said */
TEST(the_target_is_never_the_active_bank_nor_a_newer_one_nor_any_but_the_next_in_the_ring)
{
    struct ab_pre p;

    ring();
    p = good();
    p.target = 7; /* the active bank itself */
    CHECK_EQ(ab_pre_check(&p), AB_STOP_TARGET);
    p.target = 9; /* not the next one */
    CHECK_EQ(ab_pre_check(&p), AB_STOP_TARGET);
    p.target = 6;
    CHECK_EQ(ab_pre_check(&p), AB_STOP_TARGET);
    p.target = COUNT; /* out of the ring */
    CHECK_EQ(ab_pre_check(&p), AB_STOP_TARGET);
    p.target = -1;
    CHECK_EQ(ab_pre_check(&p), AB_STOP_TARGET);

    p = good();
    banks[8].generation = 188; /* a tie with the active bank */
    CHECK_EQ(ab_pre_check(&p), AB_STOP_TARGET);
    banks[8].generation = 200; /* newer than the active bank: it would be the active one */
    CHECK_EQ(ab_pre_check(&p), AB_STOP_TARGET);

    ring();
    p = good();
    banks[8] = (struct nvram_bank){0}; /* a blank bank is a fine target */
    CHECK_EQ(ab_pre_check(&p), AB_GO);
    banks[8] = (struct nvram_bank){.fmt = NVRAM_FMT_V3, .valid = false, .generation = 999}; /* a bad header: not a bank */
    CHECK_EQ(ab_pre_check(&p), AB_GO);

    ring(); /* the ring wraps: bank 11 is the newest and bank 0 the oldest */
    for (uint32_t i = 0; i < COUNT; i++)
        banks[i].generation = 100 + i;
    p = good();
    CHECK_EQ(p.active, 11);
    CHECK_EQ(p.target, 0);
    CHECK_EQ(ab_pre_check(&p), AB_GO);

    p = good();
    p.count = 1; /* no ring */
    p.target = 0;
    CHECK_EQ(ab_pre_check(&p), AB_STOP_TARGET);
}

/* whatever the picker accepts the gate accepts, and what the picker refuses the gate refuses */
TEST(the_gate_agrees_with_the_picker_on_rings_of_every_shape)
{
    struct ab_pre p;

    for (uint32_t active = 0; active < COUNT; active++) {
        ring();
        for (uint32_t i = 0; i < COUNT; i++)
            banks[i].generation = 100 + (i + COUNT - active - 1) % COUNT; /* active holds the highest */
        banks[active].generation = 300;
        p = good();
        CHECK_EQ(p.active, (int)active);
        CHECK_EQ(p.target, (int)((active + 1) % COUNT));
        CHECK_EQ(ab_pre_check(&p), AB_GO);

        banks[p.target].generation = 150; /* not the oldest: the picker refuses, so does the gate */
        banks[(active + 2) % COUNT].generation = 120;
        p = good();
        CHECK_EQ(p.target, -1);
        CHECK_EQ(ab_pre_check(&p), AB_STOP_TARGET);
    }
}

TEST(the_flash_after_the_write_must_show_the_new_bank_with_both_values_right)
{
    struct ab_post a = {.active = 8, .target = 8, .gen = 189, .new_gen = 189, .parse_err = 0, .crc_bad = 0,
                        .alt_ok = true, .boot_ok = true, .others_same = true};
    struct ab_post b;

    CHECK_EQ(ab_post_check(&a), AB_GO);
    b = a, b.active = 7;
    CHECK_EQ(ab_post_check(&b), AB_STOP_VERIFY);
    b = a, b.active = -1;
    CHECK_EQ(ab_post_check(&b), AB_STOP_VERIFY);
    b = a, b.gen = 188;
    CHECK_EQ(ab_post_check(&b), AB_STOP_VERIFY);
    b = a, b.parse_err = -1;
    CHECK_EQ(ab_post_check(&b), AB_STOP_VERIFY);
    b = a, b.crc_bad = 1;
    CHECK_EQ(ab_post_check(&b), AB_STOP_VERIFY);
    b = a, b.alt_ok = false;
    CHECK_EQ(ab_post_check(&b), AB_STOP_VERIFY);
    b = a, b.boot_ok = false;
    CHECK_EQ(ab_post_check(&b), AB_STOP_VERIFY);
}

TEST(post_needs_others_same)
{
    struct ab_post a = {.active = 8, .target = 8, .gen = 189, .new_gen = 189, .alt_ok = true, .boot_ok = true,
                        .others_same = false};

    CHECK_EQ(ab_post_check(&a), AB_STOP_VERIFY); /* a record that is not ours reads back changed */
    a.others_same = true;
    CHECK_EQ(ab_post_check(&a), AB_GO);
}

/* a second write in one boot: the active bank is the one this boot wrote, which the ADT's nvram-current-bank cannot say */
TEST(pre_accepts_bank_written_this_boot)
{
    struct ab_pre p;

    ring();
    banks[8].generation = 189; /* this boot wrote bank8, gen 189: it is the active bank now */
    p = good();
    p.cur_bank = 7;            /* the ADT still says iBoot's bank */
    p.written_bank = -1, p.written_gen = 0;
    CHECK_EQ(p.active, 8);
    CHECK_EQ(p.target, 9);
    CHECK_EQ(ab_pre_check(&p), AB_STOP_CUR);
    p.written_bank = 8, p.written_gen = 189;
    CHECK_EQ(ab_pre_check(&p), AB_GO);

    banks[8].generation = 190; /* something wrote the active bank again (iBoot appends, macOS writes): not ours any more */
    p = good();
    p.cur_bank = 7, p.written_bank = 8, p.written_gen = 189;
    CHECK_EQ(ab_pre_check(&p), AB_STOP_CUR);

    banks[8].generation = 189; /* the bank this boot wrote is not the active one */
    p = good();
    p.cur_bank = 7, p.written_bank = 7, p.written_gen = 189;
    CHECK_EQ(ab_pre_check(&p), AB_STOP_CUR);
    p.written_bank = 8, p.written_gen = 0; /* "none" is generation 0, whatever the bank */
    CHECK_EQ(ab_pre_check(&p), AB_STOP_CUR);
    p.jedec = 0; /* the relaxation moves no other gate */
    p.written_gen = 189;
    CHECK_EQ(ab_pre_check(&p), AB_STOP_JEDEC);

    /* a struct that never set the fields (bank 0, generation 0) must not read as a write of this boot, even on a bank of generation 0 */
    ring();
    banks[0].generation = 0;
    p = good();
    p.active = 0, p.cur_bank = 5, p.target = 1, p.written_bank = 0, p.written_gen = 0;
    CHECK_EQ(ab_pre_check(&p), AB_STOP_CUR);
}

static const uint8_t OB_G[16] = {0xfd, 0x40, 0x37, 0x08, 0xaa, 0x82, 0x46, 0x78, 0x8a, 0xbd, 0x05, 0x81, 0x76, 0x11, 0x4e, 0x5a};

/* the writer cannot say an Apple variable: only our GUID with ob- names, and the one alt-boot-volume of altboot */
TEST(vars_policy_names_only_ours)
{
    struct nvb_var ok[2] = {{OB_G, "ob-autoboot", "1"}, {OB_G, "ob-default", NULL}};
    struct nvb_var five[5] = {{OB_G, "ob-a", "1"}, {OB_G, "ob-b", "1"}, {OB_G, "ob-c", "1"}, {OB_G, "ob-d", "1"}, {OB_G, "ob-e", "1"}};
    struct nvb_var alt = {NVB_SYS_GUID, "alt-boot-volume", "x"};
    struct nvb_var bad;

    CHECK(ab_vars_ok(ok, 2, true));
    CHECK(ab_vars_ours(ok, 2));
    CHECK(!ab_vars_ok(ok, 2, false)); /* the gate is off: not even ours */
    CHECK(!ab_vars_ok(ok, 0, true));
    CHECK(!ab_vars_ok(NULL, 1, true));
    CHECK(!ab_vars_ok(five, 5, true));
    CHECK(ab_vars_ok(five, 4, true));

    bad = (struct nvb_var){OB_G, "boot-args", "-v"};
    CHECK(!ab_vars_ok(&bad, 1, true)); /* our GUID, an Apple name */
    bad = (struct nvb_var){OB_G, "ob-", "1"};
    CHECK(!ab_vars_ok(&bad, 1, true)); /* the prefix alone is not a name */
    bad = (struct nvb_var){OB_G, "OB-autoboot", "1"};
    CHECK(!ab_vars_ok(&bad, 1, true));
    bad = (struct nvb_var){NVB_SYS_GUID, "ob-autoboot", "1"};
    CHECK(!ab_vars_ok(&bad, 1, true)); /* an ob- name under the System GUID */
    bad = (struct nvb_var){NULL, "ob-autoboot", "1"};
    CHECK(!ab_vars_ok(&bad, 1, true));
    bad = (struct nvb_var){OB_G, NULL, "1"};
    CHECK(!ab_vars_ok(&bad, 1, true));
    ok[1].name = "boot-volume";
    CHECK(!ab_vars_ok(ok, 2, true)); /* one foreign name spoils the call */

    CHECK(ab_vars_ok(&alt, 1, false)); /* altboot's variable, with or without the settings gate */
    CHECK(ab_vars_ok(&alt, 1, true));
    CHECK(!ab_vars_ours(&alt, 1)); /* the settings writer never takes it */
    alt.value = NULL;
    CHECK(!ab_vars_ok(&alt, 1, false)); /* never a delete of it */
    alt = (struct nvb_var){NVB_SYS_GUID, "boot-volume", "x"};
    CHECK(!ab_vars_ok(&alt, 1, true));
    alt = (struct nvb_var){NVB_SYS_GUID, "alt-boot-volume", "x"};
    ok[1] = alt;
    ok[0].name = "ob-autoboot";
    CHECK(!ab_vars_ok(ok, 2, true)); /* alt-boot-volume only on its own */
}

TEST(every_verdict_and_every_builder_refusal_has_its_own_text)
{
    const char *seen[16];
    int n = 0;

    for (int v = AB_GO; v <= AB_STOP_VERIFY; v++) {
        const char *t = ab_verdict_text(v);

        CHECK(strcmp(t, "?"));
        for (int i = 0; i < n; i++)
            CHECK(strcmp(seen[i], t));
        seen[n++] = t;
    }
    CHECK_STR(ab_verdict_text(AB_STOP_VERIFY + 1), "?");
    CHECK_STR(ab_verdict_text(-1), "?");

    n = 0;
    for (int rc = NVB_E_STATE; rc <= NVB_E_HDR; rc++) { /* -13 .. -1 */
        const char *t = ab_build_text(rc);

        CHECK(strcmp(t, "?"));
        for (int i = 0; i < n; i++)
            CHECK(strcmp(seen[i], t));
        seen[n++] = t;
    }
    CHECK_EQ(n, 13);
    CHECK_STR(ab_build_text(NVB_OK), "?");
    CHECK_STR(ab_build_text(NVB_NOOP), "?");
    CHECK_STR(ab_build_text(NVB_E_STATE - 1), "?");
}
