// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* P:T16, docs/obhid-debug.md v2 sections 1, 2 and 5: the EL2 and monitor side of obhid's debug test input.
 *   - el2_obhid_test_hvc (EL2_HVC_FID_OBHID_TEST 0xC6000003): the registration of obhid's page, its order of checks and its codes;
 *   - `input inject key|chord|text` routing (obhid page, else the vinput ring, else the error line) through obhid_inj_sink and
 *     obhid_inj_put_keys, and `input inject touch tap|click|move|scroll` through obhid_inj_touch_ops and obhid_inj_put_touch;
 *   - the `obhid` read: every line of section 5 as golden strings.
 * The page is a host struct mapped at a fake guest address inside the stage-2 DRAM window; the mailbox is a host struct. */
#include <string.h>
#include "dbg_test.h"
#include "dbg/dbg_mbox.h"
#include "dbg/dbg_mon.h"
#include "dbg/dbg_obhid_inj.h"
#include "dbg/dbg_region.h"
#include "edk2_usbpt.h"
#include "el2_guest_cfg.h"
#include "el2_obhid.h"
#include "el2_stage2.h"
#include "fake_mem.h"
#include "vinput_page.h"

#define PAGE_PA  0x10123456000ULL /* 4 KiB aligned, inside [EL2_S2_DRAM_BASE, EL2_S2_DRAM_END) */
#define VPAGE_PA 0x20030000ULL
#define IMG_BASE 0x10010000000ULL
#define IMG_SIZE 0x01000000ULL
#define HEAP_BASE 0x10030000000ULL /* above the debug region (dbg_region.h DBG_REGION_BASE 0x10023000000) so that the three fixture ranges stay disjoint */
#define HEAP_SIZE 0x10000000ULL

static struct obhid_dbg_page pg __attribute__((aligned(4096)));
static struct vinput_page vpg;
static struct dbg_mbox mbox;
static struct dbg_mon mon;
static char text[0x10000];

/* el2_obhid.c's counter (the claim's clock); nothing here waits on it. */
u64 el2_obhid_clock(void)
{
    return 0;
}

/* text begins with s */
static bool starts(const char *s)
{
    return strncmp(text, s, strlen(s)) == 0;
}

static int run(const char *line)
{
    struct dbg_mon_out o = {text, 0, sizeof text};
    int rc;

    memset(text, 0, sizeof text);
    rc = mon_exec(&mon, line, &o, fake_now);
    text[o.len] = 0;
    return rc;
}

/* A page as obhid's KMDF glue initialises it (magic, version 2, 256 key slots, 128 touch slots), a mailbox with the debug core
 * running and a session attached, the debug config's image and heap, and the vinput page present too (so routing is visible). */
static void reset(void)
{
    static bool mapped;

    if (!mapped) {
        fake_mem_map(PAGE_PA, &pg, sizeof pg);
        fake_mem_map(VPAGE_PA, &vpg, sizeof vpg);
        mapped = true;
    }
    fake_mem_read_hook(NULL, NULL);
    memset(&pg, 0, sizeof pg);
    pg.magic = OBHID_DBG_MAGIC;
    pg.version = OBHID_DBG_VERSION;
    pg.slots = OBHID_DBG_SLOTS;
    pg.tslots = OBHID_DBG_TSLOTS;
    memset(&vpg, 0, sizeof vpg);
    vpg.magic = VINPUT_MAGIC;
    vpg.version = VINPUT_VERSION;
    memset(&mbox, 0, sizeof mbox);
    mbox.dbg_state = DBG_STATE_RUNNING;
    mbox.host_attached = 1;
    mbox.vinput = VPAGE_PA;
    mbox.cfg.image_base = IMG_BASE;
    mbox.cfg.image_size = IMG_SIZE;
    mbox.cfg.heap_base = HEAP_BASE;
    mbox.cfg.heap_size = HEAP_SIZE;
    fake_now = 10000 * 1000;
    fake_now_step = 0;
    mon_init(&mon, &(struct dbg_mon_env){.mbox = &mbox});
}

/* reset, then the page registered as the hypercall registers it */
static void registered(void)
{
    reset();
    CHECK_EQ(el2_obhid_test_hvc(&mbox, PAGE_PA, 4096, 2), 0);
    CHECK_EQ(mbox.obhid_test, PAGE_PA);
}

static s64 reg(u64 x1, u64 x2, u64 x3)
{
    return el2_obhid_test_hvc(&mbox, x1, x2, x3);
}

/* ---- registration (section 2) ---- */

