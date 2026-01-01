// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The settings writer (ob_settings_write.c) with the NVRAM commit stubbed: what it refuses before the flash is
 * touched, what it passes on, and what this boot's settings are after a write (design Am1.3). The group is built
 * twice: ob_settings_write with the gate flag off (the default of every build), ob_settings_write_on with
 * -DOB_SETTINGS_WRITE=1. nvram_commit stands for bootmac.c: a call of it is the first step toward the flash, so a
 * refusal is proven by a call count of 0. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dbg_test.h"
#include "bootmac.h"
#include "ob_settings_write.h"

static const u8 OB[16] = OB_NV_GUID;
static const u8 SYSG[16] = {0x40, 0xA0, 0xDD, 0xD2, 0x77, 0xF8, 0x43, 0x92, 0xB4, 0xA3, 0x1E, 0x73, 0x04, 0x20, 0x65, 0x16};

static int calls, stub_rc;
static struct nvram_commit_req seen;
static struct nvb_var seen_var;
static char seen_hint[128];
static const u8 *stub_img;
static struct ob_settings boot_s;

int nvram_commit(const struct nvram_commit_req *q, char *out, size_t max, struct bootmac_restart *r)
{
    calls++;
    seen = *q;
    seen_var = q->vars[0];
    snprintf(seen_hint, sizeof seen_hint, "%s", q->hint);
    snprintf(out, max, "stub\n");
    *r = (struct bootmac_restart){.bank = -1, .why = ""};
    if (stub_rc == 0 && stub_img) {
        r->bank = 9, r->gen = 188, r->img = stub_img, r->img_len = 0x10000;
    }
    return stub_rc;
}

const struct ob_settings *ob_settings_boot(void)
{
    return &boot_s;
}

static void reset(void)
{
    calls = 0, stub_rc = 0, stub_img = NULL;
    memset(&seen, 0, sizeof seen);
}

static char text[512];

TEST(vars_refuse_foreign)
{
    struct nvb_var foreign = {OB, "boot-args", "-v"}, system = {SYSG, "ob-autoboot", "1"};
    struct nvb_var five[5] = {{OB, "ob-a", "1"}, {OB, "ob-b", "1"}, {OB, "ob-c", "1"}, {OB, "ob-d", "1"}, {OB, "ob-e", "1"}};
    struct nvb_var mixed[2] = {{OB, "ob-autoboot", "1"}, {OB, "alt-boot-volume", "x"}};

    reset();
    CHECK_EQ(ob_settings_commit(&foreign, 1, 0, true, text, sizeof text), OBW_REFUSED); /* our GUID, an Apple name */
    CHECK_EQ(ob_settings_commit(&system, 1, 0, true, text, sizeof text), OBW_REFUSED);  /* an ob- name, Apple's GUID */
    CHECK_EQ(ob_settings_commit(five, 5, 0, true, text, sizeof text), OBW_REFUSED);
    CHECK_EQ(ob_settings_commit(mixed, 2, 0, false, text, sizeof text), OBW_REFUSED);
    CHECK_EQ(ob_settings_commit(NULL, 1, 0, true, text, sizeof text), OBW_REFUSED);
    CHECK_EQ(calls, 0); /* the flash was never asked for anything */
    CHECK(strstr(text, "REFUSED"));
}

