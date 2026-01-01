// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "dbg_test.h"
#include "obhid_rig.h"
#include "obhid_inject.h"
#include "fixtures.h"

static struct rig rig;
static struct obhid_core core;
static struct obhid_inject inj;
static struct obhid_dbg_page page;

static void start(void)
{
    struct obhid_io io;
    memset(&rig, 0, sizeof rig);
    memset(&page, 0, sizeof page);
    rig_io(&rig, &io);
    obhid_core_init(&core, &io, OBHID_COL_KBD, 0);
    obhid_inject_init(&inj, &core);
}

static void put(uint8_t usage, uint8_t down)
{
    page.ev[page.ev_head % OBHID_DBG_SLOTS] = (struct obhid_dbg_ev){usage, down, 0};
    page.ev_head++;
}

static int pop(uint8_t out[OBHID_REPORT_MAX]) { return obhid_queue_pop(&core.q, out, OBHID_REPORT_MAX); }

TEST(test_inject_tap_a)
{
    uint8_t out[OBHID_REPORT_MAX];

    start();
    put(0x04, 1); put(0x04, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 0), 2);
    CHECK_EQ(pop(out), 10); CHECK_MEM(out, fx_keylog[0].data, 10);
    CHECK_EQ(pop(out), 10); CHECK_MEM(out, fx_keylog[1].data, 10);
    CHECK_EQ(page.ev_tail, 2);
    CHECK_EQ(core.diag.inj_events, 2);
}

TEST(test_inject_chord_shift_f10)
{
    uint8_t out[OBHID_REPORT_MAX], want[10] = {1, 0x02, 0, 0x43};

    start();
    put(0xE1, 1); put(0x43, 1); put(0x43, 0); put(0xE1, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 0), 4);
    pop(out);                                   /* shift alone */
    CHECK_EQ(pop(out), 10); CHECK_MEM(out, want, 10);
    pop(out);                                   /* F10 up, shift still down */
    CHECK_EQ(pop(out), 10);
    for (int i = 1; i < 10; i++)
        CHECK_EQ(out[i], 0);
}

/* what Windows does after a poll: take every queued report; returns how many */
static int flush(void)
{
    uint8_t out[OBHID_REPORT_MAX];
    int n = 0;

    while (pop(out) > 0)
        n++;
    return n;
}

TEST(test_inject_rate_limit)
{
    start();
    for (int i = 0; i < 50; i++) { put(0x04, 1); put(0x04, 0); }
    CHECK_EQ(obhid_inject_drain(&inj, &page, 100), 32);     /* first drain counts 8 ms */
    flush();                                                /* FR-M1: Windows reads the reports; a full queue stalls the drain */
    CHECK_EQ(obhid_inject_drain(&inj, &page, 101), 4);      /* 1 ms later: 4 events */
    flush();
    CHECK_EQ(obhid_inject_drain(&inj, &page, 101), 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 109), 32);
    CHECK_EQ(page.ev_tail, 68);
    CHECK_EQ(core.diag.inj_events, 68);
}

TEST(test_inject_same_path)
{
    uint8_t out[OBHID_REPORT_MAX], again[OBHID_REPORT_MAX], dev[8 + 10] = {0};

    start();
    put(0x04, 1);
    obhid_inject_drain(&inj, &page, 0);
    pop(out);
    dev[2] = 10;
    memcpy(dev + 8, fx_keylog[0].data, 10);
    obhid_core_route(&core, 2, dev, sizeof dev);
    CHECK_EQ(core.diag.rep_kbd, 2);
    CHECK_EQ(pop(again), 10);
    CHECK_MEM(out, again, 10);
}

TEST(test_inject_no_content_kept)
{
    uint8_t body[10], zero[10] = {1};

    start();
    put(0x04, 1); put(0x05, 1); put(0xE0, 1); put(0x04, 0); put(0x05, 0); put(0xE0, 0);
    obhid_inject_drain(&inj, &page, 0);
    obhid_inject_body(&inj, body);
    CHECK_MEM(body, zero, 10);
    CHECK_EQ(inj.mods | inj.nkeys, 0);
}

TEST(test_inject_page_v2_layout)
{
    CHECK_EQ(OBHID_DBG_VERSION, 2);
    CHECK_EQ(OBHID_DBG_SLOTS, 256);
    CHECK_EQ(OBHID_DBG_TSLOTS, 128);
    CHECK_EQ(OBHID_DBG_TOUCH_OPS_MAX, 32);
    CHECK_EQ(OBHID_DBG_PROBE_IO, 14);
    CHECK_EQ(OBHID_TEV_MOVE, 1); CHECK_EQ(OBHID_TEV_UP, 2); CHECK_EQ(OBHID_TEV_BUTTON, 3); CHECK_EQ(OBHID_TEV_FRAME, 4);
    CHECK_EQ(sizeof(struct obhid_dbg_page), 4096);
    CHECK_EQ(sizeof(struct obhid_dbg_tev), 8);
    CHECK_EQ(sizeof(struct obhid_dbg_io), 32);
    CHECK_EQ(sizeof(struct obhid_dbg_probe), 480);
    CHECK_EQ(offsetof(struct obhid_dbg_page, magic), 0x000);
    CHECK_EQ(offsetof(struct obhid_dbg_page, version), 0x008);
    CHECK_EQ(offsetof(struct obhid_dbg_page, slots), 0x00C);
    CHECK_EQ(offsetof(struct obhid_dbg_page, rec_flags), 0x010);
    CHECK_EQ(offsetof(struct obhid_dbg_page, collections), 0x014);
    CHECK_EQ(offsetof(struct obhid_dbg_page, claim_rc), 0x018);
    CHECK_EQ(offsetof(struct obhid_dbg_page, start_status), 0x01C);
    CHECK_EQ(offsetof(struct obhid_dbg_page, start_valid), 0x020);
    CHECK_EQ(offsetof(struct obhid_dbg_page, tslots), 0x024);
    CHECK_EQ(offsetof(struct obhid_dbg_page, ev_head), 0x080);
    CHECK_EQ(offsetof(struct obhid_dbg_page, ev_tail), 0x100);
    CHECK_EQ(offsetof(struct obhid_dbg_page, diag_seq), 0x180);
    CHECK_EQ(offsetof(struct obhid_dbg_page, mbox_rx), 0x188);
    CHECK_EQ(offsetof(struct obhid_dbg_page, inj_events), 0x1A4);
    CHECK_EQ(offsetof(struct obhid_dbg_page, inj_touch), 0x1A8);
    CHECK_EQ(offsetof(struct obhid_dbg_page, inj_bad), 0x1AC);
    CHECK_EQ(offsetof(struct obhid_dbg_page, diag), 0x1B0);
    CHECK_EQ(sizeof(((struct obhid_dbg_page *)0)->diag), sizeof(struct obhid_diag));
    CHECK_EQ(offsetof(struct obhid_dbg_page, probe), 0x220);
    CHECK_EQ(offsetof(struct obhid_dbg_page, probe) + offsetof(struct obhid_dbg_probe, io), 0x240);
    CHECK_EQ(offsetof(struct obhid_dbg_page, ev), 0x400);
    CHECK_EQ(offsetof(struct obhid_dbg_page, tev_head), 0x800);
    CHECK_EQ(offsetof(struct obhid_dbg_page, tev_tail), 0x880);
    CHECK_EQ(offsetof(struct obhid_dbg_page, tev), 0xC00);
}