TEST(obhid_test_fid_and_codes) {
    CHECK_EQ(EL2_HVC_FID_OBHID_TEST, 0xC6000003U);
    CHECK_EQ(el2_hvc_classify(0xC6000003, 1), EL2_HVC_OB_OBHID_TEST);
    CHECK_EQ(el2_hvc_classify(0xC6000003, 17), EL2_HVC_OB_OBHID_TEST);
    CHECK_EQ(el2_hvc_classify(0xC6000002, 1), EL2_HVC_OB_OBHID_CLAIM);
    CHECK_EQ(el2_hvc_classify(0xC6000004, 1), EL2_HVC_OB_BOOT_FAIL); /* the firmware's failure report, not an obhid call */
    CHECK_EQ(el2_hvc_classify(0xC6000005, 1), EL2_HVC_OB_WLAN_FW); /* the N1 firmware hand-over, not an obhid call */
    CHECK_EQ(el2_hvc_classify(0xC6000006, 1), EL2_HVC_OB_GPU_TLBI); /* agxkmd GPU TLB invalidate (a development stream) */
    CHECK_EQ(el2_hvc_classify(0xC6000007, 1), EL2_HVC_UNKNOWN);
    CHECK_EQ(el2_hvc_classify(0xC6000009, 1), EL2_HVC_UNKNOWN); /* the GPU clock-floor lease: only an SMC_TELEM image answers */
    CHECK_EQ(OBHID_TEST_INVALID, -2);
    CHECK_EQ(OBHID_TEST_NOT_ATTACHED, -4);
    CHECK_EQ(OBHID_DBG_VERSION, 2);
    CHECK_EQ(OBHID_INJ_REC_TP_LOADED, OPENBOOT_USBPT_MTP_TP_LOADED); /* the `obhid` read's tp_loaded bit is the record's */
    CHECK_EQ(sizeof(struct obhid_dbg_page), 4096);
}

TEST(obhid_test_registers_a_valid_page) {
    reset();
    CHECK_EQ(reg(PAGE_PA, 4096, 2), 0);
    CHECK_EQ(mbox.obhid_test, PAGE_PA);
    /* the first and the last page of the DRAM window are guest DRAM */
    CHECK_EQ(reg(EL2_S2_DRAM_BASE, 4096, 2), 0);
    CHECK_EQ(mbox.obhid_test, EL2_S2_DRAM_BASE);
    CHECK_EQ(reg(EL2_S2_DRAM_END - 4096, 4096, 2), 0);
    CHECK_EQ(mbox.obhid_test, EL2_S2_DRAM_END - 4096);
    /* a second registration replaces the first */
    CHECK_EQ(reg(PAGE_PA, 4096, 2), 0);
    CHECK_EQ(mbox.obhid_test, PAGE_PA);
    /* the debug core only started (no link yet) counts as up */
    mbox.dbg_state = DBG_STATE_STARTED;
    CHECK_EQ(reg(PAGE_PA + 0x1000, 4096, 2), 0);
    CHECK_EQ(mbox.obhid_test, PAGE_PA + 0x1000);
}

TEST(obhid_test_unregister_always_succeeds) {
    registered();
    CHECK_EQ(reg(0, 0, 0), 0);  /* obhid's ReleaseHardware call (obhid_drv.c: x1 0, x2 0, x3 0) */
    CHECK_EQ(mbox.obhid_test, 0);
    CHECK_EQ(reg(0, 0, 0), 0);  /* nothing registered: still 0 */
    registered();
    mbox.host_attached = 0;     /* x1 = 0 comes before the attached check */
    CHECK_EQ(reg(0, 4096, 2), 0);
    CHECK_EQ(mbox.obhid_test, 0);
    registered();
    mbox.dbg_state = DBG_STATE_NONE;
    CHECK_EQ(reg(0, 77, 9), 0); /* and before the size and version checks */
    CHECK_EQ(mbox.obhid_test, 0);
    CHECK_EQ(el2_obhid_test_hvc(NULL, 0, 0, 0), 0); /* no mailbox (debug region not accepted): nothing to clear */
}

TEST(obhid_test_not_attached) {
    reset();
    mbox.host_attached = 0;
    CHECK_EQ(reg(PAGE_PA, 4096, 2), OBHID_TEST_NOT_ATTACHED);
    CHECK_EQ(mbox.obhid_test, 0);
    /* -4 comes before every -2 check */
    CHECK_EQ(reg(PAGE_PA + 8, 4095, 1), OBHID_TEST_NOT_ATTACHED);
    reset();
    mbox.dbg_state = DBG_STATE_NONE;
    CHECK_EQ(reg(PAGE_PA, 4096, 2), OBHID_TEST_NOT_ATTACHED);
    mbox.dbg_state = DBG_STATE_RESTARTING;
    CHECK_EQ(reg(PAGE_PA, 4096, 2), OBHID_TEST_NOT_ATTACHED);
    CHECK_EQ(mbox.obhid_test, 0);
    CHECK_EQ(el2_obhid_test_hvc(NULL, PAGE_PA, 4096, 2), OBHID_TEST_NOT_ATTACHED);
    /* a refused call leaves a registered page registered */
    registered();
    mbox.host_attached = 0;
    CHECK_EQ(reg(PAGE_PA + 0x2000, 4096, 2), OBHID_TEST_NOT_ATTACHED);
    CHECK_EQ(mbox.obhid_test, PAGE_PA);
}

