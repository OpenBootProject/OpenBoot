// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Keyboard reports (D§5, E§3.1): the device's 10-byte report 0x01 is already the layout Windows gets; the Fn layer (C6)
 * then rewrites the top row and four Fn+key pairs. */
#include <string.h>
#include "obhid.h"

int obhid_kbd_build(const uint8_t *body, uint32_t len, uint8_t out[10])
{
    if (len != 10 || body[0] != 0x01)
        return -1;
    memcpy(out, body, 10);
    return 10;
}

#define ACT_PASS     0x00
#define ACT_CONSUMER 0x80
#define ACT_SUPPRESS 0xFF
#define BR_DOWN      0x80   /* report 7 bit 7: 0x70 Brightness Down (F1) */
#define BR_UP        0x40   /* report 7 bit 6: 0x6F Brightness Up (F2) */

/* PROVEN (task text + registry FnFunctionUsageMap): keyboard-page usage -> report 7 bit (order of
 * obhid_desc.c frag_consumer). F3-F6 (0x3C-0x3F) are deliberately absent. */
static const struct { uint8_t usage, bit; } media_map[] = {
    {0x3A, 7}, {0x3B, 6}, {0x40, 1}, {0x41, 2}, {0x42, 0}, {0x43, 3}, {0x44, 5}, {0x45, 4},
};
/* PROVEN (FnKeyboardUsageMap): Fn + key -> keyboard-page usage */
static const struct { uint8_t from, to; } remap[] = {
    {0x50, 0x4A}, {0x52, 0x4B}, {0x2A, 0x4C}, {0x4F, 0x4D}, {0x51, 0x4E}, {0x28, 0x58},
};

void obhid_fn_init(struct obhid_fn *f, uint8_t mode, uint8_t consumer_on)
{
    memset(f, 0, sizeof(*f));
    f->mode = mode == OBHID_FN_MODE_MEDIA ? OBHID_FN_MODE_MEDIA : OBHID_FN_MODE_FKEYS;
    f->consumer_on = consumer_on != 0;
}

void obhid_fn_reset(struct obhid_fn *f)
{
    memset(f->held, 0, sizeof(f->held));
    memset(f->act, 0, sizeof(f->act));
    f->nkeys = 0;
    f->consumer = 0;
}

static int is_consumer_act(uint8_t a)
{
    return (a & 0xF8) == ACT_CONSUMER;   /* 0x80|b, b < 8; 0xFF (suppressed) has bits 3-6 set */
}

static int held_index(const struct obhid_fn *f, uint8_t usage)
{
    for (int i = 0; i < f->nkeys; i++)
        if (f->held[i] == usage)
            return i;
    return -1;
}

static int in_report(const uint8_t in[10], uint8_t usage)
{
    for (int i = 3; i <= 8; i++)
        if (in[i] == usage)
            return 1;
    return 0;
}

static int repeated(const uint8_t in[10], int i)
{
    for (int j = 3; j < i; j++)
        if (in[j] == in[i])
            return 1;
    return 0;
}

static uint8_t press_action(const struct obhid_fn *f, uint8_t usage, int fn_held)
{
    if (f->consumer_on && ((f->mode == OBHID_FN_MODE_MEDIA) != (fn_held != 0))) {
        for (unsigned i = 0; i < sizeof(media_map) / sizeof(media_map[0]); i++) {
            if (media_map[i].usage != usage)
                continue;
            uint8_t bit = (uint8_t)(1u << media_map[i].bit);
            /* the two brightness keys exclude each other until the first one is released */
            if ((bit == BR_DOWN && (f->consumer & BR_UP)) || (bit == BR_UP && (f->consumer & BR_DOWN)))
                return ACT_SUPPRESS;
            return (uint8_t)(ACT_CONSUMER | media_map[i].bit);
        }
    }
    if (fn_held)
        for (unsigned i = 0; i < sizeof(remap) / sizeof(remap[0]); i++)
            if (remap[i].from == usage)
                return remap[i].to;
    return ACT_PASS;
}

int obhid_kbd_fn(struct obhid_fn *f, const uint8_t in[10], uint8_t kbd_out[10], uint8_t *consumer)
{
    int fn_held = (in[9] & 0xFE) != 0;
    uint8_t before = f->consumer, n = 0;

    if (in[3] == 0x01) {   /* ErrorRollOver: nothing known about the keys, keep what is held */
        memcpy(kbd_out, in, 10);
        *consumer = f->consumer;
        return 0;
    }
    /* (1) releases: a consumer act clears its bit */
    for (int i = 0; i < f->nkeys; i++) {
        if (in_report(in, f->held[i])) {
            f->held[n] = f->held[i];
            f->act[n++] = f->act[i];
        } else if (is_consumer_act(f->act[i])) {
            f->consumer &= (uint8_t)~(1u << (f->act[i] & 7));
        }
    }
    for (int i = n; i < OBHID_FN_KEYS; i++)
        f->held[i] = f->act[i] = 0;
    f->nkeys = n;
    /* (2) presses in report order; the meaning is fixed now, a later Fn change does not move it */
    for (int i = 3; i <= 8; i++) {
        uint8_t u = in[i], a;

        if (u == 0 || held_index(f, u) >= 0 || f->nkeys >= OBHID_FN_KEYS)
            continue;
        a = press_action(f, u, fn_held);
        if (is_consumer_act(a))
            f->consumer |= (uint8_t)(1u << (a & 7));
        f->held[f->nkeys] = u;
        f->act[f->nkeys++] = a;
    }
    /* (3) report 1 for Windows */
    memset(kbd_out, 0, 10);
    kbd_out[0] = in[0];
    kbd_out[1] = in[1];
    kbd_out[2] = in[2];
    kbd_out[9] = in[9];
    n = 0;
    for (int i = 3; i <= 8; i++) {
        int k = in[i] ? held_index(f, in[i]) : -1;

        if (k < 0 || repeated(in, i))   /* a usage repeated in one report counts once */
            continue;
        if (f->act[k] == ACT_PASS)
            kbd_out[3 + n++] = in[i];
        else if (!is_consumer_act(f->act[k]) && f->act[k] != ACT_SUPPRESS)
            kbd_out[3 + n++] = f->act[k];
    }
    *consumer = f->consumer;
    return f->consumer != before;
}