TEST(test_inject_fn_usage)
{
    static const uint8_t ev[4][2] = {{0xFF, 1}, {0x50, 1}, {0x50, 0}, {0xFF, 0}};
    static const uint8_t b9[4] = {0x02, 0x02, 0x02, 0};
    uint8_t out[OBHID_REPORT_MAX], body[10];
    int saw_4a = 0;

    start();
    for (int i = 0; i < 4; i++) {
        put(ev[i][0], ev[i][1]);
        CHECK_EQ(obhid_inject_drain(&inj, &page, 10 * (uint32_t)(i + 1)), 1);
        obhid_inject_body(&inj, body);
        CHECK_EQ(body[9], b9[i]);
        while (pop(out) == 10)
            if (out[3] == 0x4A || out[4] == 0x4A)
                saw_4a = 1;
    }
    CHECK(saw_4a);                              /* Fn+Left went through the Fn layer (FKEYS mode: Home) */
    CHECK_EQ(core.diag.inj_events, 4);
}

TEST(test_inject_bad_usage)
{
    uint8_t out[OBHID_REPORT_MAX];

    start();
    put(0x00, 1); put(0x03, 1); put(0xE8, 1);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 0), 3);
    CHECK_EQ(inj.inj_bad, 3);
    CHECK_EQ(pop(out), 0);
    CHECK_EQ(core.diag.inj_events, 3);
    CHECK_EQ(page.ev_tail, 3);
}

/* ---- C9: touch ring, 0x75 synthesis, hold rule ---- */

/* the link wraps obhid_core_route_inj (Makefile CFLAGS_inject): the last injected payload is kept, then routed */
void __real_obhid_core_route_inj(struct obhid_core *c, uint8_t iface, const uint8_t *payload, uint32_t size);
static uint8_t inj_last[8 + 38 + 30 * OBHID_PTP_CONTACTS + 8];
static uint32_t inj_last_size, inj_calls;
static uint8_t inj_last_iface;

void __wrap_obhid_core_route_inj(struct obhid_core *c, uint8_t iface, const uint8_t *payload, uint32_t size)
{
    inj_calls++;
    inj_last_iface = iface;
    inj_last_size = size;
    memcpy(inj_last, payload, size < sizeof inj_last ? size : sizeof inj_last);
    __real_obhid_core_route_inj(c, iface, payload, size);
}

static void start_ptp(void)
{
    struct obhid_io io;
    uint8_t set[2] = {OBHID_RID_INPUT_MODE, 3};

    memset(&rig, 0, sizeof rig);
    memset(&page, 0, sizeof page);
    rig_io(&rig, &io);
    obhid_core_init(&core, &io, OBHID_COL_KBD | OBHID_COL_PTP, 0);
    obhid_inject_init(&inj, &core);
    CHECK_EQ(obhid_core_feature_set(&core, set, 2), 0);
}

/* test-side writer: slot, then head (the debug core's order) */
static void tput(uint8_t op, uint8_t slot, uint16_t x, uint16_t y, uint8_t flags)
{
    page.tev[page.tev_head % OBHID_DBG_TSLOTS] = (struct obhid_dbg_tev){op, slot, x, y, flags, 0};
    page.tev_head++;
}