TEST(obhid_test_invalid_parameters) {
    reset();
    CHECK_EQ(reg(PAGE_PA + 8, 4096, 2), OBHID_TEST_INVALID);      /* not 4096-aligned */
    CHECK_EQ(reg(PAGE_PA + 0x800, 4096, 2), OBHID_TEST_INVALID);
    CHECK_EQ(reg(PAGE_PA, 4095, 2), OBHID_TEST_INVALID);          /* size */
    CHECK_EQ(reg(PAGE_PA, 8192, 2), OBHID_TEST_INVALID);
    CHECK_EQ(reg(PAGE_PA, 0, 2), OBHID_TEST_INVALID);
    CHECK_EQ(reg(PAGE_PA, 4096, 1), OBHID_TEST_INVALID);          /* version: 2 only (v1 is refused) */
    CHECK_EQ(reg(PAGE_PA, 4096, 3), OBHID_TEST_INVALID);
    CHECK_EQ(reg(PAGE_PA, 4096, 0x100000002ULL), OBHID_TEST_INVALID); /* all 64 bits of x3 */
    CHECK_EQ(reg(PAGE_PA, 0x100001000ULL, 2), OBHID_TEST_INVALID);    /* all 64 bits of x2 */
    CHECK_EQ(reg(0x80000000ULL, 4096, 2), OBHID_TEST_INVALID);    /* below the DRAM window */
    CHECK_EQ(reg(EL2_S2_DRAM_BASE - 4096, 4096, 2), OBHID_TEST_INVALID);
    CHECK_EQ(reg(EL2_S2_DRAM_END, 4096, 2), OBHID_TEST_INVALID);  /* at and past its end */
    CHECK_EQ(reg(0xFFFFFFFFFFFFF000ULL, 4096, 2), OBHID_TEST_INVALID); /* the end wraps */
    CHECK_EQ(mbox.obhid_test, 0);
}

TEST(obhid_test_refuses_el2_memory) {
    reset();
    /* OpenBoot's image, its heap and the debug region, every page that touches them; the pages just outside are fine */
    CHECK_EQ(reg(IMG_BASE, 4096, 2), OBHID_TEST_INVALID);
    CHECK_EQ(reg(IMG_BASE + IMG_SIZE - 4096, 4096, 2), OBHID_TEST_INVALID);
    CHECK_EQ(reg(HEAP_BASE, 4096, 2), OBHID_TEST_INVALID);
    CHECK_EQ(reg(HEAP_BASE + HEAP_SIZE / 2, 4096, 2), OBHID_TEST_INVALID);
    CHECK_EQ(reg(HEAP_BASE + HEAP_SIZE - 4096, 4096, 2), OBHID_TEST_INVALID);
    CHECK_EQ(reg(DBG_REGION_BASE, 4096, 2), OBHID_TEST_INVALID);
    CHECK_EQ(reg(DBG_REGION_BASE + DBG_REGION_SIZE - 4096, 4096, 2), OBHID_TEST_INVALID);
    CHECK_EQ(mbox.obhid_test, 0);
    CHECK_EQ(reg(IMG_BASE - 4096, 4096, 2), 0);
    CHECK_EQ(reg(IMG_BASE + IMG_SIZE, 4096, 2), 0);
    CHECK_EQ(reg(HEAP_BASE - 4096, 4096, 2), 0);
    CHECK_EQ(reg(HEAP_BASE + HEAP_SIZE, 4096, 2), 0);
    CHECK_EQ(reg(DBG_REGION_BASE - 4096, 4096, 2), 0);
    CHECK_EQ(reg(DBG_REGION_BASE + DBG_REGION_SIZE, 4096, 2), 0);
    /* an image range that is not page aligned still covers the page it starts in */
    mbox.cfg.image_base = PAGE_PA + 0xff8;
    mbox.cfg.image_size = 8;
    CHECK_EQ(reg(PAGE_PA, 4096, 2), OBHID_TEST_INVALID);
    /* a range whose end wraps past the top of the address space still refuses every page above its base */
    mbox.cfg.heap_size = ~0ULL - HEAP_BASE + 0x2000;
    CHECK_EQ(reg(HEAP_BASE + HEAP_SIZE, 4096, 2), OBHID_TEST_INVALID);
    CHECK_EQ(reg(HEAP_BASE - 4096, 4096, 2), 0);
    mbox.cfg.heap_size = HEAP_SIZE;
    /* an empty range refuses nothing */
    mbox.cfg.image_size = 0;
    CHECK_EQ(reg(PAGE_PA, 4096, 2), 0);
}

/* ---- key routing (section 5, routing 1-3) ---- */

static void ev_is(u32 idx, u8 usage, u8 down)
{
    CHECK_EQ(pg.ev[idx % OBHID_DBG_SLOTS].usage, usage);
    CHECK_EQ(pg.ev[idx % OBHID_DBG_SLOTS].down, down);
    CHECK_EQ(pg.ev[idx % OBHID_DBG_SLOTS].zero, 0);
}

