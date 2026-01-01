// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "vkbd.h"

#define REPORT_ROLLOVER 0x01 /* HID Appendix C, ErrorRollOver */
#define RAW_KEYS 6           /* the keys of a physical report, bytes 3..8 */

void vkbd_init(struct vkbd *k, struct vinput_page *pg)
{
    memset(k, 0, sizeof(*k));
    k->pg = pg;
    k->protocol = 1; /* report protocol until the host says otherwise (HID 7.2.6) */
    pg->c.protocol = 1;
}

static bool in_keys(const u8 *keys, u8 usage)
{
    for (u32 i = 0; i < RAW_KEYS; i++)
        if (keys[i] == usage)
            return true;
    return false;
}

/* Releases first (modifiers, keys, Fn), then presses in the same order: the keyboard never shows a state it did not pass through. */
u32 vkbd_raw_events(struct vkbd *k, const u8 *raw, u32 len, struct vkbd_event *ev, u32 max)
{
    u8 now[10] = {0};
    const u8 *prev = k->raw_prev;
    u32 n = 0;
    u8 fn_prev = prev[9] & 0x02, fn_now;

    if (len < 9 || raw[0] != 1) {
        k->pg->c.kbd_raw_bad++;
        return 0;
    }
    memcpy(now, raw, len < sizeof now ? len : sizeof now);
    fn_now = now[9] & 0x02;
    for (u32 b = 0; b < 8; b++)
        if ((prev[1] & ~now[1]) >> b & 1 && n < max)
            ev[n++] = (struct vkbd_event){(u8)(0xE0 + b), 0};
    for (u32 i = 0; i < RAW_KEYS; i++)
        if (prev[3 + i] && !in_keys(now + 3, prev[3 + i]) && n < max)
            ev[n++] = (struct vkbd_event){prev[3 + i], 0};
    if (fn_prev && !fn_now && n < max)
        ev[n++] = (struct vkbd_event){VINPUT_USAGE_FN, 0};
    for (u32 b = 0; b < 8; b++)
        if ((now[1] & ~prev[1]) >> b & 1 && n < max)
            ev[n++] = (struct vkbd_event){(u8)(0xE0 + b), 1};
    for (u32 i = 0; i < RAW_KEYS; i++)
        if (now[3 + i] && !in_keys(prev + 3, now[3 + i]) && n < max)
            ev[n++] = (struct vkbd_event){now[3 + i], 1};
    if (!fn_prev && fn_now && n < max)
        ev[n++] = (struct vkbd_event){VINPUT_USAGE_FN, 1};
    memcpy(k->raw_prev, now, sizeof now);
    return n;
}

static void key_down(struct vkbd *k, u8 usage)
{
    for (u32 i = 0; i < k->n_down; i++)
        if (k->down[i] == usage)
            return;
    if (k->n_down == VKBD_MAX_DOWN) {
        k->pg->c.rollover++;
        return;
    }
    k->down[k->n_down++] = usage;
}

static void key_up(struct vkbd *k, u8 usage)
{
    for (u32 i = 0; i < k->n_down; i++)
        if (k->down[i] == usage) {
            for (u32 j = i + 1; j < k->n_down; j++) /* no memmove: the pure objects call only memcpy/memset/memcmp */
                k->down[j - 1] = k->down[j];
            k->n_down--;
            return;
        }
}

void vkbd_report(const struct vkbd *k, u8 out[VKBD_REPORT])
{
    memset(out, 0, VKBD_REPORT);
    out[0] = k->mods;
    if (k->n_down > 6)
        memset(out + 2, REPORT_ROLLOVER, 6);
    else
        memcpy(out + 2, k->down, k->n_down);
}

static void queue_report(struct vkbd *k, const u8 *rep)
{
    struct vinput_counters *c = &k->pg->c;

    if (k->q_n < VKBD_QUEUE) {
        memcpy(k->q[(k->q_head + k->q_n) % VKBD_QUEUE], rep, VKBD_REPORT);
        k->q_n++;
    } else {
        /* full: the newest report is replaced, so the queue still ends in the current state */
        memcpy(k->q[(k->q_head + k->q_n - 1) % VKBD_QUEUE], rep, VKBD_REPORT);
        c->coalesced++;
    }
    c->reports++;
    memcpy(k->last, rep, VKBD_REPORT);
}