static uint16_t u16at(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

/* report 3 contact i: flags, id, X, Y */
static void check_contact(const uint8_t *r, int i, uint8_t flags, uint8_t id, uint16_t x, uint16_t y)
{
    const uint8_t *f = r + 1 + 6 * i;

    CHECK_EQ(f[0], flags);
    CHECK_EQ(f[1], id);
    CHECK_EQ(u16at(f + 2), x);
    CHECK_EQ(u16at(f + 4), y);
}

static void push_touch(const uint8_t *body, uint32_t len)
{
    uint8_t p[8 + OBHID_MAX_PAYLOAD] = {0};

    p[2] = (uint8_t)len; p[3] = (uint8_t)(len >> 8);
    memcpy(p + 8, body, len);
    rig_dc_push_frame(&rig, 1, p, 8 + len);
    obhid_core_poll(&core);
}

TEST(test_inject_touch_tap)
{
    uint8_t out[OBHID_REPORT_MAX];

    start_ptp();
    CHECK_EQ(OBHID_INJ_TOUCH_ID0, 0x20);
    tput(OBHID_TEV_MOVE, 0, 4000, 4000, 0); tput(OBHID_TEV_FRAME, 0, 0, 0, 0);
    tput(OBHID_TEV_UP, 0, 0, 0, 0);         tput(OBHID_TEV_FRAME, 0, 0, 0, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 100), 3);   /* the second FRAME waits: one frame per call */
    CHECK_EQ(page.tev_tail, 3);
    CHECK_EQ(core.inj_touch_hold, 1);                     /* the lift frame is pending */
    CHECK_EQ(pop(out), 35);
    CHECK_EQ(out[0], OBHID_RID_PTP);
    check_contact(out, 0, 0x03, 0x20, 4000, 4000);
    CHECK_EQ(out[33], 1);
    CHECK_EQ(pop(out), 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 108), 1);
    CHECK_EQ(page.tev_tail, 4);
    CHECK_EQ(pop(out), 35);
    check_contact(out, 0, 0x01, 0x20, 4000, 4000);
    CHECK_EQ(out[33], 1);
    CHECK_EQ(pop(out), 0);
    CHECK_EQ(core.diag.inj_touch, 2);
    CHECK_EQ(core.inj_touch_hold, 0);
    CHECK_EQ(core.ptp.ndown, 0);
    CHECK_EQ(inj.inj_bad, 0);
}

TEST(test_inject_touch_rate)
{
    uint8_t out[OBHID_REPORT_MAX];

    start_ptp();
    tput(OBHID_TEV_MOVE, 0, 1000, 1000, 0);
    for (int i = 0; i < 10; i++)
        tput(OBHID_TEV_FRAME, 0, 0, 0, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 0), 2);      /* MOVE, FRAME; the next FRAME waits */
    CHECK_EQ(core.diag.inj_touch, 1);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 4), 0);      /* 4 ms: nothing built, nothing consumed */
    CHECK_EQ(obhid_inject_drain(&inj, &page, 7), 0);
    CHECK_EQ(page.tev_tail, 2);
    CHECK_EQ(core.diag.inj_touch, 1);
    for (uint32_t t = 8; t <= 72; t += 8)
        CHECK_EQ(obhid_inject_drain(&inj, &page, t), 1);  /* exactly one frame per poll */
    CHECK_EQ(core.diag.inj_touch, 10);
    CHECK_EQ(page.tev_tail, 11);
    while (pop(out) > 0)
        ;

    /* a MOVE before a waiting FRAME is consumed, the FRAME is not; the frame that follows carries the move */
    tput(OBHID_TEV_MOVE, 0, 2000, 3000, 0); tput(OBHID_TEV_FRAME, 0, 0, 0, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 76), 1);
    CHECK_EQ(page.tev_tail, 12);
    CHECK_EQ(pop(out), 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 80), 1);
    CHECK_EQ(pop(out), 35);
    check_contact(out, 0, 0x03, 0x20, 2000, 3000);

    /* at most OBHID_DBG_TOUCH_OPS_MAX ops per poll */
    for (int i = 0; i < 40; i++)
        tput(OBHID_TEV_MOVE, 0, 100, 100, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 200), OBHID_DBG_TOUCH_OPS_MAX);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 201), 8);
    CHECK_EQ(page.tev_tail, page.tev_head);
}

TEST(test_inject_touch_bad_ops)
{
    uint8_t out[OBHID_REPORT_MAX];

    start_ptp();
    tput(9, 0, 0, 0, 0);
    tput(OBHID_TEV_MOVE, 5, 0, 0, 0);
    tput(OBHID_TEV_MOVE, 0, 15381, 0, 0);
    tput(OBHID_TEV_MOVE, 0, 0, 9427, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 0), 4);
    CHECK_EQ(inj.inj_bad, 4);
    CHECK_EQ(page.tev_tail, 4);
    CHECK_EQ(core.diag.inj_touch, 0);
    CHECK_EQ(core.inj_touch_hold, 0);
    CHECK_EQ(pop(out), 0);
    tput(0, 0, 0, 0, 0);                                    /* op 0 is not an op either */
    tput(OBHID_TEV_MOVE, 4, OBHID_PTP_X_MAX, OBHID_PTP_Y_MAX, 0);   /* the limits themselves are valid */
    tput(OBHID_TEV_FRAME, 0, 0, 0, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 8), 3);
    CHECK_EQ(inj.inj_bad, 5);
    CHECK_EQ(pop(out), 35);
    check_contact(out, 0, 0x03, 0x24, OBHID_PTP_X_MAX, OBHID_PTP_Y_MAX);
}

TEST(test_inject_touch_two_contacts)
{
    uint8_t out[OBHID_REPORT_MAX];

    start_ptp();
    tput(OBHID_TEV_MOVE, 1, 3000, 4000, 0);
    tput(OBHID_TEV_MOVE, 0, 1000, 2000, 0);
    tput(OBHID_TEV_FRAME, 0, 0, 0, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 0), 3);
    CHECK_EQ(pop(out), 35);
    CHECK_EQ(out[33], 2);
    check_contact(out, 0, 0x03, 0x20, 1000, 2000);         /* records in ascending slot order */
    check_contact(out, 1, 0x03, 0x21, 3000, 4000);
    tput(OBHID_TEV_UP, 0, 0, 0, 0);
    tput(OBHID_TEV_MOVE, 1, 3100, 4100, 0);
    tput(OBHID_TEV_FRAME, 0, 0, 0, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 8), 3);
    CHECK_EQ(pop(out), 35);
    CHECK_EQ(out[33], 2);
    check_contact(out, 0, 0x01, 0x20, 1000, 2000);         /* slot 0 lift frame, at its last position */
    check_contact(out, 1, 0x03, 0x21, 3100, 4100);
    CHECK_EQ(core.inj_touch_hold, 1);                       /* slot 1 still down */
    tput(OBHID_TEV_UP, 1, 0, 0, 0);
    tput(OBHID_TEV_FRAME, 0, 0, 0, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 16), 2);
    CHECK_EQ(pop(out), 35);
    CHECK_EQ(out[33], 1);
    check_contact(out, 0, 0x01, 0x21, 3100, 4100);
    CHECK_EQ(core.inj_touch_hold, 0);
    CHECK_EQ(core.ptp.ndown, 0);
}

