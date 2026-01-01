// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The vinput page layout and the monitor's vxhci reader. */
#include <string.h>
#include "dbg_test.h"
#include "dbg/dbg_mbox.h"
#include "dbg/dbg_mon.h"
#include "fake_mem.h"
#include "input_ring.h"
#include "vinput.h"
#include "vinput_page.h"
#include "vkbd.h"
#include "vusb_fn.h"

#define VPAGE_BASE 0x20030000ULL

static struct vinput_page pg;
static struct dbg_mbox mbox;
static struct dbg_mon mon;
static char text[0x10000];

static int run(const char *line)
{
    struct dbg_mon_out o = {text, 0, sizeof text};
    int rc;

    memset(text, 0, sizeof text);
    rc = mon_exec(&mon, line, &o, fake_now);
    text[o.len] = 0;
    return rc;
}

static void start(bool field)
{
    static bool mapped;

    if (!mapped) {
        fake_mem_map(VPAGE_BASE, &pg, sizeof pg);
        mapped = true;
    }
    memset(&mbox, 0, sizeof mbox);
    mbox.vinput = field ? VPAGE_BASE : 0;
    fake_now = 10000 * 1000;
    fake_now_step = 0;
    mon_init(&mon, &(struct dbg_mon_env){.mbox = &mbox});
}

static void fill(void)
{
    memset(&pg, 0, sizeof pg);
    pg.magic = VINPUT_MAGIC;
    pg.version = VINPUT_VERSION;
    pg.intid = 96;
    pg.base = 0x1f001000000ULL;
    pg.size = 0x10000;
    pg.ms_t[VX_MS_RUN] = 101;
    pg.ms_t[VX_MS_ADDRESSED] = 2001;
    pg.ms_t[VX_MS_IRQ_ENABLE] = 301;
}

TEST(vinput_page_layout) {
    CHECK_EQ(offsetof(struct vinput_page, inj_head), 64);
    CHECK_EQ(offsetof(struct vinput_page, inj_tail), 128);
    CHECK_EQ(offsetof(struct vinput_page, ms_t), 192);
    CHECK_EQ(offsetof(struct vinput_page, c), 256);
    CHECK_EQ(offsetof(struct vinput_page, log), 512);
    CHECK_EQ(offsetof(struct vinput_page, tr), 1024);
    CHECK_EQ(sizeof(struct vinput_trace), 800);
    CHECK_EQ(offsetof(struct vinput_page, inj), 2048);
    CHECK_STR(vinput_trace_site(VXS_TD_FIRST), "td_first");
    CHECK_STR(vinput_trace_site(VXS_IN_TRB), "in_trb");
    CHECK_STR(vinput_trace_site(VXS_COUNT), "?");
    CHECK_EQ(sizeof(struct vinput_counters), 256);
    CHECK_EQ(sizeof(struct vinput_page), 4096);
    CHECK_STR(vinput_ms_name(VX_MS_COUNT), "?");
    CHECK_STR(vinput_ms_name(VX_MS_HCE), "hce");
    CHECK_STR(vinput_ms_name(VX_MS_IRQ_ENABLE), "irq_enable");
}

TEST(mon_vxhci_lines) {
    const char *run_at, *addr_at;

    start(true);
    fill();
    pg.c.mmio_reads = 12;
    CHECK_EQ(run("vxhci"), MON_OK);
    CHECK(strstr(text, "vxhci: base 0x1f001000000 size 0x10000 intid 96 mmio r 12 w 0 unknown 0 doorbells 0 events 0\n") == text);
    CHECK(strstr(text, "vxhci: usbcmd 00000000 usbsts 00000000 portsc 00000000 iman 00000000 irq up 0 down 0 pumps 0 busy 0\n"));
    CHECK(strstr(text, "vxhci: slot state 0 addr 0 config 0 cmds 0 errors 0 xfers 0 errors 0 stalls 0 full 0 bad_dma 0\n"));
    CHECK(strstr(text, "vxhci: hid protocol 0 idle 0 leds 00 led_reports 0 in_trbs 0 reports 0 done 0 coalesced 0 dropped 0 lost 0 rawbad 0 rollover 0\n"));
    CHECK(strstr(text, "vxhci: inject head 0 tail 0 taken 0 bad 0 dropped 0\n"));
    run_at = strstr(text, "vxhci: milestone run t=100 ms\n");
    addr_at = strstr(text, "vxhci: milestone addressed t=2000 ms\n");
    CHECK(run_at && addr_at && run_at < addr_at);
    CHECK(!strstr(text, "milestone hcrst"));
    CHECK(strstr(text, "vxhci: milestone irq_enable t=300 ms\n"));
    CHECK(!strstr(text, "vxhci: mmio["));
}