TEST(mon_inject_keys_go_to_obhid_when_registered) {
    struct vinput_page vbefore;

    registered();
    vbefore = vpg;
    CHECK_EQ(run("input inject key 0x04"), MON_OK);
    CHECK_STR(text, "input: inject 2 events queued (head 2)\n");
    ev_is(0, 0x04, 1);
    ev_is(1, 0x04, 0);
    CHECK_EQ(pg.ev_head, 2);
    CHECK_EQ(pg.ev_tail, 0);
    CHECK_EQ(pg.tev_head, 0);
    CHECK_MEM(&vpg, &vbefore, sizeof vpg); /* the vinput ring is not the sink while obhid is registered */
    CHECK_EQ(run("input inject chord lshift+f10"), MON_OK);
    CHECK_STR(text, "input: inject 4 events queued (head 6)\n");
    ev_is(2, 0xE1, 1);
    ev_is(3, 0x43, 1);
    ev_is(4, 0x43, 0);
    ev_is(5, 0xE1, 0);
    CHECK_EQ(run("input inject chord fn+left"), MON_OK); /* fn = usage 0xFF, the Fn layer of obhid (C8) */
    ev_is(6, 0xFF, 1);
    ev_is(7, 0x50, 1);
    ev_is(8, 0x50, 0);
    ev_is(9, 0xFF, 0);
    CHECK_EQ(run("input inject key f10 down"), MON_OK);
    CHECK_STR(text, "input: inject 1 events queued (head 11)\n");
    ev_is(10, 0x43, 1);
    CHECK_EQ(run("input inject text Echo hi\\n"), MON_OK);
    CHECK_STR(text, "input: inject 18 events queued (head 29)\n");
    ev_is(11, 0xE1, 1);
    ev_is(12, 0x08, 1);
    ev_is(13, 0x08, 0);
    ev_is(14, 0xE1, 0);
    ev_is(27, 0x28, 1);
    ev_is(28, 0x28, 0);
    CHECK_MEM(&vpg, &vbefore, sizeof vpg);
}

TEST(mon_inject_keys_wrap_the_obhid_ring) {
    registered();
    pg.ev_head = 255;
    pg.ev_tail = 250;
    CHECK_EQ(run("input inject key 0x04"), MON_OK);
    CHECK_STR(text, "input: inject 2 events queued (head 257)\n");
    ev_is(255, 0x04, 1);
    ev_is(256, 0x04, 0);
    CHECK_EQ(pg.ev[0].usage, 0x04);
}

TEST(mon_inject_keys_full_writes_nothing) {
    struct obhid_dbg_page before;

    registered();
    pg.ev_head = 250;
    before = pg;
    CHECK_EQ(run("input inject text abcd"), MON_ERR);
    CHECK_STR(text, "input: inject full: 8 events, room 6 (head 250 tail 0)\n");
    CHECK_MEM(&pg, &before, sizeof pg);
    /* a 48-character text (192 events with Shift) fits an empty ring */
    pg.ev_head = pg.ev_tail = 1000;
    CHECK_EQ(run("input inject text ABCDEFGHIJKLMNOPQRSTUVWXYZABCDEFGHIJKLMNOPQRSTUV"), MON_OK);
    CHECK_STR(text, "input: inject 192 events queued (head 1192)\n");
    ev_is(1000, 0xE1, 1);
    ev_is(1190, 0x19, 0); /* 'V' up */
    ev_is(1191, 0xE1, 0); /* the 192nd event, Shift up, is written too */
}

TEST(mon_inject_keys_fall_back_to_vinput) {
    struct obhid_dbg_page before;

    reset(); /* not registered: the vinput ring, as before obhid */
    before = pg;
    CHECK_EQ(run("input inject key 0x04"), MON_OK);
    CHECK_STR(text, "input: inject 2 events queued (head 2)\n");
    CHECK_EQ(vpg.inj_head, 2);
    CHECK_EQ(vpg.inj[0].code, 0x04);
    CHECK_EQ(vpg.inj[0].down, 1);
    CHECK_EQ(vpg.inj[1].down, 0);
    CHECK_MEM(&pg, &before, sizeof pg);
    registered(); /* registered, but the session detached: host_attached 0 is not the obhid sink */
    mbox.host_attached = 0;
    before = pg;
    CHECK_EQ(run("input inject key 0x05"), MON_OK);
    CHECK_EQ(vpg.inj_head, 2);
    CHECK_EQ(vpg.inj[0].code, 0x05);
    CHECK_MEM(&pg, &before, sizeof pg);
}