TEST(test_inject_touch_button)
{
    uint8_t out[OBHID_REPORT_MAX];

    /* as the click grammar (docs/obhid-debug.md section 5): the button rides on a contact that is down */
    start_ptp();
    tput(OBHID_TEV_MOVE, 0, 6000, 5000, 0);
    tput(OBHID_TEV_BUTTON, 0, 0, 0, 1);
    tput(OBHID_TEV_FRAME, 0, 0, 0, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 0), 3);
    CHECK_EQ(pop(out), 35);
    CHECK_EQ(out[34], 1);
    check_contact(out, 0, 0x03, 0x20, 6000, 5000);
    tput(OBHID_TEV_BUTTON, 0, 0, 0, 0xFE);                  /* only bit 0 counts */
    tput(OBHID_TEV_FRAME, 0, 0, 0, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 8), 2);
    CHECK_EQ(pop(out), 35);
    CHECK_EQ(out[34], 0);
    tput(OBHID_TEV_UP, 0, 0, 0, 0);
    tput(OBHID_TEV_FRAME, 0, 0, 0, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 16), 2);
    CHECK_EQ(pop(out), 35);
    CHECK_EQ(out[34], 0);
    /* no contact at all: the frame is built and routed, and the PTP builder reports nothing for it (obhid_ptp.c,
     * nc == 0), the same as for a device frame without a contact */
    tput(OBHID_TEV_BUTTON, 0, 0, 0, 1);
    tput(OBHID_TEV_FRAME, 0, 0, 0, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 24), 2);
    CHECK_EQ(core.diag.inj_touch, 4);
    CHECK_EQ(pop(out), 0);
    CHECK_EQ(core.inj_touch_hold, 0);
}

TEST(test_inject_hold_blocks_device)
{
    uint8_t out[OBHID_REPORT_MAX];
    uint32_t rt;

    start_ptp();
    tput(OBHID_TEV_MOVE, 2, 5000, 5000, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 0), 1);
    CHECK_EQ(core.inj_touch_hold, 1);                       /* down, no frame built yet: the hold is already on */
    push_touch(fx_touch[0].data, fx_touch[0].len);
    CHECK_EQ(pop(out), 0);
    CHECK_EQ(core.ptp.ndown, 0);
    tput(OBHID_TEV_FRAME, 0, 0, 0, 0);
    tput(OBHID_TEV_UP, 2, 0, 0, 0);         tput(OBHID_TEV_FRAME, 0, 0, 0, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 0), 2);
    CHECK_EQ(pop(out), 35);
    CHECK_EQ(core.inj_touch_hold, 1);                       /* contact up, its lift frame pending */
    rt = core.diag.rep_touch;
    push_touch(fx_touch[0].data, fx_touch[0].len);
    CHECK_EQ(core.diag.rx_frames, 2);
    CHECK_EQ(core.diag.rep_touch, rt + 1);
    CHECK_EQ(pop(out), 0);                                  /* not built: no report */
    CHECK_EQ(core.ptp.ndown, 1);                            /* only the injected contact is held */
    CHECK_EQ(core.ptp.down_id[0], 0x22);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 8), 1);
    CHECK_EQ(pop(out), 35);
    check_contact(out, 0, 0x01, 0x22, 5000, 5000);
    CHECK_EQ(core.inj_touch_hold, 0);
    push_touch(fx_touch[1].data, fx_touch[1].len);   /* id 1 state 4: fx_touch[0] is state 1, not touching since CU1-1 */
    CHECK_EQ(pop(out), 35);                                 /* the device path builds again */
    CHECK_EQ(out[2], fx_touch[1].data[38]);
    CHECK_EQ(out[33], 1);
}

TEST(test_inject_touch_ring_wrap)
{
    uint8_t out[OBHID_REPORT_MAX];

    start_ptp();
    page.tev_head = page.tev_tail = 126;
    tput(OBHID_TEV_MOVE, 0, 700, 800, 0); tput(OBHID_TEV_FRAME, 0, 0, 0, 0);   /* slots 126, 127 */
    tput(OBHID_TEV_UP, 0, 0, 0, 0);       tput(OBHID_TEV_FRAME, 0, 0, 0, 0);   /* slots 0, 1 */
    CHECK_EQ(page.tev[0].op, OBHID_TEV_UP);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 0), 3);
    CHECK_EQ(page.tev_tail, 129);
    CHECK_EQ(pop(out), 35);
    check_contact(out, 0, 0x03, 0x20, 700, 800);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 8), 1);
    CHECK_EQ(page.tev_tail, 130);
    CHECK_EQ(pop(out), 35);
    check_contact(out, 0, 0x01, 0x20, 700, 800);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 16), 0);
}

TEST(test_inject_touch_no_device_tx)
{
    uint8_t out[OBHID_REPORT_MAX];

    start_ptp();
    put(0x04, 1);
    tput(OBHID_TEV_MOVE, 0, 4000, 4000, 0); tput(OBHID_TEV_FRAME, 0, 0, 0, 0);
    tput(OBHID_TEV_UP, 0, 0, 0, 0);         tput(OBHID_TEV_FRAME, 0, 0, 0, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 0), 1 + 3);   /* keys + ops consumed */
    CHECK_EQ(obhid_inject_drain(&inj, &page, 8), 1);
    while (pop(out) > 0)
        ;
    CHECK_EQ(core.diag.inj_events, 1);
    CHECK_EQ(core.diag.inj_touch, 2);
    CHECK_EQ(rig.dc_tx_writes, 0);
    CHECK_EQ(rig.nsent, 0);
    CHECK_EQ(core.diag.mbox_echo, 0);
}