TEST(mon_vxhci_slot2_and_vmsc_lines) {
    start(true);
    fill();
    CHECK_EQ(run("vxhci"), MON_OK);
    CHECK(strstr(text, "vxhci: slot2 state=0 ep3=disabled ep4=disabled\n"));
    CHECK(strstr(text, "vmsc: none\n"));
    fill();
    pg.c.s2_state = 3;
    pg.c.s2_ep3 = 1;
    pg.c.s2_ep4 = 2;
    pg.c.msc_present = 1;
    pg.c.msc_rd[0] = 24;
    pg.c.msc_rd[1] = 8;
    pg.c.msc_bad_cbw = 1;
    CHECK_EQ(run("vxhci"), MON_OK);
    CHECK(strstr(text, "vxhci: slot2 state=3 ep3=running ep4=halted\n"));
    CHECK(strstr(text, "vmsc: lun0 rd=24 lun1 rd=8 bad_cbw=1\n"));
}

TEST(mon_vxhci_mmio_lines) {
    start(true);
    fill();
    pg.c.log_n = 2;
    pg.log[0] = (struct vinput_mmio_rec){.off = 0, .size = 4, .write = 0, .val = 0x1100020};
    pg.log[1] = (struct vinput_mmio_rec){.off = 0x20, .size = 4, .write = 1, .val = 1};
    CHECK_EQ(run("vxhci mmio"), MON_OK);
    CHECK(strstr(text, "vxhci: mmio[0] r 0000 size 4 val 1100020\n"));
    CHECK(strstr(text, "vxhci: mmio[1] w 0020 size 4 val 1\n"));
    CHECK(!strstr(text, "mmio[2]"));
}

TEST(mon_vxhci_trace_lines) {
    struct vinput_trace *t = &pg.tr;
    char *first, *a, *b;

    start(true);
    fill();
    CHECK_EQ(run("vxhci trace"), MON_OK);
    CHECK_STR(text, "vxhci: trace n 0 refused 0 stalls 0 slots 32\n");
    t->n = 37; /* the ring has wrapped: entries 5..36 */
    for (u32 i = 0; i < VINPUT_TRACE_SLOTS; i++) {
        t->r[i].kind = VXT_CMD;
        t->r[i].d[3] = 0x2E01;
        t->r[i].seq = (u16)(i < 5 ? 32 + i : i);
    }
    t->refused = 2;
    pg.c.stalls = 3;
    t->first = (struct vinput_trace_rec){.d = {0x2222, 0, 0, 0x1C01}, .kind = VXT_XFER, .site = VXS_TD_FIRST, .slot = 1, .ep = 1, .cc = 5};
    t->r[7].kind = VXT_XFER;
    t->r[7].site = VXS_TD_AFTER_STATUS;
    t->r[7].cc = 5;
    CHECK_EQ(run("vxhci trace"), MON_OK);
    CHECK(strstr(text, "vxhci: trace n 37 refused 2 stalls 3 slots 32\n") == text);
    first = strstr(text, "vxhci: first_refusal xfer slot 1 ep 1 cc 5 site td_first trb 00002222 00000000 00000000 00001c01\n");
    CHECK(first);
    a = strstr(text, "vxhci: tr[5] cmd slot 0 ep 0 cc 0 site - trb 00000000 00000000 00000000 00002e01\n");
    b = strstr(text, "vxhci: tr[36] cmd slot 0 ep 0 cc 0 site - trb 00000000 00000000 00000000 00002e01\n");
    CHECK(a && b && first < a && a < b);
    CHECK(!strstr(text, "vxhci: tr[4]"));
    CHECK(strstr(text, "vxhci: tr[7] xfer slot 0 ep 0 cc 5 site td_after_status "));
    CHECK_EQ(run("vxhci trace x"), MON_ERR);
}

