// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "obhid_inject.h"

#ifdef OBHID_TEST_INPUT

#define EV_FIRST_DRAIN_MS 8

void obhid_inject_init(struct obhid_inject *in, struct obhid_core *core)
{
    memset(in, 0, sizeof(*in));
    in->core = core;
}

void obhid_inject_body(const struct obhid_inject *in, uint8_t body[10])
{
    memset(body, 0, 10);
    body[0] = OBHID_RID_KBD;
    body[1] = in->mods;
    memcpy(body + 3, in->keys, OBHID_INJ_KEYS);
    body[9] = in->fn ? 0x02 : 0;
}

/* returns 0 when the event is refused and must not be routed */
static int apply(struct obhid_inject *in, uint8_t usage, int down)
{
    if (usage == 0xFF) {
        in->fn = down ? 1 : 0;
        return 1;
    }
    if (usage < 0x04 || usage > 0xE7) {
        in->inj_bad++;
        return 0;
    }
    if (usage >= 0xE0 && usage <= 0xE7) {
        uint8_t bit = (uint8_t)(1u << (usage - 0xE0));
        in->mods = down ? (in->mods | bit) : (in->mods & ~bit);
        return 1;
    }
    for (unsigned i = 0; i < in->nkeys; i++)
        if (in->keys[i] == usage) {
            if (down)
                return 1;
            memmove(in->keys + i, in->keys + i + 1, in->nkeys - i - 1);
            in->keys[--in->nkeys] = 0;
            return 1;
        }
    if (down && in->nkeys < OBHID_INJ_KEYS)
        in->keys[in->nkeys++] = usage;
    return 1;
}

/* ---- touch (C9, docs/obhid-debug.md section 4 "Touch", D§6.3-6.4) ---- */

#define TFRAME_MS  8     /* at most one injected frame per 8 ms of driver clock */
#define TFRAME_ID  0x75  /* the device's touch frame (obhid_core.c TOUCH_FRAME_ID) */
#define TFRAME_HDR 38    /* 0x75 frame: 38-byte header, 30-byte records (obhid_ptp.c header comment) */
#define TFRAME_REC 30
/* record states of an injected contact: 3 first frame, 4 after, 7 lift frame */
#define TSTATE_FIRST 3   /* first frame of an injected contact: the firmware's touch-began state (DU1-c) */
#define TSTATE_TOUCH 4
#define TSTATE_LIFT  7

static void put_le16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

static void touch_hold(struct obhid_inject *in)
{
    uint8_t hold = 0;

    for (unsigned s = 0; s < OBHID_PTP_CONTACTS; s++)
        if (in->ts[s].down || in->ts[s].lift)
            hold = 1;
    in->core->inj_touch_hold = hold;
}

/* Builds the 0x75 body from the injected state and routes it past the hold; then lifts are done and down slots shown. */
static void touch_frame(struct obhid_inject *in, uint32_t now_ms)
{
    uint8_t payload[8 + TFRAME_HDR + TFRAME_REC * OBHID_PTP_CONTACTS], *body = payload + 8;
    uint32_t n = 0, len;

    memset(payload, 0, sizeof(payload));
    body[0] = TFRAME_ID;
    body[1] = in->tframe;
    put_le16(body + 4, in->tstamp);
    put_le16(body + 6, in->tstamp >> 16);
    body[23] = in->tbutton;
    for (unsigned s = 0; s < OBHID_PTP_CONTACTS; s++) {
        const struct obhid_inj_slot *t = &in->ts[s];
        uint8_t *r = body + TFRAME_HDR + TFRAME_REC * n;

        if (!t->down && !t->lift)
            continue;
        r[0] = (uint8_t)(OBHID_INJ_TOUCH_ID0 + s);
        r[1] = (uint8_t)(t->lift ? TSTATE_LIFT : t->shown ? TSTATE_TOUCH : TSTATE_FIRST);
        put_le16(r + 4, (uint32_t)((int32_t)t->x - OBHID_PTP_X_OFF));   /* inverse of obhid_ptp.c build_ptp X */
        put_le16(r + 6, (uint32_t)(OBHID_PTP_Y_TOP - (int32_t)t->y));   /* and Y: report 3 carries x, y exactly */
        n++;
    }
    body[22] = (uint8_t)n;
    len = TFRAME_HDR + TFRAME_REC * n;
    put_le16(payload + 2, len);   /* inner header: flags 0, len, return code 0 */
    obhid_core_route_inj(in->core, 1, payload, 8 + len);
    in->core->diag.inj_touch++;
    in->tframe++;
    in->tstamp += 8;
    in->tlast_ms = now_ms;
    in->tframed = 1;
    for (unsigned s = 0; s < OBHID_PTP_CONTACTS; s++) {
        if (in->ts[s].lift)
            in->ts[s].lift = 0;
        else if (in->ts[s].down)
            in->ts[s].shown = 1;
    }
    touch_hold(in);
}

/* 0 = refused (inj_bad): op outside 1..4, slot > 4, x > 15380 or y > 9426, whatever the op */
static int touch_op_ok(const struct obhid_dbg_tev *op)
{
    return op->op >= OBHID_TEV_MOVE && op->op <= OBHID_TEV_FRAME && op->slot < OBHID_PTP_CONTACTS &&
           op->x <= OBHID_PTP_X_MAX && op->y <= OBHID_PTP_Y_MAX;
}

/* FR-M1 (final review M1): free slots of the report queue. The drain never pushes more than this, because a full queue drops the
 * OLDEST report, which for a typed key is its down. */
static uint32_t q_room(const struct obhid_core *c)
{
    uint32_t used = c->q.tail - c->q.head;

    return used >= OBHID_QUEUE ? 0 : OBHID_QUEUE - used;
}