/* record i of the expected records area (30 bytes each) */
static void rec(uint8_t *recs, int i, uint8_t id, uint8_t state, int16_t x, int16_t y)
{
    uint8_t *r = recs + 30 * i;

    r[0] = id; r[1] = state;
    r[4] = (uint8_t)x; r[5] = (uint8_t)((uint16_t)x >> 8);
    r[6] = (uint8_t)y; r[7] = (uint8_t)((uint16_t)y >> 8);
}

/* every byte of the synthesized payload: inner header, 0x75 header, records (D§6.3) */
static void check_frame(uint8_t tframe, uint32_t tstamp, uint8_t button, const uint8_t *body_recs, uint32_t n)
{
    uint8_t want[sizeof inj_last] = {0}, *body = want + 8;
    uint32_t len = 38 + 30 * n;

    want[2] = (uint8_t)len;
    body[0] = 0x75; body[1] = tframe;
    body[4] = (uint8_t)tstamp; body[5] = (uint8_t)(tstamp >> 8); body[6] = (uint8_t)(tstamp >> 16); body[7] = (uint8_t)(tstamp >> 24);
    body[22] = (uint8_t)n; body[23] = button;
    memcpy(body + 38, body_recs, 30 * n);
    CHECK_EQ(inj_last_iface, 1);
    CHECK_EQ(inj_last_size, 8 + len);
    CHECK_MEM(inj_last, want, 8 + len);
}

TEST(test_inject_touch_body)
{
    uint8_t recs[30 * OBHID_PTP_CONTACTS], out[OBHID_REPORT_MAX];

    start_ptp();
    inj_calls = 0;
    tput(OBHID_TEV_MOVE, 3, 100, OBHID_PTP_Y_MAX, 0);
    tput(OBHID_TEV_MOVE, 0, 4000, 4000, 0);
    tput(OBHID_TEV_BUTTON, 0, 0, 0, 1);
    tput(OBHID_TEV_FRAME, 0, 0, 0, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 50), 4);
    CHECK_EQ(inj_calls, 1);
    memset(recs, 0, sizeof recs);
    rec(recs, 0, 0x20, 3, 4000 - 7456, 9283 - 4000);           /* first frame of a contact: state 3 (DU1-c), ascending slot */
    rec(recs, 1, 0x23, 3, 100 - 7456, 9283 - OBHID_PTP_Y_MAX);
    check_frame(0, 0, 1, recs, 2);
    CHECK_EQ(pop(out), 35);
    CHECK_EQ(u16at(out + 31), 0);                             /* Scan Time = timestamp x 10 */

    tput(OBHID_TEV_UP, 0, 0, 0, 0);
    tput(OBHID_TEV_BUTTON, 0, 0, 0, 0xFE);                    /* bit 0 only: +23 = 0 */
    tput(OBHID_TEV_FRAME, 0, 0, 0, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 58), 3);
    memset(recs, 0, sizeof recs);
    rec(recs, 0, 0x20, 7, 4000 - 7456, 9283 - 4000);           /* lift frame: state 7 at the last position */
    rec(recs, 1, 0x23, 4, 100 - 7456, 9283 - OBHID_PTP_Y_MAX); /* shown before: state 4 */
    check_frame(1, 8, 0, recs, 2);
    CHECK_EQ(pop(out), 35);
    CHECK_EQ(u16at(out + 31), 80);

    tput(OBHID_TEV_UP, 3, 0, 0, 0);
    tput(OBHID_TEV_MOVE, 3, 200, 300, 0);                     /* down again before its lift frame: a new first frame */
    tput(OBHID_TEV_MOVE, 0, 0, 0, 0);
    tput(OBHID_TEV_FRAME, 0, 0, 0, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 66), 4);
    memset(recs, 0, sizeof recs);
    rec(recs, 0, 0x20, 3, 0 - 7456, 9283);
    rec(recs, 1, 0x23, 3, 200 - 7456, 9283 - 300);
    check_frame(2, 16, 0, recs, 2);

    tput(OBHID_TEV_UP, 0, 0, 0, 0);
    tput(OBHID_TEV_UP, 3, 0, 0, 0);
    tput(OBHID_TEV_FRAME, 0, 0, 0, 0);
    tput(OBHID_TEV_FRAME, 0, 0, 0, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 74), 3);
    memset(recs, 0, sizeof recs);
    rec(recs, 0, 0x20, 7, 0 - 7456, 9283);
    rec(recs, 1, 0x23, 7, 200 - 7456, 9283 - 300);
    check_frame(3, 24, 0, recs, 2);
    CHECK_EQ(core.inj_touch_hold, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 82), 1);         /* nothing down, nothing lifting: an empty frame */
    check_frame(4, 32, 0, recs, 0);
    tput(OBHID_TEV_UP, 2, 0, 0, 0);                           /* UP of a slot that is up: no lift record, no hold */
    CHECK_EQ(obhid_inject_drain(&inj, &page, 90), 1);
    CHECK_EQ(core.inj_touch_hold, 0);
    inj.tstamp = 0x12345678;                                  /* all four timestamp bytes */
    tput(OBHID_TEV_FRAME, 0, 0, 0, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 90), 1);
    check_frame(5, 0x12345678, 0, recs, 0);
    CHECK_EQ(inj.tstamp, 0x12345680);
    CHECK_EQ(inj_calls, 6);
    CHECK_EQ(core.diag.inj_touch, 6);
    CHECK_EQ(inj.inj_bad, 0);
}