TEST(mon_vxhci_not_running) {
    start(false);
    CHECK_EQ(run("vxhci"), MON_OK);
    CHECK_STR(text, "vxhci: not running\n");
    start(true);
    memset(&pg, 0, sizeof pg);
    CHECK_EQ(run("vxhci"), MON_ERR);
    CHECK_STR(text, "vxhci: bad magic 0x0\n");
}

TEST(mon_vxhci_rows_listed) {
    bool a = false, b = false, c = false;

    for (const struct mon_cmd *r = mon_cmds; r->name; r++) {
        a |= !strcmp(r->name, "vxhci");
        b |= !strcmp(r->name, "vxhci mmio");
        c |= !strcmp(r->name, "vxhci trace");
    }
    CHECK(a);
    CHECK(b);
    CHECK(c);
}

/* ---- the keyboard state, the two sources and `input inject` ---- */

static struct vkbd kb;
static struct input_status st;
static struct vinput_src src;

static void kfresh(bool configured)
{
    fill();
    vkbd_init(&kb, &pg);
    if (configured)
        vkbd_ops.configured(&kb, true);
}

/* a 10-byte id-1 keyboard report: mods, first key, Fn in byte 9 */
static void kf(u8 *raw, u8 mods, u8 k0, u8 fn)
{
    memset(raw, 0, 10);
    raw[0] = 1;
    raw[1] = mods;
    raw[3] = k0;
    raw[9] = fn;
}

static void ap(u8 usage, u8 down)
{
    struct vkbd_event e = {usage, down};

    vkbd_apply(&kb, &e, 1);
}

static bool pop(u8 *out)
{
    u32 len = 0;
    bool ok = vkbd_ops.in_report(&kb, out, 8, &len, 0);

    CHECK(!ok || len == 8);
    return ok;
}

/* payload = {flags, len, 0 0 0 0, body}, as the MTP driver hands a report to input_capture */
static void capture_key(u32 iface, const u8 *body, u32 n)
{
    u8 p[8 + 16] = {0};

    p[2] = (u8)n;
    memcpy(p + 8, body, n);
    input_capture(&st, iface, p, 8 + n, 1);
}

static void sfresh(void)
{
    input_status_init(&st, MTFW_NONE, 0, 0);
    src = (struct vinput_src){.keys = &st};
}

TEST(vkbd_raw_diff_press_release) {
    u8 raw[10];
    struct vkbd_event ev[VKBD_RAW_EVENTS_MAX];

    kfresh(true);
    kf(raw, 0, 0x04, 0);
    CHECK_EQ(vkbd_raw_events(&kb, raw, 10, ev, VKBD_RAW_EVENTS_MAX), 1);
    CHECK(ev[0].usage == 0x04 && ev[0].down == 1);
    kf(raw, 0, 0, 0);
    CHECK_EQ(vkbd_raw_events(&kb, raw, 10, ev, VKBD_RAW_EVENTS_MAX), 1);
    CHECK(ev[0].usage == 0x04 && ev[0].down == 0);
}

TEST(vkbd_raw_diff_order) {
    u8 raw[10];
    struct vkbd_event ev[VKBD_RAW_EVENTS_MAX];

    kfresh(true);
    kf(raw, 0x02, 0x04, 0x02);
    CHECK_EQ(vkbd_raw_events(&kb, raw, 10, ev, VKBD_RAW_EVENTS_MAX), 3);
    CHECK(ev[0].usage == 0xe1 && ev[0].down == 1);
    CHECK(ev[1].usage == 0x04 && ev[1].down == 1);
    CHECK(ev[2].usage == VINPUT_USAGE_FN && ev[2].down == 1);
    kf(raw, 0, 0, 0);
    CHECK_EQ(vkbd_raw_events(&kb, raw, 10, ev, VKBD_RAW_EVENTS_MAX), 3);
    CHECK(ev[0].usage == 0xe1 && ev[0].down == 0);
    CHECK(ev[1].usage == 0x04 && ev[1].down == 0);
    CHECK(ev[2].usage == VINPUT_USAGE_FN && ev[2].down == 0);
}