void vkbd_apply(struct vkbd *k, const struct vkbd_event *ev, u32 n)
{
    u8 rep[VKBD_REPORT];

    if (!k->configured) {
        k->pg->c.dropped_unconfigured += n;
        return;
    }
    for (u32 i = 0; i < n; i++) {
        u8 u = ev[i].usage;

        if (u >= 0xE0 && u <= 0xE7)
            k->mods = ev[i].down ? (u8)(k->mods | 1u << (u - 0xE0)) : (u8)(k->mods & ~(1u << (u - 0xE0)));
        else if (u == VINPUT_USAGE_FN)
            k->fn = ev[i].down;
        else if (u >= 0x04 && u <= 0xDF && ev[i].down)
            key_down(k, u);
        else if (u >= 0x04 && u <= 0xDF)
            key_up(k, u);
    }
    if (k->n_down > 6)
        k->pg->c.rollover++;
    vkbd_report(k, rep);
    if (memcmp(rep, k->last, VKBD_REPORT))
        queue_report(k, rep);
}

static void rearm_idle(struct vkbd *k, u32 now_ms)
{
    k->idle_due_ms = now_ms + (u32)k->idle * 4;
}

static bool kbd_in_report(void *fn, u8 *buf, u32 cap, u32 *len, u32 now_ms)
{
    struct vkbd *k = fn;

    if (cap < VKBD_REPORT)
        return false;
    if (k->q_n) {
        memcpy(buf, k->q[k->q_head], VKBD_REPORT);
        k->q_head = (k->q_head + 1) % VKBD_QUEUE;
        k->q_n--;
    } else if (k->idle && (s32)(now_ms - k->idle_due_ms) >= 0) {
        vkbd_report(k, buf);
    } else {
        return false;
    }
    *len = VKBD_REPORT;
    rearm_idle(k, now_ms);
    return true;
}

static enum vusb_ctl kbd_get_report(void *fn, u8 type, u8 id, u8 *buf, u32 cap, u32 *len)
{
    struct vkbd *k = fn;
    u8 rep[VKBD_REPORT];

    if (id != 0 || (type != 1 && type != 2))
        return VUSB_CTL_STALL;
    if (type == 1) {
        vkbd_report(k, rep);
        *len = cap < VKBD_REPORT ? cap : VKBD_REPORT;
        memcpy(buf, rep, *len);
    } else {
        *len = cap < 1 ? cap : 1;
        if (*len)
            buf[0] = k->leds;
    }
    return VUSB_CTL_OK;
}

/* The LED byte is recorded and never forwarded to the built-in keyboard (U10-5). */
static enum vusb_ctl kbd_set_report(void *fn, u8 type, u8 id, const u8 *data, u32 len, u32 now_ms)
{
    struct vkbd *k = fn;

    if (type != 2 || id != 0 || len < 1)
        return VUSB_CTL_STALL;
    k->leds = data[0];
    k->pg->c.leds = data[0];
    k->pg->c.led_reports++;
    vinput_ms_mark(k->pg, VX_MS_LEDS, now_ms);
    return VUSB_CTL_OK;
}

static void kbd_configured(void *fn, bool on)
{
    struct vkbd *k = fn;

    k->configured = on;
    k->mods = k->fn = k->n_down = 0;
    memset(k->down, 0, sizeof k->down);
    memset(k->last, 0, sizeof k->last);
    k->q_head = k->q_n = 0;
}

static void kbd_set_idle(void *fn, u8 duration_4ms, u32 now_ms)
{
    struct vkbd *k = fn;

    k->idle = duration_4ms;
    k->pg->c.idle = duration_4ms;
    rearm_idle(k, now_ms);
}

static void kbd_set_protocol(void *fn, u8 protocol)
{
    struct vkbd *k = fn;

    k->protocol = protocol;
    k->pg->c.protocol = protocol;
}

const struct vusb_fn_ops vkbd_ops = {
    .get_report = kbd_get_report,
    .set_report = kbd_set_report,
    .in_report = kbd_in_report,
    .configured = kbd_configured,
    .set_idle = kbd_set_idle,
    .set_protocol = kbd_set_protocol,
};
