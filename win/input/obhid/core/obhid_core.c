// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The poll: mailbox echoes, DockChannel frames, routing into reports (D§5). Never writes the DockChannel TX registers. */
#include <string.h>
#include "obhid.h"
#include "obhid_touch5a.h"

#define MB_FULL  (1u << 16)  /* A2I_CTRL */
#define MB_EMPTY (1u << 17)  /* I2A_CTRL */
#define MB_SEND_SPIN 64      /* as mbox_send in ui_mtp_probe.c: a queue that stays full drops the echo */

enum { IFACE_CTRL = 0, IFACE_TOUCH = 1, IFACE_KBD = 2 };
enum { TOUCH_FRAME_ID = 0x75, IF0_ANNOUNCE = 0xF0 };
enum { ERR_MBOX_SEND_STUCK = 1 };  /* diag.last_error */
#define PTP_REPORT_LEN 35              /* report 3: id, 5 x (flags, id, x, y), scan time, contact count, button (obhid_ptp.c) */

void obhid_core_init(struct obhid_core *c, const struct obhid_io *io, uint32_t collections, uint32_t rec_flags)
{
    memset(c, 0, sizeof(*c));
    c->io = *io;
    c->diag.start_status = OBHID_START_NONE;
    c->diag.collections = collections;
    c->diag.rec_flags = rec_flags;
    obhid_ptp_init(&c->ptp);
    c->kbd_last[0] = OBHID_RID_KBD;
    obhid_fn_init(&c->fn, OBHID_FN_MODE_FKEYS, (collections & OBHID_COL_CONSUMER) != 0);
}

static void mbox_poll(struct obhid_core *c)
{
    const struct obhid_io *io = &c->io;

    for (int n = 0; n < OBHID_POLL_MBOX && !(io->rd32(io->ctx, OBHID_WIN_MBOX, OBHID_MB_I2A_CTRL) & MB_EMPTY); n++) {
        uint64_t msg = io->rd64(io->ctx, OBHID_WIN_MBOX, OBHID_MB_I2A_RECV0), reply;
        uint32_t ep = (uint32_t)(io->rd64(io->ctx, OBHID_WIN_MBOX, OBHID_MB_I2A_RECV1) & 0xFF);

        c->diag.mbox_rx++;
        if (!obhid_mbox_reply(ep, msg, &reply)) {
            c->diag.mbox_ignored++;
            continue;
        }
        int spin = 0;
        while ((io->rd32(io->ctx, OBHID_WIN_MBOX, OBHID_MB_A2I_CTRL) & MB_FULL) && spin++ < MB_SEND_SPIN)
            ;
        if (spin >= MB_SEND_SPIN) {
            c->diag.last_error = ERR_MBOX_SEND_STUCK;
            continue;
        }
        io->wr64(io->ctx, OBHID_WIN_MBOX, OBHID_MB_A2I_SEND0, reply);
        io->wr64(io->ctx, OBHID_WIN_MBOX, OBHID_MB_A2I_SEND1, ep);
        c->diag.mbox_echo++;
    }
}

static void dc_poll(struct obhid_core *c)
{
    const struct obhid_io *io = &c->io;
    uint32_t rx = io->rd32(io->ctx, OBHID_WIN_DC, OBHID_DC_RX_COUNT), frames = 0, resync0 = c->diag.resync_words;

    if (rx > c->diag.rx_max)
        c->diag.rx_max = rx;
    while (frames < OBHID_POLL_FRAMES && c->diag.resync_words - resync0 < OBHID_RESYNC_WORDS &&
           io->rd32(io->ctx, OBHID_WIN_DC, OBHID_DC_RX_COUNT) >= 4) {
        uint32_t w = io->rd32(io->ctx, OBHID_WIN_DC, OBHID_DC_RX_32);

        if (obhid_rx_word(&c->rx, w, &c->diag) != OBHID_RX_FRAME)
            continue;
        frames++;
        c->diag.rx_frames++;
        obhid_core_route(c, c->rx.iface, c->rx.buf + 8, c->rx.size);
    }
}

