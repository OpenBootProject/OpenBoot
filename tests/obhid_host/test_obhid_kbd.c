// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "dbg_test.h"
#include "obhid.h"
#include "fixtures.h"

TEST(test_kbd_passthrough_fixtures)
{
    int fn_seen = 0;
    for (int i = 0; i < FX_KEYLOG_N; i++) {
        uint8_t out[10] = {0};
        CHECK_EQ(obhid_kbd_build(fx_keylog[i].data, fx_keylog[i].len, out), 10);
        CHECK_MEM(out, fx_keylog[i].data, 10);
        fn_seen |= out[9] == 0x02;
    }
    CHECK_EQ(fn_seen, 1); /* the Fn bit survives */
}

TEST(test_kbd_rejects)
{
    uint8_t body[11] = {0x01};
    uint8_t out[10];
    CHECK_EQ(obhid_kbd_build(body, 9, out), -1);
    CHECK_EQ(obhid_kbd_build(body, 11, out), -1);
    body[0] = 0x3F;
    CHECK_EQ(obhid_kbd_build(body, 10, out), -1);
    body[0] = 0x52;
    CHECK_EQ(obhid_kbd_build(body, 10, out), -1);
}

/* ---- C6: Fn layer and consumer keys (obhid_kbd_fn) ---- */

/* usages as bytes of the device report: mods, then up to 6 keys, then byte 9 */
static int fn_feed(struct obhid_fn *f, uint8_t mods, const uint8_t *keys, uint8_t b9, uint8_t out[10], uint8_t *cons)
{
    uint8_t in[10] = {0x01, mods, 0};
    for (int i = 0; i < 6 && keys && keys[i]; i++)
        in[3 + i] = keys[i];
    in[9] = b9;
    return obhid_kbd_fn(f, in, out, cons);
}

static int fn_feed1(struct obhid_fn *f, uint8_t key, uint8_t b9, uint8_t out[10], uint8_t *cons)
{
    uint8_t k[2] = {key, 0};
    return fn_feed(f, 0, k, b9, out, cons);
}

static void expect_keys(const uint8_t out[10], uint8_t k0, uint8_t k1, uint8_t k2)
{
    CHECK_EQ(out[0], 0x01);
    CHECK_EQ(out[3], k0);
    CHECK_EQ(out[4], k1);
    CHECK_EQ(out[5], k2);
    CHECK_EQ(out[6] | out[7] | out[8], 0);
}

TEST(test_fn_fkeys_fixture)
{
    struct obhid_fn f;
    uint8_t out[10], cons = 0;
    static const uint8_t want[13] = {0, 0x80, 0x40, 0, 0, 0, 0, 0x02, 0x04, 0x01, 0x08, 0x20, 0x10};

    obhid_fn_init(&f, OBHID_FN_MODE_FKEYS, 1);
    for (int i = 14; i <= 25; i++) {                       /* no Fn: F-keys, unchanged */
        obhid_kbd_fn(&f, fx_keylog[i].data, out, &cons);
        CHECK_MEM(out, fx_keylog[i].data, 10);
        CHECK_EQ(cons, 0);
    }
    obhid_fn_reset(&f);
    for (int i = 26; i <= 38; i++) {                       /* each report replaces the previous: the fixtures are single-key states */
        obhid_kbd_fn(&f, fx_keylog[i].data, out, &cons);
        CHECK_EQ(cons, want[i - 26]);
        CHECK_EQ(out[9], 0x02);
        uint8_t u = fx_keylog[i].data[3];
        if (u >= 0x3C && u <= 0x3F)
            expect_keys(out, u, 0, 0);                     /* F3-F6 always F-keys */
        else
            expect_keys(out, 0, 0, 0);                     /* Fn alone and the media keys: no keyboard usage */
    }
}

TEST(test_fn_media_fixture)
{
    struct obhid_fn f;
    uint8_t out[10], cons = 0;
    static const uint8_t want[12] = {0x80, 0x40, 0, 0, 0, 0, 0x02, 0x04, 0x01, 0x08, 0x20, 0x10};

    obhid_fn_init(&f, OBHID_FN_MODE_MEDIA, 1);
    for (int i = 14; i <= 25; i++) {
        obhid_kbd_fn(&f, fx_keylog[i].data, out, &cons);
        CHECK_EQ(cons, want[i - 14]);
        uint8_t u = fx_keylog[i].data[3];
        if (u >= 0x3C && u <= 0x3F)
            expect_keys(out, u, 0, 0);
        else
            expect_keys(out, 0, 0, 0);
    }
    obhid_fn_reset(&f);
    for (int i = 27; i <= 38; i++) {                       /* Fn inverts the meaning: all F-keys */
        obhid_kbd_fn(&f, fx_keylog[i].data, out, &cons);
        CHECK_EQ(cons, 0);
        CHECK_MEM(out, fx_keylog[i].data, 10);
    }
}

