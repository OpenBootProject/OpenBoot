// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* C11, owner binding 2: end-to-end host proof that debug keyboard and trackpad injection still reaches the HID reports Windows
 * reads after the devices went native.
 *
 * The chain under test, nothing in between replaced by a stub:
 *   monitor-level command (key events as cmd_inject builds them, touch grammar obhid_inj_touch_ops from the EL2 writer)
 *   -> obhid_inj_put_keys / obhid_inj_put_touch (openboot/src/dbg/dbg_obhid_inj.c, linked here)
 *   -> a host obhid_dbg_page v2 (the 4 KiB page the KMDF glue shares with the debug core)
 *   -> obhid_inject_drain (debug configuration of the core, -DOBHID_TEST_INPUT)
 *   -> the production report path (obhid_core_route / obhid_core_route_inj, Fn layer, PTP/mouse builder)
 *   -> obhid_queue_pop, the call IOCTL_HID_READ_REPORT completes with.
 * The fake device (rig) must never be written: no DockChannel TX, no mailbox message.
 *
 * "After the devices go native" = vinput absent (P:T30, vinput argument 0) and obhid registered (obhid_test != 0 and the host
 * attached). Facts about the page and the grammar: docs/obhid-debug.md sections 3-5. The key event generators below are the
 * ones of cmd_inject (openboot/src/dbg/dbg_mon.c inj_char / inj_chord, static there; dbg_mon.c cannot be linked into a host test
 * and is not touched by this stream): same Shift 0xE1 wrapping, same down order and reverse up order, same names through
 * vinput_key_name / vinput_ascii_key from the header-only openboot/src/vinput_page.h. When P:T16 wires cmd_inject onto
 * dbg_obhid_inj.c these generators should move there so this test links the production code instead of a copy. */
#include <string.h>
#include "dbg_test.h"
#include "obhid_rig.h"
#include "obhid_inject.h"
#include "dbg/dbg_obhid_inj.h"
#include "vinput_page.h"
#include "fixtures.h"

#define PAGE_ADDR 0x80000000ULL   /* the fake address the debug core would hold; maps onto `page` */
#define MAX_REPORTS 128

static struct rig rig, ref_rig;                 /* ref_rig: a second device, the physical keyboard of the same-state comparison */
static struct obhid_core core, ref_core;
static struct obhid_inject inj;
static struct obhid_dbg_page page;
static uint32_t now_ms;
static uint64_t dmb_calls;

static uint8_t rep[MAX_REPORTS][OBHID_REPORT_MAX];
static int replen[MAX_REPORTS], nrep;

/* ---- the fake EL2 memory: only the page, bounds-checked ---- */

static int mem_rd(void *ctx, u64 addr, void *dst, u32 len)
{
    if (addr < PAGE_ADDR || addr - PAGE_ADDR + len > sizeof page)
        return -1;
    memcpy(dst, (const uint8_t *)ctx + (addr - PAGE_ADDR), len);
    return 0;
}

static int mem_wr(void *ctx, u64 addr, const void *src, u32 len)
{
    if (addr < PAGE_ADDR || addr - PAGE_ADDR + len > sizeof page)
        return -1;
    memcpy((uint8_t *)ctx + (addr - PAGE_ADDR), src, len);
    return 0;
}

static void mem_dmb(void *ctx) { dmb_calls++; }

static const struct obhid_inj_mem mem = {.ctx = &page, .rd = mem_rd, .wr = mem_wr, .dmb = mem_dmb};

/* ---- the rig: page initialised as obhid_dbg_start does, core and injector in the debug configuration ---- */

static void page_init(uint32_t collections)
{
    memset(&page, 0, sizeof page);
    page.magic = OBHID_DBG_MAGIC;
    page.version = OBHID_DBG_VERSION;
    page.slots = OBHID_DBG_SLOTS;
    page.tslots = OBHID_DBG_TSLOTS;
    page.collections = collections;
    page.start_valid = 1;
}

static void start(uint32_t collections)
{
    struct obhid_io io;

    memset(&rig, 0, sizeof rig);
    memset(&ref_rig, 0, sizeof ref_rig);
    page_init(collections);
    rig_io(&rig, &io);
    obhid_core_init(&core, &io, collections, 0);
    rig_io(&ref_rig, &io);
    obhid_core_init(&ref_core, &io, collections, 0);
    obhid_inject_init(&inj, &core);
    now_ms = 1000;
    nrep = 0;
}