TEST(mon_inject_no_sink_writes_nothing) {
    struct obhid_dbg_page before;
    struct vinput_page vbefore;

    reset();
    mbox.vinput = 0;
    before = pg;
    vbefore = vpg;
    CHECK_EQ(run("input inject key 0x04"), MON_ERR);
    CHECK_STR(text, "input: inject: no test input sink (no obhid page, no virtual keyboard)\n");
    registered();
    mbox.vinput = 0;
    mbox.host_attached = 0; /* no session attached: the error line, nothing written */
    before = pg;
    CHECK_EQ(run("input inject text abc"), MON_ERR);
    CHECK_STR(text, "input: inject: no test input sink (no obhid page, no virtual keyboard)\n");
    CHECK_MEM(&pg, &before, sizeof pg);
    CHECK_MEM(&vpg, &vbefore, sizeof vpg);
    /* bad arguments are reported before the sink */
    CHECK_EQ(run("input inject key zz"), MON_ERR);
    CHECK_STR(text, "bad arguments (monitor help)\n");
}

TEST(mon_inject_obhid_page_errors) {
    struct vinput_page vbefore;

    registered();
    vbefore = vpg;
    pg.magic = 0x1234; /* a bad magic on the registered page is an error, never the vinput fallback */
    CHECK_EQ(run("input inject key 0x04"), MON_ERR);
    CHECK_STR(text, "input: inject: bad page magic 0x1234\n");
    CHECK_EQ(pg.ev_head, 0);
    pg.magic = OBHID_DBG_MAGIC;
    pg.version = 1;
    CHECK_EQ(run("input inject key 0x04"), MON_ERR);
    CHECK_STR(text, "input: inject: bad page version 1\n");
    CHECK_EQ(pg.ev_head, 0);
    CHECK_EQ(pg.ev[0].usage, 0);
    CHECK_MEM(&vpg, &vbefore, sizeof vpg);
    /* a registered address that faults (nothing mapped there): the fault line, nothing written */
    pg.version = OBHID_DBG_VERSION;
    mbox.obhid_test = PAGE_PA + 0x10000;
    CHECK_EQ(run("input inject key 0x04"), MON_ERR);
    CHECK(starts("fault ESR 0x"));
    CHECK_EQ(run("input inject touch tap 1 2"), MON_ERR);
    CHECK(starts("fault ESR 0x"));
    CHECK_EQ(pg.ev_head, 0);
    CHECK_EQ(pg.tev_head, 0);
}

/* ---- touch (section 5, D§6.6) ---- */

static void tev_is(u32 idx, u8 op, u8 slot, u16 x, u16 y, u8 flags)
{
    const struct obhid_dbg_tev *t = &pg.tev[idx % OBHID_DBG_TSLOTS];

    CHECK_EQ(t->op, op);
    CHECK_EQ(t->slot, slot);
    CHECK_EQ(t->x, x);
    CHECK_EQ(t->y, y);
    CHECK_EQ(t->flags, flags);
    CHECK_EQ(t->zero, 0);
}

TEST(mon_inject_touch_tap_and_click) {
    registered();
    CHECK_EQ(run("input inject touch tap 4000 4000"), MON_OK);
    CHECK_STR(text, "input: inject touch 4 ops queued (head 4)\n");
    tev_is(0, OBHID_TEV_MOVE, 0, 4000, 4000, 0);
    tev_is(1, OBHID_TEV_FRAME, 0, 0, 0, 0);
    tev_is(2, OBHID_TEV_UP, 0, 0, 0, 0);
    tev_is(3, OBHID_TEV_FRAME, 0, 0, 0, 0);
    CHECK_EQ(pg.tev_head, 4);
    CHECK_EQ(pg.ev_head, 0); /* the key ring is not touched */
    CHECK_EQ(run("input inject touch click 7000 4000"), MON_OK);
    CHECK_STR(text, "input: inject touch 8 ops queued (head 12)\n");
    tev_is(4, OBHID_TEV_MOVE, 0, 7000, 4000, 0);
    tev_is(6, OBHID_TEV_BUTTON, 0, 0, 0, 1);
    tev_is(8, OBHID_TEV_BUTTON, 0, 0, 0, 0);
    tev_is(10, OBHID_TEV_UP, 0, 0, 0, 0);
}

TEST(mon_inject_touch_move_and_scroll) {
    registered();
    CHECK_EQ(run("input inject touch move 4000 4000 9000 6000"), MON_OK);
    CHECK_STR(text, "input: inject touch 20 ops queued (head 20)\n");
    tev_is(0, OBHID_TEV_MOVE, 0, 4000, 4000, 0);
    tev_is(2, OBHID_TEV_MOVE, 0, 4625, 4250, 0);
    tev_is(16, OBHID_TEV_MOVE, 0, 9000, 6000, 0);
    tev_is(18, OBHID_TEV_UP, 0, 0, 0, 0);
    pg.tev_head = pg.tev_tail = 0;
    CHECK_EQ(run("input inject touch scroll 7000 4000 -2000 32"), MON_OK); /* the largest command: 102 ops */
    CHECK_STR(text, "input: inject touch 102 ops queued (head 102)\n");
    tev_is(0, OBHID_TEV_MOVE, 0, 6700, 4000, 0);
    tev_is(1, OBHID_TEV_MOVE, 1, 7300, 4000, 0);
    tev_is(99, OBHID_TEV_UP, 0, 0, 0, 0);
    tev_is(100, OBHID_TEV_UP, 1, 0, 0, 0);
    tev_is(101, OBHID_TEV_FRAME, 0, 0, 0, 0);
}