void obhid_core_poll(struct obhid_core *c)
{
    c->diag.polls++;
    mbox_poll(c);
    dc_poll(c);
}

static void route_kbd(struct obhid_core *c, const uint8_t *body, uint32_t len)
{
    uint8_t dev[10], rep[OBHID_REPORT_MAX], consumer = 0;
    int n = obhid_kbd_build(body, len, dev);

    if (n < 0) {
        c->diag.rep_other++;
        return;
    }
    c->diag.rep_kbd++;
    /* the Fn layer keeps key state, so it runs for every device report whatever collections are enabled */
    int changed = obhid_kbd_fn(&c->fn, dev, rep, &consumer);

    if (c->diag.collections & OBHID_COL_KBD) {
        obhid_queue_push(&c->q, rep, 10, &c->diag);
        memcpy(c->kbd_last, rep, sizeof(c->kbd_last));   /* C4: what IOCTL_HID_GET_INPUT_REPORT 1 and resume see */
    }
    if (changed && (c->diag.collections & OBHID_COL_CONSUMER)) {
        rep[0] = OBHID_RID_CONSUMER;
        rep[1] = consumer;
        obhid_queue_push(&c->q, rep, 2, &c->diag);
        c->consumer = consumer;                          /* C4: what IOCTL_HID_GET_INPUT_REPORT 7 and resume see */
    }
}

static void route_touch(struct obhid_core *c, const uint8_t *body, uint32_t len)
{
    uint8_t rep[OBHID_REPORT_MAX];
    int n = 0;

    /* the builder keeps contact state, so a disabled collection never reaches it */
    if (c->diag.collections & OBHID_COL_PTP) {
        n = obhid_ptp_build(&c->ptp, body, len, rep, sizeof(rep));
        if (n < 0) {
            c->diag.rep_other++;
            return;
        }
    }
    c->diag.rep_touch++;
    if (n > 0)
        obhid_queue_push(&c->q, rep, (uint32_t)n, &c->diag);
}

int obhid_core_feature_set(struct obhid_core *c, const uint8_t *in, uint32_t len)
{
    uint8_t old = c->ptp.mode;
    int rc = obhid_feature_set(&c->ptp, in, len);

    if (rc == 0 && in[0] == OBHID_RID_INPUT_MODE && c->ptp.mode != old && (c->diag.collections & OBHID_COL_PTP)) {
        uint8_t rep[OBHID_REPORT_MAX], now = c->ptp.mode;
        int n;

        c->ptp.mode = old;   /* the all-up is in the format the host last saw */
        n = obhid_ptp_all_up(&c->ptp, rep, sizeof(rep));
        c->ptp.mode = now;
        if (n > 0)
            obhid_queue_push(&c->q, rep, (uint32_t)n, &c->diag);
    }
    return rc;
}

/* payload = inner header (flags u16, length u16, return code u32) + body, as mtp_dc_rx in ui_mtp_core.c.
 * inj = 1: an injected frame (debug builds), which the C9 hold rule does not stop. */
static void route(struct obhid_core *c, uint8_t iface, const uint8_t *payload, uint32_t size, int inj)
{
    if (iface == IFACE_CTRL) {
        c->diag.if0_msgs++;
        if (size > 8 && payload[8] == IF0_ANNOUNCE)
            c->diag.if0_f0++;
        return;
    }
    if (size < 8) {
        c->diag.rep_other++;
        return;
    }
    uint32_t flags = payload[0] | (uint32_t)payload[1] << 8, len = payload[2] | (uint32_t)payload[3] << 8;
    const uint8_t *body = payload + 8;
    uint8_t as75[T5A_OUT_MAX];

    if ((c->diag.rec_flags & OBHID_CLAIM_F_TOUCH_5A) && iface == IFACE_TOUCH && flags == 0 && 8 + len <= size) {
        uint32_t n = touch5a_to_75(body, len, as75);   /* the M5 Max only; 0 = not such a frame */

        if (n) {
            body = as75;
            len = n;
            size = 8 + n;
        }
    }
    int touch = iface == IFACE_TOUCH && len >= 1 && 8 + len <= size && body[0] == TOUCH_FRAME_ID;

    if (flags != 0 || 8 + len > size)
        c->diag.rep_other++;
    else if (iface == IFACE_KBD)
        route_kbd(c, body, len);
    else if (touch && !inj && c->inj_touch_hold)
        c->diag.rep_touch++;   /* C9 (D§6.4): a device frame would lift the injected contact (and the reverse); not built */
    else if (touch)
        route_touch(c, body, len);
    else
        c->diag.rep_other++;
}