static void start_ptp(uint8_t input_mode)
{
    uint8_t set[2] = {OBHID_RID_INPUT_MODE, input_mode};

    start(OBHID_COL_KBD | OBHID_COL_PTP);
    CHECK_EQ(obhid_core_feature_set(&core, set, 2), 0);
    CHECK_EQ(core.ptp.mode, input_mode);
}

/* what Windows does: read every queued report */
static void collect(void)
{
    uint8_t out[OBHID_REPORT_MAX];
    int n;

    while ((n = obhid_queue_pop(&core.q, out, sizeof out)) > 0) {
        CHECK(nrep < MAX_REPORTS);
        if (nrep >= MAX_REPORTS)
            return;
        memcpy(rep[nrep], out, (size_t)n);
        replen[nrep++] = n;
    }
}

/* the driver's poll loop: obhid_core_poll, then obhid_inject_drain, 8 ms of driver clock per round, until both rings are empty */
static void pump(void)
{
    int polls = 0;

    while (page.ev_head != page.ev_tail || page.tev_head != page.tev_tail) {
        CHECK(polls < 200);
        if (polls++ >= 200)
            return;
        obhid_core_poll(&core);
        obhid_inject_drain(&inj, &page, now_ms);
        now_ms += 8;
        collect();
    }
}

/* the device was never written (checked at the end of every test, and by e2e_device_never_written) */
static void finish(void)
{
    CHECK_EQ(rig.dc_tx_writes, 0);
    CHECK_EQ(rig.nsent, 0);
    CHECK_EQ(core.diag.mbox_echo, 0);
    CHECK_EQ(core.diag.dropped, 0);
}

/* ---- key events exactly as cmd_inject builds them ---- */

struct evbuf { struct obhid_dbg_ev ev[128]; u32 n; };

static void ev_add(struct evbuf *b, uint8_t usage, uint8_t down)
{
    CHECK(b->n < 128);
    if (b->n < 128)
        b->ev[b->n++] = (struct obhid_dbg_ev){usage, down, 0};
}

static int ev_char(struct evbuf *b, char c)   /* inj_char */
{
    bool shift;
    u8 usage;

    if (!vinput_ascii_key(c, &usage, &shift))
        return 0;
    if (shift)
        ev_add(b, 0xE1, 1);
    ev_add(b, usage, 1);
    ev_add(b, usage, 0);
    if (shift)
        ev_add(b, 0xE1, 0);
    return 1;
}

static void ev_text(struct evbuf *b, const char *s)   /* `input inject text`, escapes already resolved */
{
    for (; *s; s++)
        CHECK(ev_char(b, *s));
}

static void ev_chord(struct evbuf *b, const char *s)  /* inj_chord: down in order, up in reverse */
{
    u8 keys[6];
    u32 n = 0;

    for (;;) {
        char w[8];
        u32 len = 0;

        while (s[len] && s[len] != '+')
            len++;
        CHECK(n < 6 && len > 0 && len < sizeof w);
        memcpy(w, s, len);
        w[len] = 0;
        CHECK(vinput_key_name(w, &keys[n]));
        n++;
        if (!s[len])
            break;
        s += len + 1;
    }
    for (u32 i = 0; i < n; i++)
        ev_add(b, keys[i], 1);
    for (u32 i = n; i-- > 0;)
        ev_add(b, keys[i], 0);
}

static void send_keys(const struct evbuf *b)
{
    struct obhid_inj_res r;
    uint64_t was = page.ev_head;

    CHECK_EQ(obhid_inj_put_keys(&mem, PAGE_ADDR, b->ev, b->n, &r), OBHID_INJ_OK);
    CHECK_EQ(r.head, page.ev_head);
    CHECK_EQ(page.ev_head, was + b->n);
}

/* `input inject touch <line>`: grammar -> ring */
static void send_touch(const char *line)
{
    struct obhid_dbg_tev ops[OBHID_DBG_TSLOTS];
    struct obhid_inj_res r;
    uint64_t was = page.tev_head;
    char buf[96], *argv[8];
    int argc = 0, n;

    CHECK(strlen(line) < sizeof buf);
    strcpy(buf, line);
    for (char *p = strtok(buf, " "); p && argc < 8; p = strtok(NULL, " "))
        argv[argc++] = p;
    n = obhid_inj_touch_ops(argc, argv, ops, OBHID_DBG_TSLOTS);
    CHECK(n > 0);
    CHECK_EQ(obhid_inj_put_touch(&mem, PAGE_ADDR, ops, (u32)n, &r), OBHID_INJ_OK);
    CHECK_EQ(r.head, page.tev_head);
    CHECK_EQ(page.tev_head, was + (u32)n);
}