/* ---- C12: the debug probe block (docs/obhid-debug.md section 3, D§14 A9) ---- */

#define IOC_GET_STRING   0x000b0013u
#define IOC_GET_INDEXED  0x000b01e2u
#define IOC_GET_INPUT    0x000b01a2u
#define IOC_SEND_IDLE    0x000b002bu

static struct obhid_dbg_io iorec(uint32_t ioctl, uint32_t tag)
{
    struct obhid_dbg_io r = { ioctl, tag, tag + 1, tag + 2, tag + 3, tag + 4, -(int32_t)tag, 0 };
    return r;
}

TEST(test_probe_init)
{
    struct obhid_dbg_probe p;

    memset(&p, 0xA5, sizeof p);
    obhid_probe_init(&p);
    CHECK_EQ(p.d0_first_prev, 0xFFFFFFFFu);
    CHECK_EQ(p.d0_entries, 0);
    CHECK_EQ(p.d0_last_prev, 0);
    CHECK_EQ(p.d0_exits, 0);
    CHECK_EQ(p.d0_last_target, 0);
    CHECK_EQ(p.io_n, 0);
    CHECK_EQ(p.zero[0], 0);
    CHECK_EQ(p.zero[1], 0);
    const uint8_t *b = (const uint8_t *)p.io;
    for (unsigned i = 0; i < sizeof p.io; i++)
        CHECK_EQ(b[i], 0);
}

TEST(test_probe_d0)
{
    struct obhid_dbg_probe p;

    obhid_probe_init(&p);
    obhid_probe_d0_entry(&p, 5);
    CHECK_EQ(p.d0_entries, 1);
    CHECK_EQ(p.d0_first_prev, 5);
    CHECK_EQ(p.d0_last_prev, 5);
    obhid_probe_d0_entry(&p, 4);
    CHECK_EQ(p.d0_entries, 2);
    CHECK_EQ(p.d0_first_prev, 5);               /* set once */
    CHECK_EQ(p.d0_last_prev, 4);
    CHECK_EQ(p.d0_exits, 0);
    obhid_probe_d0_exit(&p, 2);
    obhid_probe_d0_exit(&p, 3);
    CHECK_EQ(p.d0_exits, 2);
    CHECK_EQ(p.d0_last_target, 3);
    CHECK_EQ(p.d0_entries, 2);                  /* exits do not touch the entry words */
    CHECK_EQ(p.d0_last_prev, 4);
    CHECK_EQ(p.io_n, 0);
}

TEST(test_probe_d0_first_prev_zero)
{
    struct obhid_dbg_probe p;

    obhid_probe_init(&p);
    obhid_probe_d0_entry(&p, 0);                /* PreviousState 0 is a value, not "unset" */
    obhid_probe_d0_entry(&p, 7);
    CHECK_EQ(p.d0_first_prev, 0);
    CHECK_EQ(p.d0_last_prev, 7);
}

TEST(test_probe_io_caps)
{
    struct obhid_dbg_probe p;
    struct obhid_dbg_io r;
    int rc[8];

    obhid_probe_init(&p);
    for (int i = 0; i < 5; i++) {
        r = iorec(IOC_GET_STRING, 100 + i);
        rc[i] = obhid_probe_io(&p, &r);
    }
    CHECK_EQ(rc[0] + rc[1] + rc[2] + rc[3], 4);
    CHECK_EQ(rc[4], 0);
    CHECK_EQ(p.io_n, 4);
    for (int i = 0; i < 4; i++) {
        CHECK_EQ(p.io[i].ioctl, IOC_GET_STRING);
        CHECK_EQ(p.io[i].inlen, 100 + i);       /* in call order, the fifth is not stored */
    }
    CHECK_EQ(p.io[4].ioctl, 0);

    int n = 0;
    for (int i = 0; i < 4; i++) {
        r = iorec(IOC_SEND_IDLE, 200 + i);
        rc[i] = obhid_probe_io(&p, &r);
        n += rc[i];
    }
    CHECK_EQ(n, 3);
    CHECK_EQ(rc[3], 0);
    CHECK_EQ(p.io_n, 7);

    r = iorec(IOC_GET_INDEXED, 300); CHECK_EQ(obhid_probe_io(&p, &r), 1);
    r = iorec(IOC_GET_INDEXED, 301); CHECK_EQ(obhid_probe_io(&p, &r), 1);
    r = iorec(IOC_GET_INDEXED, 302); CHECK_EQ(obhid_probe_io(&p, &r), 1);
    r = iorec(IOC_GET_INDEXED, 303); CHECK_EQ(obhid_probe_io(&p, &r), 0);
    for (int i = 0; i < 4; i++) {
        r = iorec(IOC_GET_INPUT, 400 + i);
        CHECK_EQ(obhid_probe_io(&p, &r), 1);
    }
    r = iorec(IOC_GET_INPUT, 404); CHECK_EQ(obhid_probe_io(&p, &r), 0);
    CHECK_EQ(p.io_n, 14);                       /* 4 + 3 + 3 + 4: every code at its cap fills io[] exactly */

    r = iorec(IOC_GET_STRING, 1); CHECK_EQ(obhid_probe_io(&p, &r), 0);
    CHECK_EQ(p.io_n, 14);
}