TEST(mon_inject_touch_wraps_and_fills) {
    struct obhid_dbg_page before;

    registered();
    pg.tev_head = 127;
    pg.tev_tail = 126;
    CHECK_EQ(run("input inject touch tap 1 2"), MON_OK);
    CHECK_STR(text, "input: inject touch 4 ops queued (head 131)\n");
    tev_is(127, OBHID_TEV_MOVE, 0, 1, 2, 0);
    tev_is(128, OBHID_TEV_FRAME, 0, 0, 0, 0);
    CHECK_EQ(pg.tev[0].op, OBHID_TEV_FRAME);
    CHECK_EQ(pg.tev[2].op, OBHID_TEV_FRAME);
    pg.tev_head = 126;
    pg.tev_tail = 0;
    before = pg;
    CHECK_EQ(run("input inject touch tap 1 2"), MON_ERR);
    CHECK_STR(text, "input: inject touch full: 4 ops, room 2 (head 126 tail 0)\n");
    CHECK_MEM(&pg, &before, sizeof pg);
}

TEST(mon_inject_touch_errors) {
    struct obhid_dbg_page before;
    struct vinput_page vbefore;

    reset(); /* no obhid page: touch has no vinput fallback */
    vbefore = vpg;
    CHECK_EQ(run("input inject touch tap 4000 4000"), MON_ERR);
    CHECK_STR(text, "input: inject touch: no obhid page\n");
    CHECK_MEM(&vpg, &vbefore, sizeof vpg);
    registered();
    mbox.host_attached = 0;
    CHECK_EQ(run("input inject touch tap 4000 4000"), MON_ERR);
    CHECK_STR(text, "input: inject touch: no obhid page\n");
    CHECK_EQ(pg.tev_head, 0);
    registered();
    pg.version = 1;
    CHECK_EQ(run("input inject touch tap 4000 4000"), MON_ERR);
    CHECK_STR(text, "input: inject touch: bad page version 1\n");
    pg.version = OBHID_DBG_VERSION;
    pg.magic = 0;
    CHECK_EQ(run("input inject touch tap 4000 4000"), MON_ERR);
    CHECK_STR(text, "input: inject: bad page magic 0x0\n");
    pg.magic = OBHID_DBG_MAGIC;
    before = pg;
    /* the grammar refuses before anything is read or written */
    CHECK_EQ(run("input inject touch"), MON_ERR);
    CHECK_STR(text, "bad arguments (monitor help)\n");
    CHECK_EQ(run("input inject touch tap 15381 1"), MON_ERR);
    CHECK_STR(text, "bad arguments (monitor help)\n");
    CHECK_EQ(run("input inject touch tap 1 9427"), MON_ERR);
    CHECK_EQ(run("input inject touch wiggle 1 2"), MON_ERR);
    CHECK_EQ(run("input inject touch move 1 2 3 4 33"), MON_ERR);
    CHECK_EQ(run("input inject touch tap 1 2 3"), MON_ERR);
    CHECK_MEM(&pg, &before, sizeof pg);
    reset(); /* bad arguments come before the sink check too */
    CHECK_EQ(run("input inject touch tap 1"), MON_ERR);
    CHECK_STR(text, "bad arguments (monitor help)\n");
}

/* ---- the `obhid` read (section 5) ---- */

/* A page as a started obhid fills it (C12): every value distinct, so a line that prints the wrong field fails. */
static void fill(void)
{
    struct obhid_diag d = {
        .start_status = 1, .claim_rc = 0, .rec_flags = 3, .collections = 3, .rx_frames = 101, .rx_desync = 102,
        .rx_badcsum = 103, .rx_max = 104, .resync_words = 105, .mbox_rx = 106, .mbox_echo = 107, .mbox_ignored = 108,
        .rep_kbd = 109, .rep_touch = 110, .rep_other = 111, .if0_msgs = 112, .if0_f0 = 113, .submitted = 114, .dropped = 115,
        .out_reports = 116, .feat_get = 117, .feat_set = 118, .input_mode = 3, .last_error = 0, .polls = 120, .irqs = 0,
        .inj_events = 38, .inj_touch = 10,
    };

    registered();
    pg.rec_flags = 0x3; /* KBD_READY | TP_LOADED */
    pg.collections = 0x3;
    pg.claim_rc = 0;
    pg.start_status = 1;
    pg.start_valid = 1;
    pg.ev_head = 40;
    pg.ev_tail = 38;
    pg.tev_head = 20;
    pg.tev_tail = 20;
    pg.diag_seq = 4;
    pg.mbox_rx = 11;
    pg.rx_frames = 12;
    pg.rx_desync = 13;
    pg.received = 14;
    pg.submitted = 15;
    pg.dropped = 16;
    pg.last_error = 0xC0000010u;
    pg.inj_events = 38;
    pg.inj_touch = 10;
    pg.inj_bad = 2;
    memcpy(pg.diag, &d, sizeof d);
    pg.probe.d0_entries = 2;
    pg.probe.d0_first_prev = 5;
    pg.probe.d0_last_prev = 3;
    pg.probe.d0_exits = 1;
    pg.probe.d0_last_target = 4;
    pg.probe.io_n = 2;
    pg.probe.io[0] = (struct obhid_dbg_io){0x000b0013u, 0, 4096, 0x0409000eu, 0, 0, 0x7FFFFFFF, 0};
    pg.probe.io[1] = (struct obhid_dbg_io){0x000b01a2u, 0, 64, 0, 64, 3, -1, 0};
}