#if !OB_SETTINGS_WRITE
TEST(gate_off_refuses_everything)
{
    struct nvb_var ours = {OB, "ob-autoboot", "0"};

    reset();
    CHECK_EQ(ob_settings_commit(&ours, 1, 0, false, text, sizeof text), OBW_REFUSED);
    CHECK_EQ(ob_settings_commit(&ours, 1, 0, true, text, sizeof text), OBW_REFUSED);
    CHECK_EQ(calls, 0);
    CHECK(strstr(text, "OB_SETTINGS_WRITE"));
}
#else
TEST(an_ours_var_reaches_the_commit_with_its_plan_hint)
{
    struct nvb_var ours = {OB, "ob-autoboot", "0"}, del = {OB, "ob-default", NULL};

    reset();
    CHECK_EQ(ob_settings_commit(&ours, 1, 0, false, text, sizeof text), OBW_OK);
    CHECK_EQ(calls, 1);
    CHECK_EQ(seen.n, 1);
    CHECK_EQ(seen.token, 0);
    CHECK(!seen.own_token);
    CHECK_STR(seen.tag, "obset");
    CHECK_STR(seen_hint, "obset ob-autoboot 0");
    CHECK_STR(seen_var.name, "ob-autoboot");
    CHECK_STR(text, "stub\n");

    CHECK_EQ(ob_settings_commit(&del, 1, 0xABCD, true, text, sizeof text), OBW_OK);
    CHECK_EQ(seen.token, 0xABCD);
    CHECK(seen.own_token);
    CHECK_STR(seen_hint, "obset ob-default -d");
}

TEST(every_commit_result_has_its_own_obw_code)
{
    static const int rm[] = {0, BOOTMAC_RM_NOOP, BOOTMAC_RM_STOP, BOOTMAC_RM_FAILED, BOOTMAC_RM_WEDGED, BOOTMAC_RM_LATCHED};
    static const int obw[] = {OBW_OK, OBW_NOOP, OBW_STOP, OBW_FAILED, OBW_WEDGED, OBW_LATCHED};
    struct nvb_var ours = {OB, "ob-autoboot", "0"};

    for (unsigned i = 0; i < sizeof rm / sizeof rm[0]; i++) {
        reset();
        stub_rc = rm[i];
        CHECK_EQ(ob_settings_commit(&ours, 1, 0, true, text, sizeof text), obw[i]);
    }
}

static u8 fix[0x10000], img[0x10000];

TEST(settings_now_shows_this_boots_write_and_only_a_written_one)
{
    struct nvb_var v[2] = {{OB, "ob-autoboot", "1"}, {OB, "ob-timeout", "7"}};
    struct nvram_build bi;
    FILE *f = fopen("fixtures/nvram-bank-sanitized.bin", "rb");

    CHECK(f != NULL);
    if (!f)
        exit(1);
    CHECK_EQ(fread(fix, 1, sizeof fix, f), sizeof fix);
    fclose(f);
    ob_settings_parse(fix, sizeof fix, &boot_s);
    CHECK_EQ(boot_s.state[OBV_AUTOBOOT], OBVS_ABSENT);
    CHECK(ob_settings_now() == &boot_s); /* nothing written yet: the ADT copy is the truth */

    reset();
    stub_rc = BOOTMAC_RM_FAILED;
    CHECK_EQ(ob_settings_commit(v, 2, 0, true, text, sizeof text), OBW_FAILED);
    stub_rc = BOOTMAC_RM_NOOP;
    CHECK_EQ(ob_settings_commit(v, 2, 0, true, text, sizeof text), OBW_NOOP);
    CHECK(ob_settings_now() == &boot_s);

    CHECK_EQ(nvram_build_vars(fix, sizeof fix, v, 2, img, sizeof img, &bi), NVB_OK);
    stub_rc = 0, stub_img = img;
    CHECK_EQ(ob_settings_commit(v, 2, 0, true, text, sizeof text), OBW_OK);
    CHECK(ob_settings_now() != &boot_s);
    CHECK_EQ(ob_settings_now()->state[OBV_AUTOBOOT], OBVS_OK);
    CHECK(ob_settings_now()->autoboot);
    CHECK_EQ(ob_settings_now()->timeout_s, 7);
    CHECK_EQ(ob_settings_now()->generation, 188);
    CHECK_EQ(boot_s.state[OBV_AUTOBOOT], OBVS_ABSENT); /* the ADT copy itself stays stale */
}
#endif