TEST(test_fn_meaning_fixed_at_press)
{
    struct obhid_fn f;
    uint8_t out[10], cons = 0;

    obhid_fn_init(&f, OBHID_FN_MODE_FKEYS, 1);
    fn_feed1(&f, 0x44, 0x02, out, &cons);                  /* Fn + F11 */
    CHECK_EQ(cons, 0x20);
    CHECK_EQ(fn_feed1(&f, 0x44, 0x00, out, &cons), 0);     /* Fn released, F11 still down */
    CHECK_EQ(cons, 0x20);
    expect_keys(out, 0, 0, 0);                             /* no 0x44 appears */
    CHECK_EQ(fn_feed1(&f, 0, 0x00, out, &cons), 1);        /* F11 up */
    CHECK_EQ(cons, 0);
    expect_keys(out, 0, 0, 0);

    /* the converse: F11 down as a plain F-key, Fn pressed afterwards, stays an F-key */
    fn_feed1(&f, 0x44, 0x00, out, &cons);
    CHECK_EQ(cons, 0);
    expect_keys(out, 0x44, 0, 0);
    fn_feed1(&f, 0x44, 0x02, out, &cons);
    CHECK_EQ(cons, 0);
    expect_keys(out, 0x44, 0, 0);
}

TEST(test_fn_arrows)
{
    static const uint8_t src[6] = {0x50, 0x52, 0x2A, 0x4F, 0x51, 0x28};
    static const uint8_t dst[6] = {0x4A, 0x4B, 0x4C, 0x4D, 0x4E, 0x58};
    struct obhid_fn f;
    uint8_t out[10], cons = 0;

    for (int mode = 0; mode < 2; mode++) {                 /* the remap does not depend on FnMode */
        for (int i = 0; i < 6; i++) {
            obhid_fn_init(&f, (uint8_t)mode, 1);
            fn_feed1(&f, src[i], 0x00, out, &cons);        /* without Fn: passes */
            expect_keys(out, src[i], 0, 0);
            fn_feed1(&f, 0, 0x00, out, &cons);
            fn_feed1(&f, src[i], 0x02, out, &cons);
            expect_keys(out, dst[i], 0, 0);
            CHECK_EQ(cons, 0);
        }
    }
    /* Fn released while Left is held: Home stays until Left is up */
    obhid_fn_init(&f, OBHID_FN_MODE_FKEYS, 1);
    fn_feed1(&f, 0x50, 0x02, out, &cons);
    expect_keys(out, 0x4A, 0, 0);
    fn_feed1(&f, 0x50, 0x00, out, &cons);
    expect_keys(out, 0x4A, 0, 0);
    fn_feed1(&f, 0, 0x00, out, &cons);
    expect_keys(out, 0, 0, 0);
    /* Left first, Fn afterwards: stays Left */
    fn_feed1(&f, 0x50, 0x00, out, &cons);
    fn_feed1(&f, 0x50, 0x02, out, &cons);
    expect_keys(out, 0x50, 0, 0);
}

TEST(test_fn_brightness_exclusive)
{
    struct obhid_fn f;
    uint8_t out[10], cons = 0;
    uint8_t both[3] = {0x3A, 0x3B, 0}, only2[2] = {0x3B, 0}, only1[2] = {0x3A, 0};

    obhid_fn_init(&f, OBHID_FN_MODE_FKEYS, 1);
    fn_feed(&f, 0, only1, 0x02, out, &cons);
    CHECK_EQ(cons, 0x80);
    fn_feed(&f, 0, both, 0x02, out, &cons);                /* F2 joins while F1 is down: suppressed */
    CHECK_EQ(cons, 0x80);
    expect_keys(out, 0, 0, 0);
    fn_feed(&f, 0, only2, 0x02, out, &cons);              /* F1 up: F2 stays suppressed until its own release */
    CHECK_EQ(cons, 0);
    expect_keys(out, 0, 0, 0);
    fn_feed(&f, 0, NULL, 0x02, out, &cons);
    fn_feed(&f, 0, only2, 0x02, out, &cons);              /* F2 pressed again, nothing else down: brightness up */
    CHECK_EQ(cons, 0x40);
    /* the other order */
    fn_feed(&f, 0, NULL, 0x02, out, &cons);
    CHECK_EQ(cons, 0);
    fn_feed(&f, 0, only2, 0x02, out, &cons);
    fn_feed(&f, 0, both, 0x02, out, &cons);               /* F1 joins while F2 is down */
    CHECK_EQ(cons, 0x40);
    /* volume and brightness together are fine */
    obhid_fn_reset(&f);
    {
        uint8_t k[3] = {0x3A, 0x45, 0};
        fn_feed(&f, 0, k, 0x02, out, &cons);
        CHECK_EQ(cons, 0x90);
    }
}