#define L_START "obhid: start 0x00000001 claim 0 tp_loaded 1 collections 0x3\n"
#define L_COUNT "obhid: counters mbox_rx 11 rx_frames 12 rx_desync 13 received 14 submitted 15 dropped 16 last_error 0xc0000010\n"
#define L_INJ   "obhid: inject head 40 tail 38 events 38 touch_frames 10 bad 2\n"
#define L_TINJ  "obhid: inject touch head 20 tail 20\n"
#define L_DIAG  "obhid: diag rep_kbd 109 rep_touch 110 rep_other 111 if0_msgs 112 if0_f0 113 rx_max 104 rx_badcsum 103 " \
                "resync_words 105 mbox_echo 107 mbox_ignored 108 out_reports 116 feat_get 117 feat_set 118 input_mode 3 polls 120 irqs 0\n"
#define L_D0    "obhid: probe d0 entries 2 first_prev 5 last_prev 3 exits 1 last_target 4\n"
#define L_IO0   "obhid: probe io ioctl 0x000b0013 inlen 0 outlen 4096 t3 0x0409000e rlen 0 rid 0 rbuf_delta 2147483647\n"
#define L_IO1   "obhid: probe io ioctl 0x000b01a2 inlen 0 outlen 64 t3 0x00000000 rlen 64 rid 3 rbuf_delta -1\n"

TEST(mon_obhid_every_line) {
    struct obhid_dbg_page before;

    fill();
    before = pg;
    CHECK_EQ(run("obhid"), MON_OK);
    CHECK_STR(text, L_START L_COUNT L_INJ L_TINJ L_DIAG L_D0 L_IO0 L_IO1);
    CHECK_MEM(&pg, &before, sizeof pg); /* a read: nothing on the page changes */
    CHECK_EQ(mbox.obhid_test, PAGE_PA);
}

TEST(mon_obhid_tp_loaded_is_rec_flags_bit1) {
    fill();
    pg.rec_flags = 0x2;
    CHECK_EQ(run("obhid"), MON_OK);
    CHECK(starts("obhid: start 0x00000001 claim 0 tp_loaded 1 collections 0x3\n"));
    pg.rec_flags = 0x0;
    CHECK_EQ(run("obhid"), MON_OK);
    CHECK(starts("obhid: start 0x00000001 claim 0 tp_loaded 0 collections 0x3\n"));
    pg.rec_flags = 0x5; /* KBD_READY | DEBUG_LINK, no TP_LOADED */
    CHECK_EQ(run("obhid"), MON_OK);
    CHECK(starts("obhid: start 0x00000001 claim 0 tp_loaded 0 collections 0x3\n"));
    pg.start_status = 3; /* claim failed: the status and a signed claim code */
    pg.claim_rc = -3;
    pg.collections = 0x7;
    CHECK_EQ(run("obhid"), MON_OK);
    CHECK(starts("obhid: start 0x00000003 claim -3 tp_loaded 0 collections 0x7\n"));
}

TEST(mon_obhid_not_registered_bad_magic_pending) {
    reset();
    CHECK_EQ(run("obhid"), MON_OK);
    CHECK_STR(text, "obhid: not registered\n");
    fill();
    pg.magic = 0x1234;
    CHECK_EQ(run("obhid"), MON_ERR);
    CHECK_STR(text, "obhid: bad magic 0x1234\n");
    fill();
    pg.start_valid = 0;
    CHECK_EQ(run("obhid"), MON_OK);
    CHECK_STR(text, "obhid: start pending\n");
    fill();
    mbox.obhid_test = PAGE_PA + 0x10000; /* nothing mapped there */
    CHECK_EQ(run("obhid"), MON_ERR);
    CHECK(starts("fault ESR 0x"));
    CHECK_EQ(run("obhid now"), MON_ERR);
    CHECK_STR(text, "bad arguments (monitor help)\n");
}