/* ---- the physical keyboard of the same state: a device frame on interface 2 through a second core ---- */

struct model { uint8_t mods, keys[6], nkeys, fn; };

static void model_apply(struct model *m, uint8_t usage, uint8_t down)
{
    if (usage == 0xFF) {
        m->fn = down;
    } else if (usage >= 0xE0) {
        uint8_t bit = (uint8_t)(1u << (usage - 0xE0));

        m->mods = down ? (uint8_t)(m->mods | bit) : (uint8_t)(m->mods & ~bit);
    } else {
        for (unsigned i = 0; i < m->nkeys; i++)
            if (m->keys[i] == usage) {
                if (!down) {
                    memmove(m->keys + i, m->keys + i + 1, m->nkeys - i - 1);
                    m->keys[--m->nkeys] = 0;
                }
                return;
            }
        if (down)
            m->keys[m->nkeys++] = usage;
    }
}

static int physical_report(const struct model *m, uint8_t out[OBHID_REPORT_MAX])
{
    uint8_t p[8 + 10] = {0}, *body = p + 8;

    p[2] = 10;
    body[0] = OBHID_RID_KBD;
    body[1] = m->mods;
    memcpy(body + 3, m->keys, m->nkeys);
    body[9] = m->fn ? 0x02 : 0;
    rig_dc_push_frame(&ref_rig, 2, p, sizeof p);
    obhid_core_poll(&ref_core);
    return obhid_queue_pop(&ref_core.q, out, OBHID_REPORT_MAX);
}

static int has_usage(const uint8_t *r, uint8_t usage)
{
    for (int i = 3; i < 9; i++)
        if (r[i] == usage)
            return 1;
    return 0;
}

static int all_zero_kbd(const uint8_t *r)
{
    for (int i = 1; i < 10; i++)
        if (r[i])
            return 0;
    return r[0] == OBHID_RID_KBD;
}

/* ---- touch helpers ---- */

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

static void push_device_touch(void)   /* a frame of the physical trackpad (captured fixture) on interface 1 */
{
    uint8_t p[8 + OBHID_MAX_PAYLOAD] = {0};
    uint32_t len = fx_touch[1].len;   /* id 1 state 4: a touching device frame (CU1-1; fx_touch[0] is state 1) */

    p[2] = (uint8_t)len;
    p[3] = (uint8_t)(len >> 8);
    memcpy(p + 8, fx_touch[1].data, len);
    rig_dc_push_frame(&rig, 1, p, 8 + len);
    obhid_core_poll(&core);
}

/* ---- tests ---- */

TEST(e2e_text_reaches_reports)
{
    struct evbuf b = {0};
    struct model m = {0};
    uint8_t want[OBHID_REPORT_MAX];
    /* echo obhid\n: e c h o space o b h i d enter */
    static const uint8_t usages[] = {0x08, 0x06, 0x0B, 0x12, 0x2C, 0x12, 0x05, 0x0B, 0x0C, 0x07, 0x28};

    start(OBHID_COL_KBD);
    ev_text(&b, "echo obhid\n");
    CHECK_EQ(b.n, 22);
    for (unsigned i = 0; i < sizeof usages; i++) {
        CHECK_EQ(b.ev[2 * i].usage, usages[i]);
        CHECK_EQ(b.ev[2 * i].down, 1);
        CHECK_EQ(b.ev[2 * i + 1].usage, usages[i]);
        CHECK_EQ(b.ev[2 * i + 1].down, 0);
    }
    send_keys(&b);
    pump();
    CHECK_EQ(nrep, b.n);
    CHECK_EQ(page.ev_tail, b.n);
    for (u32 i = 0; i < b.n && (int)i < nrep; i++) {
        model_apply(&m, b.ev[i].usage, b.ev[i].down);
        CHECK_EQ(physical_report(&m, want), 10);
        CHECK_EQ(replen[i], 10);
        CHECK_MEM(rep[i], want, 10);                 /* the same bytes the physical keyboard produces for that state */
    }
    CHECK_EQ(rep[0][0], OBHID_RID_KBD);
    CHECK_EQ(rep[0][3], 0x08);                       /* 'e' down */
    CHECK(all_zero_kbd(rep[1]));                     /* 'e' up */
    CHECK(all_zero_kbd(rep[nrep - 1]));              /* the last is all zero */
    CHECK_EQ(core.diag.inj_events, b.n);
    CHECK_EQ(core.diag.rep_kbd, b.n);
    CHECK_EQ(inj.inj_bad, 0);
    finish();
}