TEST(vkbd_raw_bad_reports) {
    u8 raw[10];
    struct vkbd_event ev[VKBD_RAW_EVENTS_MAX];

    kfresh(true);
    kf(raw, 0, 0x04, 0);
    CHECK_EQ(vkbd_raw_events(&kb, raw, 8, ev, VKBD_RAW_EVENTS_MAX), 0);
    CHECK_EQ(pg.c.kbd_raw_bad, 1);
    raw[0] = 0x52;
    CHECK_EQ(vkbd_raw_events(&kb, raw, 10, ev, VKBD_RAW_EVENTS_MAX), 0);
    CHECK_EQ(pg.c.kbd_raw_bad, 2);
}

TEST(vkbd_boot_report_from_state) {
    u8 r[8];

    kfresh(true);
    ap(0xe1, 1);
    ap(0x04, 1);
    CHECK(pop(r));
    CHECK_MEM(r, ((u8[8]){0x02, 0, 0, 0, 0, 0, 0, 0}), 8);
    CHECK(pop(r));
    CHECK_MEM(r, ((u8[8]){0x02, 0, 0x04, 0, 0, 0, 0, 0}), 8);
    CHECK(!pop(r));
}

TEST(vkbd_rollover_after_six) {
    u8 r[8];

    kfresh(true);
    for (u8 u = 0x04; u < 0x0b; u++)
        ap(u, 1);
    vkbd_report(&kb, r);
    CHECK_MEM(r, ((u8[8]){0, 0, 1, 1, 1, 1, 1, 1}), 8);
    CHECK(pg.c.rollover >= 1);
    ap(0x0a, 0);
    vkbd_report(&kb, r);
    CHECK_MEM(r, ((u8[8]){0, 0, 4, 5, 6, 7, 8, 9}), 8);
}

TEST(vkbd_seventeenth_press_ignored) {
    kfresh(true);
    for (u8 u = 0x04; u < 0x04 + VKBD_MAX_DOWN + 1; u++)
        ap(u, 1);
    CHECK_EQ(kb.n_down, VKBD_MAX_DOWN);
    CHECK(pg.c.rollover >= 1);
}

TEST(vkbd_fn_does_not_change_the_report) {
    u8 r[8];

    kfresh(true);
    ap(VINPUT_USAGE_FN, 1);
    ap(0x3a, 1);
    CHECK(pop(r));
    CHECK_MEM(r, ((u8[8]){0, 0, 0x3a, 0, 0, 0, 0, 0}), 8);
    CHECK(!pop(r));
    CHECK_EQ(kb.fn, 1);
}

TEST(vkbd_unconfigured_drops_and_counts) {
    u8 r[8];
    struct vkbd_event ev[2] = {{0x04, 1}, {0x04, 0}};

    kfresh(false);
    vkbd_apply(&kb, ev, 2);
    CHECK_EQ(kb.q_n, 0);
    CHECK_EQ(pg.c.dropped_unconfigured, 2);
    vkbd_ops.configured(&kb, true);
    CHECK(!pop(r));
}

TEST(vkbd_queue_full_keeps_final_state) {
    u8 r[8], last[8], cur[8];
    u32 n = 0;

    kfresh(true);
    for (u32 i = 0; i < 100; i++) {
        ap(0x04 + i % 26, 1);
        ap(0x04 + i % 26, 0);
    }
    CHECK_EQ(kb.q_n, VKBD_QUEUE);
    CHECK(pg.c.coalesced > 0);
    while (pop(r)) {
        memcpy(last, r, 8);
        n++;
    }
    CHECK_EQ(n, VKBD_QUEUE);
    vkbd_report(&kb, cur);
    CHECK_MEM(last, ((u8[8]){0}), 8);
    CHECK_MEM(last, cur, 8);
    CHECK(!pop(r));
}

TEST(vkbd_same_state_no_report) {
    kfresh(true);
    ap(0x04, 1);
    ap(0x04, 1);
    CHECK_EQ(pg.c.reports, 1);
}

TEST(vkbd_idle_repeat) {
    u8 r[8], first[8];
    u32 len;

    kfresh(true);
    vkbd_ops.set_idle(&kb, 2, 0);
    ap(0x04, 1);
    CHECK(vkbd_ops.in_report(&kb, first, 8, &len, 0));
    CHECK(!vkbd_ops.in_report(&kb, r, 8, &len, 7));
    CHECK(vkbd_ops.in_report(&kb, r, 8, &len, 8));
    CHECK_MEM(r, first, 8);
    CHECK(!vkbd_ops.in_report(&kb, r, 8, &len, 15));
}