TEST(mon_obhid_probe_lines_bounded) {
    fill();
    pg.probe.io_n = 0;
    CHECK_EQ(run("obhid"), MON_OK);
    CHECK_STR(text, L_START L_COUNT L_INJ L_TINJ L_DIAG L_D0);
    pg.probe.io_n = 99; /* a value past the table: the 14 records it holds, no more */
    CHECK_EQ(run("obhid"), MON_OK);
    {
        u32 n = 0;

        for (const char *p = text; (p = strstr(p, "obhid: probe io ")); p++)
            n++;
        CHECK_EQ(n, OBHID_DBG_PROBE_IO);
    }
    pg.probe.d0_first_prev = 0xFFFFFFFFu; /* no D0Entry yet */
    pg.probe.io_n = 0;
    CHECK_EQ(run("obhid"), MON_OK);
    CHECK(strstr(text, "obhid: probe d0 entries 2 first_prev 4294967295 last_prev 3 exits 1 last_target 4\n") != NULL);
}

/* The writer racing the reader: every read of diag_seq sees a new value (busy), or only the first attempt does (settles). */
static u32 seq_reads, seq_busy_until;

static void seq_hook(u64 addr, u64 len, void *ctx)
{
    (void)ctx;
    if (addr == PAGE_PA + offsetof(struct obhid_dbg_page, diag_seq) && len == 4 && seq_reads++ < seq_busy_until)
        pg.diag_seq++;
}

TEST(mon_obhid_counters_busy) {
    fill();
    seq_reads = 0;
    seq_busy_until = ~0u;
    fake_mem_read_hook(seq_hook, NULL);
    CHECK_EQ(run("obhid"), MON_ERR);
    fake_mem_read_hook(NULL, NULL);
    CHECK_STR(text, L_START "obhid: counters busy (page changing)\n");
    CHECK_EQ(seq_reads, 6); /* 3 attempts, diag_seq read before and after each copy */
}

/* A writer that finishes a whole update between the two reads (diag_seq +2, even both times): the copy may mix two updates. */
static void seq_hook2(u64 addr, u64 len, void *ctx)
{
    (void)ctx;
    if (addr == PAGE_PA + offsetof(struct obhid_dbg_page, diag_seq) && len == 4) {
        seq_reads++;
        pg.diag_seq += 2;
    }
}

TEST(mon_obhid_counters_even_but_changed) {
    fill();
    seq_reads = 0;
    fake_mem_read_hook(seq_hook2, NULL);
    CHECK_EQ(run("obhid"), MON_ERR);
    fake_mem_read_hook(NULL, NULL);
    CHECK_STR(text, L_START "obhid: counters busy (page changing)\n");
    CHECK_EQ(seq_reads, 6);
}

TEST(mon_obhid_counters_settle) {
    fill();
    seq_reads = 0;
    seq_busy_until = 1; /* the first read sees 5 (odd: an update in progress), the rest a still 5 */
    fake_mem_read_hook(seq_hook, NULL);
    CHECK_EQ(run("obhid"), MON_ERR);
    fake_mem_read_hook(NULL, NULL);
    CHECK_STR(text, L_START "obhid: counters busy (page changing)\n"); /* odd forever: never accepted */
    fill();
    seq_reads = 0;
    seq_busy_until = 2; /* attempt 1 sees 5 then 6, attempt 2 sees 6 and 6 */
    fake_mem_read_hook(seq_hook, NULL);
    CHECK_EQ(run("obhid"), MON_OK);
    fake_mem_read_hook(NULL, NULL);
    CHECK_STR(text, L_START L_COUNT L_INJ L_TINJ L_DIAG L_D0 L_IO0 L_IO1);
    CHECK_EQ(seq_reads, 4);
}

/* ---- end to end: the hypercall registers the page, the monitor writes into it ---- */

TEST(obhid_register_then_inject_then_unregister) {
    reset();
    CHECK_EQ(run("obhid"), MON_OK);
    CHECK_STR(text, "obhid: not registered\n");
    CHECK_EQ(el2_obhid_test_hvc(&mbox, PAGE_PA, sizeof pg, OBHID_DBG_VERSION), 0);
    CHECK_EQ(run("input inject key 0x04"), MON_OK);
    CHECK_STR(text, "input: inject 2 events queued (head 2)\n");
    CHECK_EQ(vpg.inj_head, 0);
    CHECK_EQ(run("input inject touch tap 100 200"), MON_OK);
    CHECK_EQ(pg.tev_head, 4);
    CHECK_EQ(run("obhid"), MON_OK);
    CHECK_STR(text, "obhid: start pending\n");
    CHECK_EQ(el2_obhid_test_hvc(&mbox, 0, 0, 0), 0);
    CHECK_EQ(run("input inject key 0x04"), MON_OK); /* unregistered: back to the vinput ring while it exists */
    CHECK_EQ(vpg.inj_head, 2);
    CHECK_EQ(pg.ev_head, 2);
    CHECK_EQ(run("input inject touch tap 100 200"), MON_ERR);
    CHECK_STR(text, "input: inject touch: no obhid page\n");
}