TEST(e2e_setup_console_chord)
{
    struct evbuf b = {0};

    start(OBHID_COL_KBD | OBHID_COL_PTP | OBHID_COL_CONSUMER);   /* consumer on, so a stray report 7 would show */
    CHECK_EQ(core.fn.mode, OBHID_FN_MODE_FKEYS);
    ev_chord(&b, "lshift+f10");
    CHECK_EQ(b.n, 4);
    send_keys(&b);
    pump();
    CHECK_EQ(nrep, 4);
    for (int i = 0; i < 4; i++) {
        CHECK_EQ(replen[i], 10);
        CHECK_EQ(rep[i][0], OBHID_RID_KBD);          /* no report 7 */
    }
    CHECK_EQ(rep[0][1], 0x02); CHECK_EQ(rep[0][3], 0);       /* {1, 02, 0, 00..} */
    CHECK_EQ(rep[1][1], 0x02); CHECK_EQ(rep[1][3], 0x43);    /* {1, 02, 0, 43..}: F10 stays F10 in FKEYS mode */
    CHECK_EQ(rep[2][1], 0x02); CHECK_EQ(rep[2][3], 0);       /* F10 up, shift still down */
    CHECK(all_zero_kbd(rep[3]));
    CHECK_EQ(core.consumer, 0);
    finish();
}

TEST(e2e_fn_left_is_home)
{
    struct evbuf b = {0};

    start(OBHID_COL_KBD);
    ev_chord(&b, "fn+left");
    CHECK_EQ(b.n, 4);
    CHECK_EQ(b.ev[0].usage, 0xFF);
    send_keys(&b);
    pump();
    CHECK_EQ(nrep, 4);
    CHECK_EQ(rep[1][3], 0x4A);                       /* Home through the Fn layer */
    CHECK_EQ(rep[1][9], 0x02);                       /* Fn held */
    for (int i = 0; i < nrep; i++)
        CHECK(!has_usage(rep[i], 0x50));             /* Left arrow never reaches Windows */
    CHECK(all_zero_kbd(rep[3]));
    finish();
}

TEST(e2e_fn_f12_volume_up)
{
    struct evbuf b = {0};
    int n7 = 0;

    start(OBHID_COL_KBD | OBHID_COL_PTP | OBHID_COL_CONSUMER);
    ev_chord(&b, "fn+f12");
    CHECK_EQ(b.n, 4);
    send_keys(&b);
    pump();
    for (int i = 0; i < nrep; i++) {
        if (rep[i][0] == OBHID_RID_CONSUMER) {
            CHECK_EQ(replen[i], 2);
            CHECK_EQ(rep[i][1], n7 == 0 ? 0x10 : 0);   /* {7, 0x10} then {7, 0} */
            n7++;
        } else {
            CHECK_EQ(rep[i][0], OBHID_RID_KBD);
            CHECK(!has_usage(rep[i], 0x45));             /* F12 never reaches Windows as a key */
        }
    }
    CHECK_EQ(n7, 2);
    CHECK_EQ(core.consumer, 0);
    finish();
}

TEST(e2e_touch_move_ptp)
{
    start_ptp(3);
    send_touch("move 4000 4000 9000 6000");
    CHECK_EQ(page.tev_head, 20);
    pump();
    CHECK_EQ(nrep, 10);
    for (int k = 0; k <= 8 && k < nrep; k++) {
        CHECK_EQ(replen[k], 35);
        CHECK_EQ(rep[k][0], OBHID_RID_PTP);
        check_contact(rep[k], 0, 0x03, 0x20, (uint16_t)(4000 + 5000 * k / 8), (uint16_t)(4000 + 2000 * k / 8));
        CHECK_EQ(rep[k][33], 1);
    }
    CHECK_EQ(replen[9], 35);
    check_contact(rep[9], 0, 0x01, 0x20, 9000, 6000);   /* the lift frame, at the last position */
    CHECK_EQ(rep[9][33], 1);
    CHECK_EQ(core.diag.inj_touch, 10);
    CHECK_EQ(page.tev_tail, 20);
    CHECK_EQ(core.ptp.ndown, 0);
    CHECK_EQ(core.inj_touch_hold, 0);
    CHECK_EQ(inj.inj_bad, 0);
    finish();
}