TEST(vkbd_leds_recorded_not_sent) {
    kfresh(true);
    CHECK_EQ(vkbd_ops.set_report(&kb, 2, 0, (const u8[]){0x02}, 1, 50), VUSB_CTL_OK);
    CHECK_EQ(kb.leds, 0x02);
    CHECK_EQ(pg.c.led_reports, 1);
    CHECK_EQ(pg.ms_t[VX_MS_LEDS], 51);
    CHECK_EQ(vkbd_ops.set_report(&kb, 3, 0, (const u8[]){0x02}, 1, 50), VUSB_CTL_STALL);
}

TEST(vkbd_get_report) {
    u8 b[8];
    u32 len = 0;

    kfresh(true);
    ap(0x04, 1);
    CHECK_EQ(vkbd_ops.get_report(&kb, 1, 0, b, 8, &len), VUSB_CTL_OK);
    CHECK_EQ(len, 8);
    CHECK_MEM(b, ((u8[8]){0, 0, 4, 0, 0, 0, 0, 0}), 8);
    kb.leds = 5;
    CHECK_EQ(vkbd_ops.get_report(&kb, 2, 0, b, 8, &len), VUSB_CTL_OK);
    CHECK(len == 1 && b[0] == 5);
    CHECK_EQ(vkbd_ops.get_report(&kb, 3, 0, b, 8, &len), VUSB_CTL_STALL);
}

TEST(vinput_physical_and_injected_same_reports) {
    u8 raw[10], a[2][8], b[2][8];

    kfresh(true);
    sfresh();
    CHECK_EQ(vinput_poll(&src, &pg, &kb), 0);
    kf(raw, 0, 0x04, 0);
    capture_key(2, raw, 10);
    kf(raw, 0, 0, 0);
    capture_key(2, raw, 10);
    CHECK_EQ(vinput_poll(&src, &pg, &kb), 2);
    CHECK(pop(a[0]) && pop(a[1]) && !pop(raw));

    kfresh(true);
    sfresh();
    pg.inj[0] = (struct vinput_inj){1, VINPUT_INJ_KEY, 0x04, 1, 0};
    pg.inj[1] = (struct vinput_inj){2, VINPUT_INJ_KEY, 0x04, 0, 0};
    pg.inj_head = 2;
    CHECK_EQ(vinput_poll(&src, &pg, &kb), 2);
    CHECK(pop(b[0]) && pop(b[1]) && !pop(raw));

    CHECK_MEM(a[0], ((u8[8]){0, 0, 4, 0, 0, 0, 0, 0}), 8);
    CHECK_MEM(a[1], ((u8[8]){0}), 8);
    CHECK_MEM(a, b, sizeof a);
}

TEST(vinput_first_poll_starts_at_head) {
    u8 raw[10];

    kfresh(true);
    sfresh();
    kf(raw, 0, 0x04, 0);
    for (u32 i = 0; i < 10; i++)
        capture_key(2, raw, 10);
    CHECK_EQ(vinput_poll(&src, &pg, &kb), 0);
    CHECK_EQ(src.key_cursor, 10);
    CHECK_EQ(kb.q_n, 0);
}

TEST(vinput_key_ring_filters_iface2) {
    u8 raw[10];

    kfresh(true);
    sfresh();
    vinput_poll(&src, &pg, &kb);
    kf(raw, 0, 0x04, 0);
    capture_key(3, raw, 10);
    input_capture(&st, 1, (u8[8 + 4]){0, 0, 4, 0, 0, 0, 0, 0, 0x75}, 12, 1);
    CHECK_EQ(vinput_poll(&src, &pg, &kb), 0);
    CHECK_EQ(pg.c.kbd_raw_bad, 0);
    CHECK_EQ(src.key_cursor, 1);
}

TEST(vinput_key_ring_overrun_takes_newest) {
    u8 raw[10];

    kfresh(true);
    sfresh();
    vinput_poll(&src, &pg, &kb);
    for (u32 i = 0; i < 100; i++) {
        kf(raw, 0, 0x04 + i % 20, 0);
        capture_key(2, raw, 10);
    }
    CHECK_EQ(vinput_poll(&src, &pg, &kb), 1);
    CHECK_EQ(pg.c.kbd_lost, 99);
    CHECK_EQ(src.key_cursor, 100);
}