TEST(test_probe_io_record_copied)
{
    struct obhid_dbg_probe p;
    struct obhid_dbg_io r = { IOC_GET_INPUT, 0x41, 0x42, 0x43, 0x44, 0x45, -3, 0xDEAD };

    obhid_probe_init(&p);
    CHECK_EQ(obhid_probe_io(&p, &r), 1);
    CHECK_EQ(p.io[0].ioctl, IOC_GET_INPUT);
    CHECK_EQ(p.io[0].inlen, 0x41);
    CHECK_EQ(p.io[0].outlen, 0x42);
    CHECK_EQ(p.io[0].t3, 0x43);
    CHECK_EQ(p.io[0].rlen, 0x44);
    CHECK_EQ(p.io[0].rid, 0x45);
    CHECK_EQ(p.io[0].rbuf_delta, -3);
    CHECK_EQ(p.io[0].zero, 0);                  /* the reserved word is never copied from the caller */
    CHECK_EQ(p.io_n, 1);
}

TEST(test_probe_io_other_codes_and_mixed)
{
    struct obhid_dbg_probe p;
    struct obhid_dbg_io r;
    static const uint32_t codes[4] = { IOC_GET_STRING, IOC_GET_INDEXED, IOC_GET_INPUT, IOC_SEND_IDLE };

    obhid_probe_init(&p);
    r = iorec(0x000b0003, 1);                   /* IOCTL_HID_GET_DEVICE_DESCRIPTOR-class code: not a probed one */
    CHECK_EQ(obhid_probe_io(&p, &r), 0);
    r = iorec(0, 1);
    CHECK_EQ(obhid_probe_io(&p, &r), 0);
    CHECK_EQ(p.io_n, 0);
    for (int i = 0; i < 20; i++) {
        r = iorec(codes[i % 4], i);
        (void)obhid_probe_io(&p, &r);
        CHECK(p.io_n <= OBHID_DBG_PROBE_IO);
    }
    CHECK_EQ(p.io_n, 14);
    r = iorec(0x000b0003, 2);                   /* a full block and an unknown code: still 0 and unchanged */
    CHECK_EQ(obhid_probe_io(&p, &r), 0);
    CHECK_EQ(p.io_n, 14);
}

TEST(test_probe_ioctl_codes)
{
    /* HID_CTL_CODE / HID_OUT_CTL_CODE on FILE_DEVICE_KEYBOARD (0x0b): CTL_CODE(0x0b, id, method, FILE_ANY_ACCESS) */
    CHECK_EQ(OBHID_IOCTL_GET_STRING,         (0x0bu << 16) | (4u << 2) | 3);     /* METHOD_NEITHER */
    CHECK_EQ(OBHID_IOCTL_SEND_IDLE,          (0x0bu << 16) | (10u << 2) | 3);
    CHECK_EQ(OBHID_IOCTL_GET_INPUT_REPORT,   (0x0bu << 16) | (104u << 2) | 2);   /* METHOD_OUT_DIRECT */
    CHECK_EQ(OBHID_IOCTL_GET_INDEXED_STRING, (0x0bu << 16) | (120u << 2) | 2);
}

/* ---- FR-M1: the drain is capped by the free room of the report queue (final review M1) ---- */

static uint32_t qcount(void) { return core.q.tail - core.q.head; }

static void fill_queue(uint32_t n)
{
    uint8_t r[10] = {OBHID_RID_KBD};

    for (uint32_t i = 0; i < n; i++)
        CHECK_EQ(obhid_queue_push(&core.q, r, sizeof r, &core.diag), 0);
}

/* the C11-review scenario: page v2, text of 34 events plus touch tap before the next poll, one report queue of 32 slots.
 * Failed before FR-M1 with diag.dropped == 1: 32 key reports and the touch report went in one call and the 'a' down was lost. */
TEST(test_inject_fr_m1_text_and_tap_nothing_dropped)
{
    uint8_t out[OBHID_REPORT_MAX], seen[64][OBHID_REPORT_MAX];
    int nkbd = 0, ntouch = 0, rounds = 0;

    start_ptp();
    for (int i = 0; i < 17; i++) {          /* "abcdefghijklmnopq": down, up per character */
        put((uint8_t)(0x04 + i), 1);
        put((uint8_t)(0x04 + i), 0);
    }
    tput(OBHID_TEV_MOVE, 0, 4000, 4000, 0); tput(OBHID_TEV_FRAME, 0, 0, 0, 0);
    tput(OBHID_TEV_UP, 0, 0, 0, 0);         tput(OBHID_TEV_FRAME, 0, 0, 0, 0);

    /* one poll's drain with nothing read in between: the queue must not overflow */
    obhid_inject_drain(&inj, &page, 100);
    CHECK_EQ(core.diag.dropped, 0);
    CHECK(qcount() <= OBHID_QUEUE);

    /* then Windows reads after every poll */
    do {
        int n;

        while ((n = pop(out)) > 0) {
            if (out[0] == OBHID_RID_KBD) {
                CHECK(nkbd < 34);
                if (nkbd < 34)
                    memcpy(seen[nkbd], out, 10);
                nkbd++;
            } else {
                CHECK_EQ(out[0], OBHID_RID_PTP);
                ntouch++;
            }
        }
        CHECK(rounds < 20);
        obhid_inject_drain(&inj, &page, 100 + 8 * (uint32_t)(++rounds));
        CHECK_EQ(core.diag.dropped, 0);
    } while (page.ev_head != page.ev_tail || page.tev_head != page.tev_tail || qcount());
    CHECK_EQ(nkbd, 34);
    CHECK_EQ(ntouch, 2);
    for (int i = 0; i < 17 && i * 2 + 1 < nkbd; i++) {   /* every report, in order: down then release, 'a' first */
        CHECK_EQ(seen[2 * i][3], 0x04 + i);
        CHECK_EQ(seen[2 * i + 1][3], 0);
    }
    CHECK_EQ(core.diag.dropped, 0);
    CHECK_EQ(core.diag.inj_events, 34);
    CHECK_EQ(core.diag.inj_touch, 2);
}