TEST(e2e_touch_move_mouse)
{
    int sx = 0, sy = 0;

    start_ptp(0);
    send_touch("move 4000 4000 9000 6000");
    pump();
    CHECK_EQ(nrep, 10);
    for (int k = 0; k < nrep; k++) {
        CHECK_EQ(replen[k], 6);
        CHECK_EQ(rep[k][0], OBHID_RID_MOUSE);
        CHECK_EQ(rep[k][1], 0);
        sx += (int16_t)u16at(rep[k] + 2);
        sy += (int16_t)u16at(rep[k] + 4);
    }
    CHECK_EQ(u16at(rep[0] + 2), 0);                  /* the first frame has nothing to differ from */
    CHECK_EQ(u16at(rep[0] + 4), 0);
    CHECK_EQ(sx, 5000);
    CHECK_EQ(sy, 2000);
    CHECK_EQ(core.diag.inj_touch, 10);
    finish();
}

TEST(e2e_touch_click_button)
{
    static const uint8_t want[4] = {0, 1, 0, 0};

    start_ptp(3);
    send_touch("click 7000 4000");
    CHECK_EQ(page.tev_head, 8);
    pump();
    CHECK_EQ(nrep, 4);
    for (int i = 0; i < nrep && i < 4; i++) {
        CHECK_EQ(replen[i], 35);
        CHECK_EQ(rep[i][34], want[i]);
        check_contact(rep[i], 0, i < 3 ? 0x03 : 0x01, 0x20, 7000, 4000);
    }
    CHECK_EQ(core.ptp.button, 0);
    finish();
}

TEST(e2e_touch_scroll_two_fingers)
{
    static const uint16_t y[5] = {4000, 3500, 3000, 2500, 2000};

    start_ptp(3);
    send_touch("scroll 7000 4000 -2000 4");
    CHECK_EQ(page.tev_head, 18);
    pump();
    CHECK_EQ(nrep, 6);
    for (int k = 0; k < 5 && k < nrep; k++) {
        CHECK_EQ(rep[k][33], 2);
        check_contact(rep[k], 0, 0x03, 0x20, 6700, y[k]);
        check_contact(rep[k], 1, 0x03, 0x21, 7300, y[k]);
    }
    CHECK_EQ(rep[5][33], 2);                         /* both lifted, at the last position */
    check_contact(rep[5], 0, 0x01, 0x20, 6700, 2000);
    check_contact(rep[5], 1, 0x01, 0x21, 7300, 2000);
    CHECK_EQ(core.diag.inj_touch, 6);
    CHECK_EQ(core.ptp.ndown, 0);
    finish();
}

TEST(e2e_physical_touch_held_off)
{
    uint8_t out[OBHID_REPORT_MAX];
    uint32_t rt;

    start_ptp(3);
    send_touch("move 4000 4000 9000 6000 2");        /* 8 ops, 4 frames */
    obhid_core_poll(&core);
    obhid_inject_drain(&inj, &page, now_ms);         /* MOVE, FRAME, MOVE; the second FRAME waits */
    now_ms += 8;
    collect();
    CHECK_EQ(nrep, 1);
    CHECK_EQ(core.inj_touch_hold, 1);
    rt = core.diag.rep_touch;
    push_device_touch();                             /* the physical trackpad speaks during the injected move */
    CHECK_EQ(core.diag.rep_touch, rt + 1);           /* counted ... */
    CHECK_EQ(obhid_queue_pop(&core.q, out, sizeof out), 0);   /* ... and adds no report */
    CHECK_EQ(core.ptp.ndown, 1);                     /* only the injected contact is held */
    CHECK_EQ(core.ptp.down_id[0], 0x20);
    pump();                                          /* the rest of the move and the lift */
    CHECK_EQ(nrep, 4);
    check_contact(rep[3], 0, 0x01, 0x20, 9000, 6000);
    CHECK_EQ(core.inj_touch_hold, 0);
    rt = core.diag.rep_touch;
    push_device_touch();                             /* after the lift the device path builds again */
    CHECK_EQ(core.diag.rep_touch, rt + 1);
    CHECK_EQ(obhid_queue_pop(&core.q, out, sizeof out), 35);
    CHECK_EQ(out[0], OBHID_RID_PTP);
    finish();
}

