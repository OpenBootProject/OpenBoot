// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* fwpin.c: the N1 firmware pin check. Synthetic digests and GUIDs only. */
#include <string.h>
#include "dbg_test.h"
#include "fwpin.h"
#include "sha256.h"

static u8 blob[0x4000 + 5];

static void pinned(struct obslot_view *s, u32 version)
{
    memset(s, 0, sizeof *s);
    for (u32 i = 0; i < sizeof blob; i++)
        blob[i] = (u8)(i * 7 + 1);
    s->version = version;
    s->n1_size = sizeof blob;
    sha256(blob, sizeof blob, s->n1_sha256);
    for (u32 i = 0; i < 16; i++)
        s->esp_guid[i] = (u8)(0xa0 + i);
}

TEST(pin_ok)
{
    struct obslot_view s;
    const char *why = "x";

    pinned(&s, 2);
    CHECK_EQ(fwpin_check(&s, blob, sizeof blob, &why), FWPIN_OK);
    CHECK_STR(why, "");
}

TEST(no_slot_refused)
{
    const char *why;

    CHECK_EQ(fwpin_check(NULL, blob, sizeof blob, &why), FWPIN_NO_SLOT);
    CHECK_STR(why, "no-slot");
}

TEST(v1_slot_no_pin_refused_in_release)
{
    struct obslot_view s;
    const char *why;

    pinned(&s, 1);
    s.n1_size = 0;
    memset(s.n1_sha256, 0, 32);
    CHECK_EQ(fwpin_check(&s, blob, sizeof blob, &why), FWPIN_NO_PIN);
    CHECK_STR(why, "no-pin");
    pinned(&s, 2);
    s.n1_size = 0; /* a v2 slot that pins nothing */
    CHECK_EQ(fwpin_check(&s, blob, sizeof blob, &why), FWPIN_NO_PIN);
    pinned(&s, 1); /* a view claiming version 1 never pins, whatever its fields say */
    CHECK_EQ(fwpin_check(&s, blob, sizeof blob, &why), FWPIN_NO_PIN);
}

TEST(size_mismatch)
{
    struct obslot_view s;
    const char *why;

    pinned(&s, 2);
    CHECK_EQ(fwpin_check(&s, blob, sizeof blob - 1, &why), FWPIN_SIZE);
    CHECK_STR(why, "size");
    CHECK_EQ(fwpin_check(&s, blob, sizeof blob + 1, &why), FWPIN_SIZE);
    CHECK_EQ(fwpin_check(&s, NULL, sizeof blob, &why), FWPIN_SIZE);
}

TEST(sha_mismatch)
{
    struct obslot_view s;
    const char *why;

    pinned(&s, 2);
    blob[sizeof blob - 1] ^= 1;
    CHECK_EQ(fwpin_check(&s, blob, sizeof blob, &why), FWPIN_SHA256);
    CHECK_STR(why, "sha256");
    blob[sizeof blob - 1] ^= 1;
    blob[0] ^= 0x80;
    CHECK_EQ(fwpin_check(&s, blob, sizeof blob, &why), FWPIN_SHA256);
}

TEST(esp_guid_differs_from_window_esp)
{
    struct obslot_view s;
    u8 win[16];
    const char *why;

    pinned(&s, 2);
    memcpy(win, s.esp_guid, 16);
    CHECK_EQ(fwpin_esp(&s, win, &why), FWPIN_OK);
    win[15] ^= 1;
    CHECK_EQ(fwpin_esp(&s, win, &why), FWPIN_ESP);
    CHECK_STR(why, "esp");
}

TEST(lookup_works_with_window_refused)
{ /* no window: the slot's esp_guid alone names the file system; the pin check does not need a window */
    struct obslot_view s;
    const char *why;

    pinned(&s, 2);
    CHECK_EQ(fwpin_esp(&s, NULL, &why), FWPIN_OK);
    CHECK_EQ(fwpin_check(&s, blob, sizeof blob, &why), FWPIN_OK);
}

TEST(file_name_from_the_pin)
{
    struct obslot_view s;
    char name[FWPIN_NAME_MAX];

    pinned(&s, 2);
    for (u32 i = 0; i < 32; i++)
        s.n1_sha256[i] = (u8)(0x10 + 0x11 * i);
    CHECK(fwpin_name(&s, name));
    CHECK_STR(name, "n1-1021324354657687.bin");
    s.n1_size = 0;
    CHECK(!fwpin_name(&s, name));
    CHECK(!fwpin_name(NULL, name));
}