TEST(vinput_key_record_busy_waits) {
    u8 raw[10];

    kfresh(true);
    sfresh();
    vinput_poll(&src, &pg, &kb);
    kf(raw, 0, 0x04, 0);
    capture_key(2, raw, 10);
    st.key[0].h.seq = 0;
    CHECK_EQ(vinput_poll(&src, &pg, &kb), 0);
    CHECK_EQ(src.key_cursor, 0);
    st.key[0].h.seq = 1;
    CHECK_EQ(vinput_poll(&src, &pg, &kb), 1);
    CHECK_EQ(src.key_cursor, 1);
}

TEST(vinput_key_copy_gone) {
    struct input_key_rec out;

    sfresh();
    st.key[0].h.seq = 65; /* index 64 lives in slot 0 */
    CHECK_EQ(input_key_copy(&st.key[0], 0, &out), INPUT_COPY_GONE);
    st.key[0].h.seq = 0;
    CHECK_EQ(input_key_copy(&st.key[0], 0, &out), INPUT_COPY_BUSY);
    st.key[0].h.seq = 1;
    CHECK_EQ(input_key_copy(&st.key[0], 0, &out), INPUT_COPY_OK);
}

TEST(vinput_inject_bad_seq_skipped) {
    kfresh(true);
    sfresh();
    pg.inj[0] = (struct vinput_inj){7, VINPUT_INJ_KEY, 0x04, 1, 0};
    pg.inj_head = 1;
    CHECK_EQ(vinput_poll(&src, &pg, &kb), 0);
    CHECK_EQ(pg.inj_bad, 1);
    CHECK_EQ(pg.inj_tail, 1);
}

TEST(vinput_inject_touch_and_unknown_counted_bad) {
    kfresh(true);
    sfresh();
    pg.inj[0] = (struct vinput_inj){1, VINPUT_INJ_TOUCH, 0, 0, 0};
    pg.inj[1] = (struct vinput_inj){2, 9, 0, 0, 0};
    pg.inj_head = 2;
    CHECK_EQ(vinput_poll(&src, &pg, &kb), 0);
    CHECK_EQ(pg.inj_bad, 2);
    CHECK_EQ(pg.inj_tail, 2);
}

TEST(vinput_inject_unconfigured_dropped) {
    kfresh(false);
    sfresh();
    pg.inj[0] = (struct vinput_inj){1, VINPUT_INJ_KEY, 0x04, 1, 0};
    pg.inj[1] = (struct vinput_inj){2, VINPUT_INJ_KEY, 0x04, 0, 0};
    pg.inj_head = 2;
    vinput_poll(&src, &pg, &kb);
    CHECK_EQ(pg.inj_taken, 2);
    CHECK_EQ(pg.inj_dropped, 2);
    CHECK_EQ(pg.c.dropped_unconfigured, 2);
    CHECK_EQ(pg.inj_tail, pg.inj_head);
}

TEST(vinput_inject_per_poll_bound) {
    kfresh(true);
    sfresh();
    for (u32 i = 0; i < 100; i++)
        pg.inj[i] = (struct vinput_inj){i + 1, VINPUT_INJ_KEY, 0x04, i & 1 ? 0 : 1, 0};
    pg.inj_head = 100;
    CHECK_EQ(vinput_poll(&src, &pg, &kb), VINPUT_INJ_PER_POLL);
    CHECK_EQ(pg.inj_tail, 32);
}

TEST(vinput_no_key_ring_still_injects) {
    kfresh(true);
    sfresh();
    src.keys = NULL; /* no input core: injection is the only source */
    pg.inj[0] = (struct vinput_inj){1, VINPUT_INJ_KEY, 0x04, 1, 0};
    pg.inj_head = 1;
    CHECK_EQ(vinput_poll(&src, &pg, &kb), 1);
    CHECK_EQ(pg.inj_tail, 1);
}

TEST(vinput_inject_lapped_ring_resyncs) {
    kfresh(true);
    sfresh();
    pg.inj_head = 300;
    CHECK_EQ(vinput_poll(&src, &pg, &kb), 0);
    CHECK_EQ(pg.inj_bad, 300);
    CHECK_EQ(pg.inj_tail, 300);
}

