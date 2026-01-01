// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Precision Touchpad and mouse reports from the device's 0x75 frame, Input Mode and feature reports (D§5, PTP§4).
 * Frame: 38-byte header (+4 u32 sensor timestamp, +22 record count, +23 bit 0 button), then 30-byte records
 * (+0 contact id, +1 state, +2 firmware class, +3 cluster side (ignored), +4 s16 x, +6 s16 y, +12/+14 u16 axes =
 * firmware float / 10, +18/+20 = x256 touch-threshold inputs (not read); PROVEN from the MTP firmware serializer
 * 0x10191e4, design amendment unknowns round 1). +2 = 12 is the MTP tracker's default partner class
 * (mtp_rtkit 0x1007978-0x1007a10), not a palm test; the captured click contacts are class 12, so Confidence ignores
 * +2/+3 (design amendment unknowns round 2, U2-f/U2-g). The device signals most lifts by leaving the id out of the next
 * frame, so a contact the frame does not list is lifted once too. The core has no clock: the rule is next-frame.
 * Tip 1 only for record states 3, 4, 5 (the MTP firmware's touching set); a held contact listed in any other state is
 * lifted. */
#include <string.h>
#include "obhid.h"

#define FRAME_ID      0x75
#define FRAME_HDR     38
#define FRAME_REC     30
#define STATE_TOUCH_FIRST 3   /* PROVEN: the MTP firmware counts states 3..5 as touching (mtp_rtkit 0x10088ec-0x10088f8) */
#define STATE_TOUCH_LAST  5
#define PTP_REPORT_LEN   35   /* id, 5 x (flags, contact id, x, y), scan time, contact count, button */
#define MOUSE_REPORT_LEN 6
#define CAPS_PAD_CLICKPAD_5 ((0 << 4) | OBHID_PTP_CONTACTS)
#define MODE_MOUSE 0
#define MODE_PTP   3
#define SEL_BOTH   3
#define SEL_SURFACE 1
#define SEL_BUTTON  2
#define MOUSE_MAX  32767

struct contact { uint8_t id, tip, conf; int16_t x, y; };

static uint16_t le16u(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static int16_t le16s(const uint8_t *p) { return (int16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static int rec_touching(uint8_t st) { return st >= STATE_TOUCH_FIRST && st <= STATE_TOUCH_LAST; }

static int clamp(int v, int max) { return v < 0 ? 0 : v > max ? max : v; }
static int clamp_mouse(int v) { return v < -MOUSE_MAX ? -MOUSE_MAX : v > MOUSE_MAX ? MOUSE_MAX : v; }

static int down_index(const struct obhid_ptp *p, uint8_t id)
{
    for (uint32_t i = 0; i < p->ndown; i++)
        if (p->down_id[i] == id)
            return (int)i;
    return -1;
}

static void down_remove(struct obhid_ptp *p, int i)
{
    for (uint32_t j = (uint32_t)i + 1; j < p->ndown; j++) {
        p->down_id[j - 1] = p->down_id[j];
        p->down_nc[j - 1] = p->down_nc[j];
    }
    p->ndown--;
    p->down_id[p->ndown] = 0;
    p->down_nc[p->ndown] = 0;
}

static int frame_lists(const uint8_t *body, uint32_t n, uint8_t id)
{
    for (uint32_t i = 0; i < n; i++)
        if (body[FRAME_HDR + FRAME_REC * i] == id)
            return 1;
    return 0;
}

/* Contacts to report for this frame, at most OBHID_PTP_CONTACTS; updates the down set. */
static uint32_t frame_contacts(struct obhid_ptp *p, const uint8_t *body, uint32_t n, struct contact *c)
{
    uint32_t nc = 0;

    for (uint32_t i = 0; i < n && nc < OBHID_PTP_CONTACTS; i++) {
        const uint8_t *r = body + FRAME_HDR + FRAME_REC * i;
        int d = down_index(p, r[0]);

        if (rec_touching(r[1])) {
            uint16_t w = le16u(r + 12), h = le16u(r + 14);
            uint8_t big = (w > h ? w : h) > OBHID_PTP_PALM_AXIS;

            if (d < 0) {
                if (p->ndown == OBHID_PTP_CONTACTS)
                    continue;
                d = p->ndown++;
                p->down_id[d] = r[0];
                p->down_nc[d] = big;
            } else {
                p->down_nc[d] |= big;   /* sticky until the contact lifts */
            }
            c[nc++] = (struct contact){ r[0], 1, (uint8_t)!p->down_nc[d], le16s(r + 4), le16s(r + 6) };
        } else if (d >= 0) {   /* held, listed in a state that is not touching (0, 1, 2, 6, 7, ...): it lifts */
            c[nc++] = (struct contact){ r[0], 0, (uint8_t)!p->down_nc[d], le16s(r + 4), le16s(r + 6) };
            down_remove(p, d);
        }
    }
    for (uint32_t d = 0; d < p->ndown && nc < OBHID_PTP_CONTACTS;) {
        if (frame_lists(body, n, p->down_id[d])) {
            d++;
            continue;
        }
        c[nc++] = (struct contact){ p->down_id[d], 0, (uint8_t)!p->down_nc[d], 0, 0 };
        down_remove(p, (int)d);
    }
    return nc;
}

static void put16(uint8_t *o, int v) { o[0] = (uint8_t)v; o[1] = (uint8_t)(v >> 8); }

static int build_ptp(struct obhid_ptp *p, const uint8_t *body, const struct contact *c, uint32_t nc, uint8_t *out)
{
    memset(out, 0, PTP_REPORT_LEN);
    out[0] = OBHID_RID_PTP;
    if (p->sel & SEL_SURFACE) {
        for (uint32_t i = 0; i < nc; i++) {
            uint8_t *f = out + 1 + 6 * i;
            f[0] = c[i].conf | (uint8_t)(c[i].tip << 1);
            f[1] = c[i].id;
            put16(f + 2, clamp(c[i].x + OBHID_PTP_X_OFF, OBHID_PTP_X_MAX));
            put16(f + 4, clamp(OBHID_PTP_Y_TOP - c[i].y, OBHID_PTP_Y_MAX));
        }
        out[33] = (uint8_t)nc;
    }
    put16(out + 31, (int)((le32(body + 4) * 10) & 0xffff));
    out[34] = (p->sel & SEL_BUTTON) ? body[23] & 1 : 0;
    p->button = out[34];
    p->last_scan = (uint16_t)(out[31] | out[32] << 8);
    return PTP_REPORT_LEN;
}

static int build_mouse(struct obhid_ptp *p, const uint8_t *body, const struct contact *c, uint32_t nc, uint8_t *out)
{
    int dx = 0, dy = 0, moving = 0;

    for (uint32_t i = 0; i < nc; i++) {
        if (!c[i].tip || !c[i].conf)   /* D§14 A7: motion only from a confident touching contact */
            continue;
        if (p->have_last) {
            dx = c[i].x - p->last_x;
            dy = p->last_y - c[i].y;
        }
        p->last_x = c[i].x;
        p->last_y = c[i].y;
        p->have_last = 1;
        moving = 1;
        break;
    }
    if (!moving)
        p->have_last = 0;
    out[0] = OBHID_RID_MOUSE;
    out[1] = body[23] & 1;
    p->button = out[1];
    put16(out + 2, clamp_mouse(dx));
    put16(out + 4, clamp_mouse(dy));
    return MOUSE_REPORT_LEN;
}

void obhid_ptp_init(struct obhid_ptp *p)
{
    memset(p, 0, sizeof(*p));
    p->mode = MODE_MOUSE;
    p->sel = SEL_BOTH;
}

int obhid_ptp_build(struct obhid_ptp *p, const uint8_t *body, uint32_t len, uint8_t *out, uint32_t cap)
{
    struct contact c[OBHID_PTP_CONTACTS];
    uint32_t n, nc;
    int ptp = p->mode == MODE_PTP;

    if (len < FRAME_HDR || body[0] != FRAME_ID)
        return -1;
    n = body[22];
    if (len < FRAME_HDR + FRAME_REC * n || cap < (uint32_t)(ptp ? PTP_REPORT_LEN : MOUSE_REPORT_LEN))
        return -1;
    if (p->wait_up) {
        /* Microsoft PTP rule: after the all-up the device is silent until every contact is physically up. A frame
         * that lists no touching record ends the wait; the frame itself reports nothing. */
        for (uint32_t i = 0; i < n; i++) {
            uint8_t st = body[FRAME_HDR + FRAME_REC * i + 1];

            if (rec_touching(st))
                return 0;
        }
        p->wait_up = 0;
        return 0;
    }
    nc = frame_contacts(p, body, n, c);
    if (nc == 0) {
        if (n == 0)
            p->have_last = 0;
        return 0;
    }
    return ptp ? build_ptp(p, body, c, nc, out) : build_mouse(p, body, c, nc, out);
}

int obhid_ptp_all_up(struct obhid_ptp *p, uint8_t *out, uint32_t cap)
{
    int ptp = p->mode == MODE_PTP;
    uint32_t len = ptp ? PTP_REPORT_LEN : MOUSE_REPORT_LEN;

    if (p->ndown == 0 && p->button == 0)
        return 0;
    if (cap < len)
        return -1;
    memset(out, 0, len);
    if (ptp) {
        out[0] = OBHID_RID_PTP;
        if (p->sel & SEL_SURFACE) {
            for (uint32_t i = 0; i < p->ndown; i++) {
                uint8_t *f = out + 1 + 6 * i;

                f[0] = (uint8_t)!p->down_nc[i];   /* stored Confidence, Tip 0 */
                f[1] = p->down_id[i];
            }
            out[33] = p->ndown;
        }
        put16(out + 31, p->last_scan);
    } else {
        out[0] = OBHID_RID_MOUSE;
    }
    memset(p->down_id, 0, sizeof(p->down_id));
    memset(p->down_nc, 0, sizeof(p->down_nc));
    p->ndown = 0;
    p->have_last = 0;
    p->button = 0;
    p->wait_up = 1;
    return (int)len;
}

int obhid_feature_get(const struct obhid_ptp *p, uint8_t id, uint8_t *out, uint32_t cap)
{
    uint32_t len;

    switch (id) {
    case OBHID_RID_CAPS: len = 2; break;
    case OBHID_RID_PTPHQA: len = 1 + sizeof(obhid_ptphqa_blob); break;
    case OBHID_RID_INPUT_MODE: len = 2; break;
    case OBHID_RID_FUNC_SWITCH: len = 2; break;
    default: return -1;
    }
    if (cap < len)
        return -1;
    out[0] = id;
    if (id == OBHID_RID_CAPS)
        out[1] = CAPS_PAD_CLICKPAD_5;
    else if (id == OBHID_RID_PTPHQA)
        memcpy(out + 1, obhid_ptphqa_blob, sizeof(obhid_ptphqa_blob));
    else
        out[1] = id == OBHID_RID_INPUT_MODE ? p->mode : p->sel;
    return (int)len;
}

int obhid_feature_set(struct obhid_ptp *p, const uint8_t *in, uint32_t len)
{
    if (len < 2)
        return -1;
    if (in[0] == OBHID_RID_INPUT_MODE) {
        p->mode = in[1] == MODE_PTP ? MODE_PTP : MODE_MOUSE;
        return 0;
    }
    if (in[0] == OBHID_RID_FUNC_SWITCH) {
        p->sel = in[1] & SEL_BOTH;
        return 0;
    }
    return -1;
}