void obhid_core_route(struct obhid_core *c, uint8_t iface, const uint8_t *payload, uint32_t size)
{
    route(c, iface, payload, size, 0);
}

#ifdef OBHID_TEST_INPUT
void obhid_core_route_inj(struct obhid_core *c, uint8_t iface, const uint8_t *payload, uint32_t size)
{
    route(c, iface, payload, size, 1);
}
#endif

int obhid_core_input_report(const struct obhid_core *c, uint8_t id, uint8_t *out, uint32_t cap)
{
    uint32_t col = c->diag.collections;

    switch (id) {
    case OBHID_RID_KBD:
        if (!(col & OBHID_COL_KBD) || cap < sizeof(c->kbd_last))
            return -1;
        memcpy(out, c->kbd_last, sizeof(c->kbd_last));
        return (int)sizeof(c->kbd_last);
    case OBHID_RID_CONSUMER:
        if (!(col & OBHID_COL_CONSUMER) || cap < 2)
            return -1;
        out[0] = OBHID_RID_CONSUMER;
        out[1] = c->consumer;
        return 2;
    case OBHID_RID_PTP:
        if (!(col & OBHID_COL_PTP) || cap < PTP_REPORT_LEN)
            return -1;
        memset(out, 0, PTP_REPORT_LEN);
        out[0] = OBHID_RID_PTP;
        out[31] = (uint8_t)c->ptp.last_scan;
        out[32] = (uint8_t)(c->ptp.last_scan >> 8);
        out[34] = c->ptp.button;
        return PTP_REPORT_LEN;
    case OBHID_RID_MOUSE:
        if (!(col & OBHID_COL_PTP) || cap < 6)
            return -1;
        memset(out, 0, 6);
        out[0] = OBHID_RID_MOUSE;
        out[1] = c->ptp.button;
        return 6;
    default:
        return -1;
    }
}

void obhid_core_resume(struct obhid_core *c)
{
    uint8_t rep[OBHID_REPORT_MAX];
    uint32_t col = c->diag.collections;

    obhid_fn_reset(&c->fn);             /* a key held across the transition is a new press when the device repeats it */
    memset(&c->rx, 0, sizeof(c->rx));   /* a frame cut by the power transition must not glue to the next one */
    if (col & OBHID_COL_KBD) {
        int held = 0;

        for (int i = 1; i <= 9; i++)   /* byte 9: Eject and the Fn bits (C4 review L1) */
            held |= c->kbd_last[i] != 0;
        if (held) {
            memset(c->kbd_last, 0, sizeof(c->kbd_last));
            c->kbd_last[0] = OBHID_RID_KBD;
            obhid_queue_push(&c->q, c->kbd_last, sizeof(c->kbd_last), &c->diag);
        }
    }
    if ((col & OBHID_COL_CONSUMER) && c->consumer != 0) {
        c->consumer = 0;
        rep[0] = OBHID_RID_CONSUMER;
        rep[1] = 0;
        obhid_queue_push(&c->q, rep, 2, &c->diag);
    }
    if (col & OBHID_COL_PTP) {
        int n = obhid_ptp_all_up(&c->ptp, rep, sizeof(rep));

        if (n > 0)
            obhid_queue_push(&c->q, rep, (uint32_t)n, &c->diag);
    }
}