static void mstart(void)
{
    start(true);
    kfresh(true);
    sfresh();
}

static void slot_is(u32 idx, u8 code, u8 down)
{
    const struct vinput_inj *s = &pg.inj[idx % VINPUT_INJ_SLOTS];

    CHECK_EQ(s->seq, idx + 1);
    CHECK_EQ(s->kind, VINPUT_INJ_KEY);
    CHECK_EQ(s->code, code);
    CHECK_EQ(s->down, down);
}

TEST(mon_inject_key_tap) {
    mstart();
    CHECK_EQ(run("input inject key 0x04"), MON_OK);
    slot_is(0, 0x04, 1);
    slot_is(1, 0x04, 0);
    CHECK_EQ(pg.inj_head, 2);
    CHECK_STR(text, "input: inject 2 events queued (head 2)\n");
}

TEST(mon_inject_key_names_and_dir) {
    mstart();
    CHECK_EQ(run("input inject key f10 down"), MON_OK);
    slot_is(0, 0x43, 1);
    CHECK_EQ(pg.inj_head, 1);
    CHECK_EQ(run("input inject key lshift up"), MON_OK);
    slot_is(1, 0xe1, 0);
    CHECK_EQ(run("input inject key fn"), MON_OK);
    slot_is(2, 0xff, 1);
    slot_is(3, 0xff, 0);
    CHECK_EQ(pg.inj_head, 4);
    CHECK_EQ(run("input inject key 0"), MON_ERR);
    CHECK_STR(text, "bad arguments (monitor help)\n");
    CHECK_EQ(run("input inject key 0xe8"), MON_ERR);
    CHECK_EQ(run("input inject key zz"), MON_ERR);
    CHECK_EQ(run("input inject key a sideways"), MON_ERR);
    CHECK_EQ(run("input inject key 0x04 sideways"), MON_ERR);
    CHECK_EQ(pg.inj_head, 4);
}

TEST(mon_inject_chord) {
    mstart();
    CHECK_EQ(run("input inject chord lshift+f10"), MON_OK);
    slot_is(0, 0xe1, 1);
    slot_is(1, 0x43, 1);
    slot_is(2, 0x43, 0);
    slot_is(3, 0xe1, 0);
    CHECK_EQ(pg.inj_head, 4);
    CHECK_EQ(run("input inject chord a+b+c+d+e+f+g"), MON_ERR);
    CHECK_STR(text, "bad arguments (monitor help)\n");
    CHECK_EQ(run("input inject chord lshift+"), MON_ERR);
    CHECK_EQ(pg.inj_head, 4);
}

TEST(mon_inject_text) {
    mstart();
    CHECK_EQ(run("input inject text Echo hi\\n"), MON_OK);
    CHECK_STR(text, "input: inject 18 events queued (head 18)\n");
    slot_is(0, 0xe1, 1);
    slot_is(1, 0x08, 1);
    slot_is(2, 0x08, 0);
    slot_is(3, 0xe1, 0);
    slot_is(16, 0x28, 1);
    slot_is(17, 0x28, 0);
}

TEST(mon_inject_text_rejects) {
    mstart();
    CHECK_EQ(run("input inject text \x80"), MON_ERR);
    CHECK_EQ(run("input inject text 12345678901234567890123456789012345678901234567890"), MON_ERR);
    CHECK_EQ(run("input inject text 1234567890123456789012345678901234567890123456789"), MON_ERR);
    CHECK_EQ(run("input inject text 123456789012345678901234567890123456789012345678"), MON_OK);
    CHECK_EQ(run("input inject text ab\\"), MON_ERR);
    CHECK_EQ(run("input inject text a\\qb"), MON_ERR);
    CHECK_EQ(pg.inj_head, 96);
}

TEST(mon_inject_full_writes_nothing) {
    struct vinput_page before;

    mstart();
    pg.inj_head = 250;
    pg.inj_tail = 0;
    before = pg;
    CHECK_EQ(run("input inject text abcd"), MON_ERR);
    CHECK_STR(text, "input: inject full: 8 events, room 6 (head 250 tail 0)\n");
    CHECK_MEM(&pg, &before, sizeof pg);
}