TEST(e2e_device_never_written)
{
    struct evbuf b = {0};

    start(OBHID_COL_KBD | OBHID_COL_PTP | OBHID_COL_CONSUMER);
    {
        uint8_t set[2] = {OBHID_RID_INPUT_MODE, 3};

        CHECK_EQ(obhid_core_feature_set(&core, set, 2), 0);
    }
    ev_text(&b, "echo obhid\n");
    send_keys(&b);
    send_touch("tap 4000 4000");
    pump();
    b.n = 0;                                         /* one command at a time, as at the monitor: the queue holds 32 reports */
    ev_chord(&b, "lshift+f10");
    ev_chord(&b, "fn+left");
    ev_chord(&b, "fn+f12");
    send_keys(&b);
    pump();
    send_touch("click 7000 4000");
    pump();
    send_touch("move 4000 4000 9000 6000");
    pump();
    send_touch("scroll 7000 4000 -2000 4");
    pump();
    CHECK(nrep > 0);
    CHECK_EQ(core.diag.inj_events, 22 + 12);
    CHECK(core.diag.inj_touch > 0);
    CHECK_EQ(rig.dc_tx_writes, 0);                   /* no DockChannel TX write */
    CHECK_EQ(rig.nsent, 0);                          /* no MTP message of any kind */
    CHECK_EQ(rig.send0, 0);
    finish();
}

TEST(e2e_sink_after_native)
{
    u64 vinput = 0;   /* P:T30: the virtual keyboard no longer exists after the handover */

    CHECK_EQ(obhid_inj_sink(PAGE_ADDR, 1, vinput, false), OBHID_INJ_SINK_OBHID);   /* registered: keys */
    CHECK_EQ(obhid_inj_sink(PAGE_ADDR, 1, vinput, true), OBHID_INJ_SINK_OBHID);    /* registered: touch */
    CHECK_EQ(obhid_inj_sink(0, 1, vinput, false), OBHID_INJ_SINK_NONE);            /* not registered: the error line */
    CHECK_EQ(obhid_inj_sink(0, 1, vinput, true), OBHID_INJ_SINK_NONE);
    CHECK_EQ(obhid_inj_sink(PAGE_ADDR, 0, vinput, false), OBHID_INJ_SINK_NONE);    /* host not attached */
    CHECK_EQ(obhid_inj_sink(PAGE_ADDR, 0, vinput, true), OBHID_INJ_SINK_NONE);
    CHECK_EQ(obhid_inj_sink(0, 0, vinput, false), OBHID_INJ_SINK_NONE);
    CHECK_EQ(obhid_inj_sink(0, 0, vinput, true), OBHID_INJ_SINK_NONE);
    /* with the vinput page gone the sink is never VINPUT, whatever the other arguments */
    for (u64 t = 0; t <= PAGE_ADDR; t += PAGE_ADDR)
        for (u32 h = 0; h <= 1; h++)
            for (int touch = 0; touch <= 1; touch++)
                CHECK(obhid_inj_sink(t, h, vinput, touch != 0) != OBHID_INJ_SINK_VINPUT);
}

TEST(e2e_old_page_refused)
{
    struct obhid_dbg_tev op[2] = {{OBHID_TEV_MOVE, 0, 4000, 4000, 0, 0}, {OBHID_TEV_FRAME, 0, 0, 0, 0, 0}};
    struct obhid_dbg_ev ev = {0x04, 1, 0};
    static uint8_t before[sizeof page];
    struct obhid_inj_res r;

    start(OBHID_COL_KBD | OBHID_COL_PTP);
    page.version = 1;
    memcpy(before, &page, sizeof page);
    CHECK_EQ(obhid_inj_put_touch(&mem, PAGE_ADDR, op, 2, &r), OBHID_INJ_BAD_VERSION);
    CHECK_EQ(r.version, 1);
    CHECK_EQ(page.tev_head, 0);
    CHECK_MEM(&page, before, sizeof page);           /* rings and everything else untouched */
    CHECK_EQ(obhid_inj_put_keys(&mem, PAGE_ADDR, &ev, 1, &r), OBHID_INJ_BAD_VERSION);
    CHECK_EQ(page.ev_head, 0);
    CHECK_MEM(&page, before, sizeof page);
    pump();                                          /* nothing queued, nothing to drain */
    CHECK_EQ(nrep, 0);
    CHECK_EQ(core.diag.inj_events, 0);
    CHECK_EQ(core.diag.inj_touch, 0);
    finish();
}