/* worst case of reports one injected key event pushes (obhid_core.c route_kbd): report 1 when the keyboard collection is on, plus
 * report 7 when the consumer collection is on (a media key changes both) */
static uint32_t key_event_cost(const struct obhid_core *c)
{
    return ((c->diag.collections & OBHID_COL_KBD) ? 1u : 0u) + ((c->diag.collections & OBHID_COL_CONSUMER) ? 1u : 0u);
}

static uint32_t touch_drain(struct obhid_inject *in, struct obhid_dbg_page *pg, uint32_t now_ms)
{
    uint64_t head = OBHID_LOAD_ACQ64(&pg->tev_head), tail = pg->tev_tail;
    uint32_t n = 0;
    int built = 0;

    for (; tail != head && n < OBHID_DBG_TOUCH_OPS_MAX; tail++, n++) {
        struct obhid_dbg_tev op = pg->tev[tail % OBHID_DBG_TSLOTS];
        struct obhid_inj_slot *t = &in->ts[op.slot < OBHID_PTP_CONTACTS ? op.slot : 0];

        if (!touch_op_ok(&op)) {
            in->inj_bad++;
        } else if (op.op == OBHID_TEV_MOVE) {
            if (!t->down) {
                t->shown = 0;
                t->lift = 0;
            }
            t->down = 1;
            t->x = op.x;
            t->y = op.y;
        } else if (op.op == OBHID_TEV_UP) {
            if (t->down) {
                t->down = 0;
                t->lift = 1;
            }
        } else if (op.op == OBHID_TEV_BUTTON) {
            in->tbutton = (uint8_t)(op.flags & 1);
        } else {
            if (built || (in->tframed && now_ms - in->tlast_ms < TFRAME_MS))
                break;   /* the FRAME waits for a later poll, not consumed */
            if (q_room(in->core) < 1)
                break;   /* FR-M1: one frame is at most one report; no room, so the FRAME waits for Windows to read */
            touch_frame(in, now_ms);
            built = 1;
        }
        touch_hold(in);
    }
    if (n)
        OBHID_STORE_REL64(&pg->tev_tail, tail);
    return n;
}

static uint32_t key_drain(struct obhid_inject *in, struct obhid_dbg_page *pg, uint32_t now_ms)
{
    uint64_t head = OBHID_LOAD_ACQ64(&pg->ev_head), tail = pg->ev_tail;
    uint32_t elapsed = in->drained ? now_ms - in->last_ms : EV_FIRST_DRAIN_MS, budget = 4 * elapsed, n = 0;
    uint8_t payload[8 + 10] = {0}, *body = payload + 8;

    if (budget > OBHID_DBG_DRAIN_MAX)
        budget = OBHID_DBG_DRAIN_MAX;
    payload[2] = 10;
    for (; tail != head && n < budget; tail++, n++) {
        struct obhid_dbg_ev ev;

        if (q_room(in->core) < key_event_cost(in->core))
            break;   /* FR-M1: the event stays in the page ring until the queue has room for all its reports */
        ev = pg->ev[tail % OBHID_DBG_SLOTS];

        if (apply(in, ev.usage, ev.down)) {
            obhid_inject_body(in, body);
            obhid_core_route(in->core, 2, payload, sizeof(payload));
        }
        in->core->diag.inj_events++;
    }
    if (n) {
        in->last_ms = now_ms;
        in->drained = 1;
        OBHID_STORE_REL64(&pg->ev_tail, tail);
    }
    return n;
}

/* keys first (as before C9), then touch ops; returns keys + ops consumed */
uint32_t obhid_inject_drain(struct obhid_inject *in, struct obhid_dbg_page *pg, uint32_t now_ms)
{
    uint32_t keys = key_drain(in, pg, now_ms);

    return keys + touch_drain(in, pg, now_ms);
}

/* ---- C12: debug probe block (docs/obhid-debug.md section 3, D§14 A9) ---- */

struct probe_cap { uint32_t ioctl, cap; };
/* caps in this order add up to OBHID_DBG_PROBE_IO (14), so a full block means every probed code reached its cap */
static const struct probe_cap probe_caps[4] = {
    { OBHID_IOCTL_GET_STRING, 4 }, { OBHID_IOCTL_GET_INDEXED_STRING, 3 },
    { OBHID_IOCTL_GET_INPUT_REPORT, 4 }, { OBHID_IOCTL_SEND_IDLE, 3 },
};

void obhid_probe_init(struct obhid_dbg_probe *p)
{
    memset(p, 0, sizeof(*p));
    p->d0_first_prev = 0xFFFFFFFFu;
}

void obhid_probe_d0_entry(struct obhid_dbg_probe *p, uint32_t prev)
{
    if (p->d0_entries == 0)
        p->d0_first_prev = prev;
    p->d0_entries++;
    p->d0_last_prev = prev;
}

void obhid_probe_d0_exit(struct obhid_dbg_probe *p, uint32_t target)
{
    p->d0_exits++;
    p->d0_last_target = target;
}

int obhid_probe_io(struct obhid_dbg_probe *p, const struct obhid_dbg_io *rec)
{
    uint32_t cap = 0, have = 0;

    for (unsigned i = 0; i < 4; i++)
        if (probe_caps[i].ioctl == rec->ioctl)
            cap = probe_caps[i].cap;
    if (cap == 0 || p->io_n >= OBHID_DBG_PROBE_IO)
        return 0;
    for (uint32_t i = 0; i < p->io_n; i++)
        if (p->io[i].ioctl == rec->ioctl)
            have++;
    if (have >= cap)
        return 0;
    p->io[p->io_n] = *rec;
    p->io[p->io_n].zero = 0;
    p->io_n++;
    return 1;
}

#endif