TEST(test_fn_consumer_off)
{
    struct obhid_fn f;
    uint8_t out[10], cons = 0;

    obhid_fn_init(&f, OBHID_FN_MODE_FKEYS, 0);
    fn_feed1(&f, 0x45, 0x02, out, &cons);                  /* Fn+F12: no consumer collection, the F-key goes through */
    expect_keys(out, 0x45, 0, 0);
    CHECK_EQ(cons, 0);
    fn_feed1(&f, 0x50, 0x02, out, &cons);                  /* the remaps still work */
    expect_keys(out, 0x4A, 0, 0);
    obhid_fn_init(&f, OBHID_FN_MODE_MEDIA, 0);
    fn_feed1(&f, 0x3A, 0x00, out, &cons);                  /* MEDIA mode without the collection: F1 */
    expect_keys(out, 0x3A, 0, 0);
    CHECK_EQ(cons, 0);
}

TEST(test_fn_other_keys_and_mods)
{
    struct obhid_fn f;
    uint8_t out[10], cons = 0, in[10] = {0x01, 0x02, 0, 0x04, 0, 0, 0, 0, 0, 0x01};

    obhid_fn_init(&f, OBHID_FN_MODE_FKEYS, 1);
    obhid_kbd_fn(&f, in, out, &cons);
    CHECK_MEM(out, in, 10);                                /* LShift + 'a', byte 9 (Eject bit) copied */
    in[9] = 0x02;
    obhid_kbd_fn(&f, in, out, &cons);
    CHECK_MEM(out, in, 10);                                /* with Fn too: 'a' is not a remap source */
    CHECK_EQ(cons, 0);
}

/* Fn = byte 9 bits 1-7 (PROVEN); bit 0 (Consumer Eject) alone is not Fn */
TEST(test_fn_byte9_bits)
{
    struct obhid_fn f;
    uint8_t out[10], cons = 0;

    obhid_fn_init(&f, OBHID_FN_MODE_FKEYS, 1);
    fn_feed1(&f, 0x45, 0x01, out, &cons);
    CHECK_EQ(cons, 0);
    expect_keys(out, 0x45, 0, 0);
    CHECK_EQ(out[9], 0x01);
    fn_feed1(&f, 0, 0x00, out, &cons);
    for (int b = 1; b < 8; b++) {
        fn_feed1(&f, 0x45, (uint8_t)(1u << b), out, &cons);
        CHECK_EQ(cons, 0x10);
        fn_feed1(&f, 0, 0x00, out, &cons);
    }
    fn_feed1(&f, 0x45, 0x03, out, &cons);                  /* Eject + Fn */
    CHECK_EQ(cons, 0x10);
}

TEST(test_fn_rollover)
{
    struct obhid_fn f;
    uint8_t out[10], cons = 0, in[10] = {0x01, 0, 0, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x02};

    obhid_fn_init(&f, OBHID_FN_MODE_FKEYS, 1);
    fn_feed1(&f, 0x45, 0x02, out, &cons);                  /* Fn+F12 held */
    CHECK_EQ(cons, 0x10);
    CHECK_EQ(obhid_kbd_fn(&f, in, out, &cons), 0);         /* phantom report: passes through, state unchanged */
    CHECK_MEM(out, in, 10);
    CHECK_EQ(cons, 0x10);
    CHECK_EQ(f.nkeys, 1);
    fn_feed1(&f, 0x45, 0x02, out, &cons);                  /* the held key is still the same press */
    CHECK_EQ(cons, 0x10);
    fn_feed1(&f, 0, 0x02, out, &cons);
    CHECK_EQ(cons, 0);
}

TEST(test_fn_changed_and_reset)
{
    struct obhid_fn f;
    uint8_t out[10], cons = 0;

    obhid_fn_init(&f, 7, 1);                               /* any other mode -> FKEYS */
    CHECK_EQ(f.mode, OBHID_FN_MODE_FKEYS);
    CHECK_EQ(fn_feed1(&f, 0x45, 0x02, out, &cons), 1);
    CHECK_EQ(fn_feed1(&f, 0x45, 0x02, out, &cons), 0);     /* same state: no consumer change */
    obhid_fn_reset(&f);
    CHECK_EQ(f.nkeys, 0);
    CHECK_EQ(f.consumer, 0);
    CHECK_EQ(f.mode, OBHID_FN_MODE_FKEYS);
    CHECK_EQ(f.consumer_on, 1);
    CHECK_EQ(fn_feed1(&f, 0x45, 0x02, out, &cons), 1);     /* after a reset the held key is a new press */
    CHECK_EQ(cons, 0x10);
}

TEST(test_fn_six_keys)
{
    struct obhid_fn f;
    uint8_t out[10], cons = 0, k[7] = {0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0};

    obhid_fn_init(&f, OBHID_FN_MODE_FKEYS, 1);
    fn_feed(&f, 0, k, 0x02, out, &cons);
    CHECK_MEM(out + 3, k, 6);
    CHECK_EQ(f.nkeys, 6);
}