/* reports still queued from the previous poll count: with 30 queued only 2 key events go in, the rest stay in the page ring */
TEST(test_inject_fr_m1_queued_reports_limit_keys)
{
    start();
    for (int i = 0; i < 10; i++) { put(0x04, 1); put(0x04, 0); }
    fill_queue(30);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 100), 2);
    CHECK_EQ(page.ev_tail, 2);
    CHECK_EQ(qcount(), 32);
    CHECK_EQ(core.diag.dropped, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 200), 0);   /* queue full: nothing consumed, nothing lost */
    CHECK_EQ(page.ev_tail, 2);
    CHECK_EQ(core.diag.dropped, 0);
    CHECK_EQ(flush(), 32);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 300), 18);  /* the rest, still in order */
    CHECK_EQ(page.ev_tail, 20);
    CHECK_EQ(core.diag.dropped, 0);
}

/* Collections 0x7: a media key event pushes report 1 and report 7, so each event needs 2 slots */
TEST(test_inject_fr_m1_consumer_counts_two_per_event)
{
    struct obhid_io io;
    uint8_t out[OBHID_REPORT_MAX];
    int n1 = 0, n7 = 0, rounds = 0;

    memset(&rig, 0, sizeof rig);
    memset(&page, 0, sizeof page);
    rig_io(&rig, &io);
    obhid_core_init(&core, &io, OBHID_COL_KBD | OBHID_COL_CONSUMER, 0);
    obhid_fn_init(&core.fn, OBHID_FN_MODE_MEDIA, 1);     /* F1 without Fn = Brightness Down (report 7 bit 7) */
    obhid_inject_init(&inj, &core);
    for (int i = 0; i < 20; i++) { put(0x3A, 1); put(0x3A, 0); }
    CHECK_EQ(obhid_inject_drain(&inj, &page, 100), 16);  /* 32 slots / 2 reports per event */
    CHECK_EQ(qcount(), 32);
    CHECK_EQ(core.diag.dropped, 0);
    do {
        int n;

        while ((n = pop(out)) > 0) {
            if (out[0] == OBHID_RID_KBD)
                n1++;
            else if (out[0] == OBHID_RID_CONSUMER)
                n7++;
        }
        CHECK(rounds < 20);
        obhid_inject_drain(&inj, &page, 100 + 8 * (uint32_t)(++rounds));
        CHECK_EQ(core.diag.dropped, 0);
    } while (page.ev_head != page.ev_tail || qcount());
    CHECK_EQ(n1, 40);
    CHECK_EQ(n7, 40);
    CHECK_EQ(core.diag.dropped, 0);
}

/* F1 of review task-FR-M1: pins the CONSUMER cost of 2 reports per key event with an exact boundary. 31 queued leaves room for 1,
 * which is not enough for one F1 event (report 1 + report 7), so nothing is taken; 32 - 31 + 1 popped = room 2 takes exactly one. */
TEST(test_inject_fr_m1_consumer_cost_boundary)
{
    struct obhid_io io;
    uint8_t out[OBHID_REPORT_MAX];

    memset(&rig, 0, sizeof rig);
    memset(&page, 0, sizeof page);
    rig_io(&rig, &io);
    obhid_core_init(&core, &io, OBHID_COL_KBD | OBHID_COL_CONSUMER, 0);
    obhid_fn_init(&core.fn, OBHID_FN_MODE_MEDIA, 1);
    obhid_inject_init(&inj, &core);
    put(0x3A, 1); put(0x3A, 0);
    fill_queue(31);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 100), 0);   /* room 1 < cost 2 */
    CHECK_EQ(core.diag.dropped, 0);
    CHECK(pop(out) > 0);                                 /* room is now 2 */
    CHECK_EQ(obhid_inject_drain(&inj, &page, 108), 1);
    CHECK_EQ(qcount(), 32);
    CHECK_EQ(core.diag.dropped, 0);
}

/* a touch FRAME needs one free slot: on a full queue the FRAME stays in the ring (ops before it are consumed) */
TEST(test_inject_fr_m1_touch_frame_waits_for_room)
{
    uint8_t out[OBHID_REPORT_MAX];

    start_ptp();
    fill_queue(OBHID_QUEUE);
    tput(OBHID_TEV_MOVE, 0, 4000, 4000, 0); tput(OBHID_TEV_FRAME, 0, 0, 0, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 100), 1);
    CHECK_EQ(page.tev_tail, 1);                 /* MOVE taken, FRAME not */
    CHECK_EQ(core.diag.inj_touch, 0);
    CHECK_EQ(core.diag.dropped, 0);
    CHECK_EQ(flush(), 32);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 108), 1);
    CHECK_EQ(page.tev_tail, 2);
    CHECK_EQ(core.diag.inj_touch, 1);
    CHECK_EQ(pop(out), 35);
    check_contact(out, 0, 0x03, 0x20, 4000, 4000);
    CHECK_EQ(core.diag.dropped, 0);
}

/* a full queue costs the keys of the same call too: keys take the room first, the FRAME waits for the next call */
TEST(test_inject_fr_m1_keys_then_frame_share_room)
{
    start_ptp();
    for (int i = 0; i < 32; i++)
        put((uint8_t)(0x04 + (i & 1)), (uint8_t)((i + 1) & 1));
    tput(OBHID_TEV_MOVE, 0, 4000, 4000, 0); tput(OBHID_TEV_FRAME, 0, 0, 0, 0);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 100), 33);  /* 32 keys fill the queue, MOVE taken, FRAME waits */
    CHECK_EQ(qcount(), 32);
    CHECK_EQ(core.diag.dropped, 0);
    CHECK_EQ(page.tev_tail, 1);
    CHECK_EQ(flush(), 32);
    CHECK_EQ(obhid_inject_drain(&inj, &page, 108), 1);
    CHECK_EQ(core.diag.inj_touch, 1);
    CHECK_EQ(core.diag.dropped, 0);
}