TEST(mon_inject_wraps_ring) {
    mstart();
    pg.inj_head = 255;
    pg.inj_tail = 250;
    CHECK_EQ(run("input inject key 0x04"), MON_OK);
    slot_is(255, 0x04, 1);
    slot_is(256, 0x04, 0);
    CHECK_EQ(pg.inj[255].seq, 256);
    CHECK_EQ(pg.inj[0].seq, 257);
    CHECK_EQ(pg.inj_head, 257);
}

TEST(mon_inject_no_page) {
    start(false);
    CHECK_EQ(run("input inject key 0x04"), MON_ERR);
    CHECK_STR(text, "input: inject: no test input sink (no obhid page, no virtual keyboard)\n"); /* docs/obhid-debug.md 5, routing 3 */
    start(true);
    memset(&pg, 0, sizeof pg);
    CHECK_EQ(run("input inject key 0x04"), MON_ERR);
    CHECK_STR(text, "input: inject: bad page magic 0x0\n");
}

TEST(mon_inject_touch_has_no_vinput_sink) {
    mstart();
    CHECK_EQ(run("input inject touch 1 2"), MON_ERR); /* not the touch grammar */
    CHECK_STR(text, "bad arguments (monitor help)\n");
    CHECK_EQ(run("input inject touch tap 1 2"), MON_ERR); /* touch goes to the obhid page or nowhere (docs/obhid-debug.md 5) */
    CHECK_STR(text, "input: inject touch: no obhid page\n");
    CHECK_EQ(pg.inj_head, 0);
}

TEST(mon_inject_end_to_end) {
    u8 r[8];

    mstart();
    CHECK_EQ(run("input inject chord lshift+f10"), MON_OK);
    CHECK_EQ(vinput_poll(&src, &pg, &kb), 4);
    CHECK(pop(r));
    CHECK_MEM(r, ((u8[8]){0x02, 0, 0, 0, 0, 0, 0, 0}), 8);
    CHECK(pop(r));
    CHECK_MEM(r, ((u8[8]){0x02, 0, 0x43, 0, 0, 0, 0, 0}), 8);
    CHECK(pop(r));
    CHECK_MEM(r, ((u8[8]){0x02, 0, 0, 0, 0, 0, 0, 0}), 8);
    CHECK(pop(r));
    CHECK_MEM(r, ((u8[8]){0}), 8);
    CHECK(!pop(r));
}

TEST(vinput_ascii_and_names) {
    u8 u;
    bool sh;

    CHECK(vinput_ascii_key('a', &u, &sh) && u == 0x04 && !sh);
    CHECK(vinput_ascii_key('Z', &u, &sh) && u == 0x1d && sh);
    CHECK(vinput_ascii_key('0', &u, &sh) && u == 0x27 && !sh);
    CHECK(vinput_ascii_key('9', &u, &sh) && u == 0x26 && !sh);
    CHECK(vinput_ascii_key('!', &u, &sh) && u == 0x1e && sh);
    CHECK(vinput_ascii_key(')', &u, &sh) && u == 0x27 && sh);
    CHECK(vinput_ascii_key(' ', &u, &sh) && u == 0x2c && !sh);
    CHECK(vinput_ascii_key('\n', &u, &sh) && u == 0x28 && !sh);
    CHECK(vinput_ascii_key('\\', &u, &sh) && u == 0x31 && !sh);
    CHECK(vinput_ascii_key('|', &u, &sh) && u == 0x31 && sh);
    CHECK(vinput_ascii_key('?', &u, &sh) && u == 0x38 && sh);
    CHECK(vinput_ascii_key(':', &u, &sh) && u == 0x33 && sh);
    CHECK(vinput_ascii_key('~', &u, &sh) && u == 0x35 && sh);
    CHECK(!vinput_ascii_key('\x7f', &u, &sh));
    CHECK(!vinput_ascii_key('\0', &u, &sh));
    CHECK(vinput_key_name("enter", &u) && u == 0x28);
    CHECK(vinput_key_name("f12", &u) && u == 0x45);
    CHECK(vinput_key_name("up", &u) && u == 0x52);
    CHECK(vinput_key_name("rgui", &u) && u == 0xe7);
    CHECK(vinput_key_name("fn", &u) && u == 0xff);
    CHECK(!vinput_key_name("f13", &u));
    CHECK(!vinput_key_name("", &u));
}
