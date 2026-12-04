// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dbg_mon.c and the RSP's qRcmd path and running view (spec 5.8, DC-12, DC-14). The stub is driven
 * through rsp_feed, rsp_tick and rsp_drain like the transport does; the test plays the main core by
 * answering the mailbox. */
#include <stdio.h>
#include <string.h>
#include "dbg_test.h"
#include "el2_guest_cfg.h"
#include "el2_status.h"
#include "el2_vcpu.h"
#include "el2_vcpu_regs.h"
#include "el2_vcpu_sum.h"
#include "el2_vgic.h"
#include "fake_dwc3.h"
#include "fake_mem.h"
#include "dbg/dbg_mon.h"
#include "dbg/dbg_mbox.h"
#include "dbg/dbg_region.h"
#include "dbg/dbg_rsp.h"
#include "dbg/dbg_util.h"
#include "fd_embed.h"
#include "log_verbose.h"
#include "nvme_gpt.h"
#include "nvme_s1.h"
#include "tso_h2a.h"
#include "vinput_page.h"
#include "wdt_recipe.h"
#include "xnuboot.h"

#define MS        1000 /* fake_now ticks per millisecond */
#define RING_BASE 0x10023500000ULL
#define MEM_BASE  0x20000000ULL /* rd and wr land here */
#define EL2_BASE  0x20002000ULL
#define EL2ST_BASE 0x20004000ULL /* the el2 command reads a struct el2_status here */
#define WDT_BASE  0x30000000ULL /* bank 0; bank 3 is 0x100 on */

static lifeline_log_t ring;
static struct dbg_mbox mbox;
static struct dbg_stall stall;
static struct dbg_dwc3 usb;
static struct dbg_link kis;
static struct dbg_console con;
static u32 crashes, redisarm;
static struct dbg_mon mon;
static struct dbg_rsp r;
static u8 rxbuf[0x10000], txbuf[0x20000];
static u8 membuf[0x2000], el2buf[0x100];
static struct el2_status el2st, el2st_vcpu1;
#define EL2ST1_BASE 0x20100000ULL /* a second vCPU's status page */
#define EL2SUM_BASE 0x20200000ULL /* the el2cpus rows */
static struct el2_vcpu_sum sums[2];
#define EL2REGS_BASE 0x20300000ULL /* the el2regs blocks */
static struct el2_vcpu_regs regs_rows[2];
#define NVME_ST_BASE 0x20400000ULL /* the nvme command reads a struct nvme_status here */
static struct nvme_status nvst;
static char nvring[256];
#define NVME_RAW_BASE 0x20500000ULL /* the struct gpt_raw copy nvst.gpt_raw points at */
#define NVME_REH_RING_BASE 0x20600000ULL /* the rehearsal's text ring nvst.med.reh.ring points at */
static struct gpt_raw nvraw;
#define FD_ST_BASE 0x20800000ULL /* the fd command reads a struct fd_embed_state here */
static struct fd_embed_state fdst;
static u8 dma[DBG_DMA_SIZE] __attribute__((aligned(0x4000)));
#define VPAGE_BASE 0x20700000ULL /* the vinput page `ms` and `wait` read the keyboard milestone from */
static struct vinput_page vpage;
#define LV_BASE 0x20900000ULL /* the verbose mask word `log verbose` reads and writes (mbox.log_verbose points here) */
static u32 lv_word;

#define FB_BASE   0x40000000ULL /* the fbshot tests' framebuffer: 36 x 18 pixels, 160 bytes a row */
#define FB_STRIDE 160
#define SHOT_ADDR (DBG_REGION_BASE + DBG_FBSHOT_OFF)
static u32 fbuf[FB_STRIDE / 4 * 18];
#define SHADOW_BASE 0x40010000ULL /* the shadow tests' framebuffer: 4 x 4 pixels, packed */
static u32 shadowbuf[4 * 4];
static u8 shotbuf[0x1000];

static u32 wdt_reg[0x80];
static struct {
    u64 off;
    u32 val;
} wdt_writes[16];
static int nwdt_writes;

static u32 wdt_rd(u64 off)
{
    return wdt_reg[off / 4];
}

static void wdt_wr(u64 off, u32 v)
{
    wdt_writes[nwdt_writes].off = off;
    wdt_writes[nwdt_writes++].val = v;
    wdt_reg[off / 4] = v;
}

static char out[0x40000], reply[0x40000], text[0x40000], final[256];
static u32 outlen;

static void start(void)
{
    static bool mapped;

    if (!mapped) {
        fake_mem_map(RING_BASE, &ring, sizeof ring);
        fake_mem_map(MEM_BASE, membuf, sizeof membuf);
        fake_mem_map(EL2_BASE, el2buf, sizeof el2buf);
        fake_mem_map(EL2ST_BASE, &el2st, sizeof el2st);
        fake_mem_map(EL2ST1_BASE, &el2st_vcpu1, sizeof el2st_vcpu1);
        fake_mem_map(EL2SUM_BASE, sums, sizeof sums);
        fake_mem_map(EL2REGS_BASE, regs_rows, sizeof regs_rows);
        fake_mem_map(NVME_ST_BASE, &nvst, sizeof nvst);
        fake_mem_map(LV_BASE, &lv_word, sizeof lv_word);
        fake_mem_map(NVME_RAW_BASE, &nvraw, sizeof nvraw);
        fake_mem_map(FD_ST_BASE, &fdst, sizeof fdst);
        fake_mem_map(NVME_REH_RING_BASE, nvring, sizeof nvring);
        fake_mem_map(VPAGE_BASE, &vpage, sizeof vpage);
        fake_mem_mmio(WDT_BASE, sizeof wdt_reg, wdt_rd, wdt_wr);
        fake_mem_map(FB_BASE, fbuf, sizeof fbuf);
        fake_mem_map(SHADOW_BASE, shadowbuf, sizeof shadowbuf);
        mapped = true;
    }
    memset(&ring, 0, sizeof ring);
    ring.magic = LIFELINE_LOG_MAGIC;
    memset(&mbox, 0, sizeof mbox);
    memset(&usb, 0, sizeof usb);
    memset(&kis, 0, sizeof kis);
    kis.nchan = 2;
    for (u32 c = 0; c < 2; c++)
        kis.chan[c].wspace = DBG_CHAN_WSPACE_DEFAULT;
    memset(&con, 0, sizeof con);
    memset(wdt_reg, 0, sizeof wdt_reg);
    memset(membuf, 0, sizeof membuf);
    crashes = redisarm = 0;
    nwdt_writes = 0;
    stall = (struct dbg_stall){.hb_changed_at = fake_now};
    mbox.main_stage = DBG_STAGE_MAINLOOP;
    mbox.cfg.dram[0] = (struct dbg_dram_range){RING_BASE, 0x10000};
    mbox.cfg.dram[1] = (struct dbg_dram_range){MEM_BASE, sizeof membuf};
    mbox.cfg.n_dram = 2;
    mbox.cfg.wdt_version = 3;
    mbox.cfg.wdt_bank0 = WDT_BASE;
    mbox.cfg.wdt_bank3 = WDT_BASE + 0x100;
    el2buf[1] = 0x11;
    fake_mem_set_serror(false);
    fake_mem_civac_clear();
    fake_mem_cvac_clear();
    fake_mem_ivau_clear();
    outlen = 0;
    mon_init(&mon, &(struct dbg_mon_env){.mbox = &mbox,
                                         .usb = &usb,
                                         .link = &kis,
                                         .con = &con,
                                         .stall = &stall,
                                         .ring = &ring,
                                         .crashes = &crashes,
                                         .wdt_redisarm = &redisarm,
                                         .mbox_timeout_ms = 5000,
                                         .shot = shotbuf,
                                         .shot_addr = SHOT_ADDR,
                                         .shot_size = sizeof shotbuf});
    rsp_init(&r, rxbuf, sizeof rxbuf, txbuf, sizeof txbuf,
             &(struct dbg_rsp_env){.mbox = &mbox,
                                   .cfg = &mbox.cfg,
                                   .ring = &ring,
                                   .mon = &mon,
                                   .o_pkt_max = 1024});
}

static u32 pump(void)
{
    u32 n;

    rsp_tick(&r, fake_now);
    n = rsp_drain(&r, (u8 *)out + outlen, sizeof out - 1 - outlen);
    outlen += n;
    return n;
}

static void feedn(const u8 *p, u32 n)
{
    u32 off = 0;

    while (off < n) {
        off += rsp_feed(&r, p + off, n - off, fake_now);
        if (off < n)
            pump();
    }
}

static void feed(const char *s)
{
    feedn((const u8 *)s, strlen(s));
}

/* Everything the stub sent since the last drain(). */
static const char *drain(void)
{
    while (pump())
        ;
    out[outlen] = 0;
    memcpy(reply, out, outlen + 1);
    outlen = 0;
    return reply;
}

static void tick(u32 ms)
{
    fake_now += (u64)ms * MS;
    pump();
}

static u8 pkt[0x1000];

static void send(const char *body)
{
    u8 sum = 0;
    u32 n = strlen(body);

    pkt[0] = '$';
    for (u32 i = 0; i < n; i++)
        sum += pkt[1 + i] = body[i];
    feedn(pkt, 1 + n + sprintf((char *)pkt + 1 + n, "#%02x", sum));
}

static const char *req(const char *body)
{
    send(body);
    return drain();
}

/* The payload of the last packet in a raw stream. */
static const char *lastpay(const char *raw)
{
    static char pay[0x40000];
    const char *p = strrchr(raw, '$'), *end = strrchr(raw, '#');

    pay[0] = 0;
    if (p && end > p) {
        memcpy(pay, p + 1, end - p - 1);
        pay[end - p - 1] = 0;
    }
    return pay;
}

static int hexval(char c)
{
    return c <= '9' ? c - '0' : c - 'a' + 10;
}

/* The text of the O packets in a raw stream, decoded; the last packet's payload goes to final. */
static const char *collect(const char *raw)
{
    u32 n = 0;

    for (const char *p = strchr(raw, '$'); p; p = strchr(p + 1, '$')) {
        if (p[1] != 'O' || p[2] == 'K')
            continue;
        for (const char *h = p + 2; *h != '#'; h += 2)
            text[n++] = hexval(h[0]) << 4 | hexval(h[1]);
    }
    text[n] = 0;
    snprintf(final, sizeof final, "%s", lastpay(raw));
    return text;
}

static bool last_is(const char *s)
{
    return !strcmp(final, s);
}

static u32 count_o_packets(const char *raw)
{
    u32 n = 0;

    for (const char *p = strchr(raw, '$'); p; p = strchr(p + 1, '$'))
        n += p[1] == 'O' && p[2] != 'K';
    return n;
}

static void qrcmd_send(const char *cmd)
{
    char body[512] = "qRcmd,";
    u32 n = strlen(body);

    for (; *cmd; cmd++)
        n += sprintf(body + n, "%02x", (unsigned char)*cmd);
    send(body);
}

/* The text and final packet of one monitor command whose reply needs no main core. */
static const char *qrcmd_out(const char *cmd)
{
    qrcmd_send(cmd);
    return collect(drain());
}

static void answer_mbox(s32 status, const char *s)
{
    dbg_mbox_answer(&mbox, mbox.req_seq, status, 0, 0, s);
}

static void ring_write(const char *s)
{
    for (; *s; s++)
        ring.data[ring.write_off++ % LIFELINE_LOG_DATA] = *s;
}

static void checkpoint(void)
{
    mbox.main_ctx.kind = DBG_CTX_CHECKPOINT;
    mbox.main_ctx_seq++;
}

static void fault_frame(u64 pc)
{
    mbox.main_ctx.pc = pc;
    mbox.main_ctx.kind = DBG_CTX_FAULT;
    mbox.main_ctx_seq++;
}

TEST(rsp_continue_streams_console_as_O) {
    start();
    CHECK_STR(req("c"), "+");
    ring_write("boot line\n");
    tick(20);
    CHECK_STR(collect(drain()), "boot line\n");
}

TEST(rsp_console_one_O_packet_per_20ms) {
    char big[3001];

    start();
    req("c");
    memset(big, 'x', 3000);
    big[3000] = 0;
    ring_write(big);
    tick(20);
    CHECK_EQ(strlen(collect(drain())), 1024); /* o_pkt_max */
    CHECK_EQ(strlen(collect(drain())), 0);    /* the same instant: nothing more */
    tick(20);
    CHECK_EQ(strlen(collect(drain())), 1024);
}

TEST(rsp_ctrlc_while_running_T02) {
    start();
    req("c");
    feed("\x03");
    CHECK(strstr(drain(), "$T02thread:1;#"));
    ring_write("late\n"); /* the view is stopped */
    tick(40);
    CHECK_STR(drain(), "");
}

TEST(rsp_ctrlc_when_stopped_sends_nothing) {
    start();
    feed("\x03");
    CHECK_STR(drain(), "");
}

TEST(rsp_main_fault_while_running_T0b) {
    start();
    req("c");
    checkpoint(); /* the main loop's pass is not a stop */
    tick(1);
    CHECK_STR(drain(), "");
    fault_frame(0x4242);
    tick(1);
    CHECK(strstr(drain(), "$T0bthread:1;#"));
    CHECK_STR(lastpay(req("p20")), "4242000000000000");
}

TEST(rsp_ctrlc_while_pending_follows_reply) {
    const char *raw, *first_o, *ok, *t02;

    start();
    qrcmd_send("uefi prepare");
    feed("\x03");
    answer_mbox(0, "prepare rc=0 handoff=0x1 TotalSize=2");
    raw = drain();
    first_o = strstr(raw, "$O");
    ok = strstr(raw, "$OK#9a");
    t02 = strstr(raw, "$T02thread:1;#");
    CHECK(ok && t02 && first_o);
    CHECK(first_o < ok && ok < t02); /* O.., OK, T02 */
    CHECK(strstr(collect(raw), "prepare rc=0"));
}

TEST(qrcmd_hex_roundtrip) {
    const char *raw;

    start();
    raw = req("qRcmd,68656c70"); /* help */
    CHECK(strstr(raw, "$OK#9a"));
    CHECK(strstr(collect(raw), "uefi launch"));
}

TEST(qrcmd_output_split_into_O_packets) {
    char big[3001];
    const char *raw;

    start();
    memset(big, 'a', 3000);
    big[3000] = 0;
    ring_write(big);
    qrcmd_send("log 3000");
    raw = drain();
    CHECK_EQ(count_o_packets(raw), 3); /* 1024 + 1024 + 952 */
    CHECK_EQ(strlen(collect(raw)), 3000);
}

TEST(qrcmd_bad_hex_E01) {
    start();
    CHECK_STR(lastpay(req("qRcmd,6x")), "E01");
    CHECK_STR(lastpay(req("qRcmd,686")), "E01");
}

TEST(mon_unknown_E01) {
    start();
    CHECK(strstr(qrcmd_out("nope"), "unknown command (monitor help)"));
    CHECK(last_is("E01"));
}

TEST(mon_every_listed_command_is_known) {
    struct dbg_mon_out o = {text, 0, sizeof text};
    u32 n = 0;

    start();
    for (const struct mon_cmd *c = mon_cmds; c->name; c++, n++) {
        o.len = 0;
        mon_exec(&mon, c->name, &o, fake_now);
        text[o.len] = 0;
        CHECK(!strstr(text, "unknown command"));
        mon_cancel(&mon);
    }
    o.len = 0;
    mon_exec(&mon, "help", &o, fake_now);
    text[o.len] = 0;
    for (u32 i = 0; i < o.len; i++)
        n -= text[i] == '\n';
    CHECK_EQ(n, 0); /* one help line per entry */
}

TEST(mon_info_fields) {
    const char *t;

    start();
    strcpy(mbox.cfg.build_id, "abc1234");
    mbox.cfg.chip_id = 0x8132;
    mbox.cfg.dbg_cpu = 17;
    mbox.cfg.dbg_mpidr = 0x205;
    usb.stats.resets = 2;
    kis.st = (struct dbg_link_stats){.bad_len = 6};
    crashes = 3;
    t = qrcmd_out("info");
    CHECK(strstr(t, "build: abc1234\n"));
    CHECK(strstr(t, "chip: 0x8132\n"));
    CHECK(strstr(t, "debug cpu: 17 mpidr 0x205\n"));
    CHECK(strstr(t, "main: MAINLOOP hb age"));
    CHECK(strstr(t, "usb: configured=0 resets=2 restarts=0"));
    CHECK(strstr(t, "kis:\n"));
    CHECK(strstr(t, "crashes: 3\n"));
    CHECK(strstr(t, "serror: clear\n"));
    CHECK(!strstr(t, "mux:") && !strstr(t, "tcp:"));
    CHECK(!strstr(t, "hold: ")); /* no record copied by dbg_prepare: no hold line */
    CHECK(last_is("OK"));
}

TEST(mon_info_shows_the_hold_record) {
    const char *t, *h, *m, *c;

    start();
    strcpy((char *)mbox.hold_line, "hold: verdict=dark mode=2 hpm0_status=1db2001000 vdm=0 usbrst=0 reset_ms=- hs=0 gadget=up why=no_bus_reset_in_window");
    t = qrcmd_out("info");
    h = strstr(t, "hold: verdict=dark mode=2 hpm0_status=1db2001000 vdm=0 usbrst=0 reset_ms=- hs=0 gadget=up why=no_bus_reset_in_window\n");
    m = strstr(t, "main: MAINLOOP hb age");
    c = strstr(t, "ctx: ");
    CHECK(h && m && c);
    CHECK(m < h && h < c); /* right after the main: line, before ctx: */
    CHECK(last_is("OK"));
}

TEST(mon_fb_lldb_line) {
    const char *t;

    start();
    mbox.cfg.fb_base = 0x10010000000;
    mbox.cfg.fb_stride = 0x800;
    mbox.cfg.fb_width = 1000;
    mbox.cfg.fb_height = 100;
    mbox.cfg.fb_depth = 0x20;
    t = qrcmd_out("fb");
    CHECK(strstr(t, "fb: base=0x10010000000 stride=2048 width=1000 height=100 depth=0x20 bytes=0x32000\n"));
    CHECK(strstr(t, "lldb: memory read --binary --force -o fb.bin -c 0x32000 0x10010000000\n"));
    CHECK(strstr(t, "fbconv: shadow=0x0 frames=0 last_ms=0 max_ms=0 slice_max_us=0\n"));
}

TEST(mon_fb_shows_the_fbconv_counters) {
    start();
    mbox.fb_shadow = 0x10020000000;
    mbox.fbconv_frames = 1234567890123;
    mbox.fbconv_last_ms = 7;
    mbox.fbconv_max_ms = 9;
    mbox.fbconv_slice_max_us = 140;
    CHECK(strstr(qrcmd_out("fb"),
                 "fbconv: shadow=0x10020000000 frames=1234567890123 last_ms=7 max_ms=9 slice_max_us=140\n"));
}

TEST(mon_fb_shows_zc_state) {
    start();
    CHECK(strstr(qrcmd_out("fb"), "zc=0 fb=0x0\n"));
    mbox.zc_state = 1;
    mbox.zc_fb = 0x1005e200000;
    CHECK(strstr(qrcmd_out("fb"), "zc=1 fb=0x1005e200000\n"));
}

TEST(mon_base_slide) {
    start();
    mbox.cfg.image_base = 0x10000100000;
    CHECK(strstr(qrcmd_out("base"), "--slide 0x10000100000"));
}

TEST(mon_bootargs_fields) {
    struct boot_args ba = {0};
    const char *t;

    start();
    ba.revision = 3;
    ba.version = 2;
    ba.phys_base = 0x10000000000;
    ba.mem_size = 0x400000000;
    strcpy(ba.rv3.cmdline, "rd=disk0s1");
    ba.rv3.boot_flags = 0x99;
    memcpy(mbox.cfg.boot_args, &ba, sizeof mbox.cfg.boot_args); /* the copy ends inside rv3 */
    mbox.cfg.boot_args_len = sizeof mbox.cfg.boot_args;
    t = qrcmd_out("bootargs");
    CHECK(strstr(t, "revision: 3\nversion: 2\n"));
    CHECK(strstr(t, "phys_base: 0x10000000000\n"));
    CHECK(strstr(t, "cmdline: rd=disk0s1\n"));
    CHECK(!strstr(t, "boot_flags")); /* past the copy */

    memset(&ba, 0, sizeof ba);
    ba.revision = 1;
    ba.rv1.boot_flags = 0x77;
    memcpy(mbox.cfg.boot_args, &ba, sizeof mbox.cfg.boot_args);
    CHECK(strstr(qrcmd_out("bootargs"), "boot_flags: 0x77\n"));
}

TEST(mon_el2diag_hexdump) {
    start();
    mbox.cfg.el2diag_base = EL2_BASE;
    CHECK(strstr(qrcmd_out("el2diag"), "0000000020002000: 00 11 00 00 00 00 00 00 00 00 00 00 00 00 00 00\n"));
}

/* `el2` is debug-side and read-only: it answers in the stages a launched guest is in. */
TEST(mon_el2_not_resident) {
    start();
    CHECK(strstr(qrcmd_out("el2"), "el2: not resident\n"));
    CHECK(last_is("OK"));
}

TEST(mon_el2_prints_the_status_page_in_uefi_and_parked) {
    static const u32 stages[] = {DBG_STAGE_IN_UEFI, DBG_STAGE_PARKED};

    for (u32 i = 0; i < 2; i++) {
        const char *t;

        start();
        mbox.main_stage = stages[i];
        mbox.el2_status = EL2ST_BASE;
        el2st = (struct el2_status){.magic = EL2_STATUS_MAGIC,
                                    .version = 1,
                                    .policy = 0x3,
                                    .ticks = 11,
                                    .fiq_inject = 12,
                                    .fiq_done = 13,
                                    .fiq_spurious = 14,
                                    .fiq_cntv = 15,
                                    .fiq_other = 16,
                                    .hvc_psci = 17,
                                    .hvc_denied = 18,
                                    .hvc_unknown = 19,
                                    .pmu_traps = 20,
                                    .irq_ignored = 21,
                                    .pmu_emulated = 22,
                                    .s2_passthrough = 23,
                                    .s2_other = 24,
                                    .vbar_tracked = 0x1005e884800,
                                    .pmu_enc = {EL2_PMU_ENC(3, 3, 9, 13, 0)},
                                    .pmu_cnt = {7},
                                    .last_esr = 0x5a000001,
                                    .last_elr = 0x10020000abc,
                                    .last_far = 0x77,
                                    .pcs_addr = 0x8000,
                                    .gexc = {.seq = 31,
                                             .esr = 0x96000045,
                                             .elr = 0x8003da0c,
                                             .far = 0xffff0000deadbeef,
                                             .spsr = 0x3c5,
                                             .vbar = 0x80010000,
                                             .sctlr = 0x30d01805,
                                             .tcr = 0x1b5593519,
                                             .ttbr0 = 0x8004a000,
                                             .ttbr1 = 0x8004b000,
                                             .insn = 0xf94002c0,
                                             .insn_m4 = 0xd503201f,
                                             .last_insn = 0x91000400,
                                             .pc = 0x8003da0c,
                                             .pc_insn = 0xf94002a1,
                                             .pc_insn_m4 = 0xd503203f,
                                             .x = {0x10, 0x20, 0x3333333333333333, 0x40}}};
#ifdef EL2_STATUS_HAS_S2_DIAG
        el2st.s2_entry = 0x1000802c000;
        el2st.s2_at_par = 0x123;
        el2st.s2_hcr = 0x432480000029;
        el2st.s2_vtcr = 0x80033557;
        el2st.s2_vttbr = 0x10008224000;
        el2st.s2_l1_desc = 0x100000007fd;
        el2st.last_hpfar = 0x1000802c0;
#endif
#ifdef EL2_STATUS_HAS_S2_UNDEF_DIAG
        el2st.s2_undef_calls = 25;
        el2st.s2_undef_reject = 3;
        el2st.s2_undef_insn = 0xd53b9c08;
#endif
#ifdef EL2_STATUS_HAS_S2_ERET_DIAG
        el2st.s2_eret = 26;
        el2st.s2_rearm = 27;
#endif
#ifdef EL2_STATUS_HAS_S2_OPEN_DIAG
        el2st.s2_open_vbar = 0x1005e884800;
        el2st.s2_open_el1_elr = 0x1005eae98f0;
#endif
        t = qrcmd_out("el2");
        CHECK(strstr(t, "el2: magic ok, version 1, policy 0x3\n"));
        CHECK(strstr(t, "ticks: 11\n"));
        CHECK(strstr(t, "fiq_inject: 12\n"));
        CHECK(strstr(t, "fiq_done: 13\n"));
        CHECK(strstr(t, "fiq_spurious: 14\n"));
        CHECK(strstr(t, "fiq_cntv: 15\n"));
        CHECK(strstr(t, "fiq_other: 16\n"));
        CHECK(strstr(t, "hvc_psci: 17\n"));
        CHECK(strstr(t, "hvc_denied: 18\n"));
        CHECK(strstr(t, "hvc_unknown: 19\n"));
        CHECK(strstr(t, "pmu_traps: 20\n"));
        CHECK(strstr(t, "irq_ignored: 21\n"));
        CHECK(strstr(t, "pmu_emulated: 22\n"));
        CHECK(strstr(t, "s2_passthrough: 23\n"));
        CHECK(strstr(t, "s2_other: 24\n"));
        CHECK(strstr(t, "vbar_tracked: 0x1005e884800\n"));
        CHECK(strstr(t, "pmu s3_3_c9_c13_0: 7\n"));
        CHECK(!strstr(t, "pmu s0_0_c0_c0_0"));
        CHECK(strstr(t, "last_esr: 0x5a000001\n"));
        CHECK(strstr(t, "last_elr: 0x10020000abc\n"));
        CHECK(strstr(t, "last_far: 0x77\n"));
        CHECK(strstr(t, "pcs_addr: 0x8000\n"));
        CHECK(strstr(t, "s2_entry: 0x1000802c000\n"));
        CHECK(strstr(t, "s2_at_par: 0x123\n"));
        CHECK(strstr(t, "s2_hcr: 0x432480000029\n"));
        CHECK(strstr(t, "s2_vtcr: 0x80033557\n"));
        CHECK(strstr(t, "s2_vttbr: 0x10008224000\n"));
        CHECK(strstr(t, "s2_l1_desc: 0x100000007fd\n"));
        CHECK(strstr(t, "last_hpfar: 0x1000802c0\n"));
        CHECK(strstr(t, "s2_undef_calls: 25\n"));
        CHECK(strstr(t, "s2_undef_reject: 3\n"));
        CHECK(strstr(t, "s2_undef_insn: 0xd53b9c08\n"));
        CHECK(strstr(t, "s2_eret: 26\n"));
        CHECK(strstr(t, "s2_rearm: 27\n"));
        CHECK(strstr(t, "s2_open_vbar: 0x1005e884800\n"));
        CHECK(strstr(t, "s2_open_el1_elr: 0x1005eae98f0\n"));
        CHECK(strstr(t, "guest_seq: 31\n"));
        CHECK(strstr(t, "guest_esr_el12: 0x96000045\n"));
        CHECK(strstr(t, "guest_elr_el12: 0x8003da0c\n"));
        CHECK(strstr(t, "guest_far_el12: 0xffff0000deadbeef\n"));
        CHECK(strstr(t, "guest_spsr_el12: 0x3c5\n"));
        CHECK(strstr(t, "guest_vbar_el12: 0x80010000\n"));
        CHECK(strstr(t, "guest_sctlr_el12: 0x30d01805\n"));
        CHECK(strstr(t, "guest_tcr_el12: 0x1b5593519\n"));
        CHECK(strstr(t, "guest_ttbr0_el12: 0x8004a000\n"));
        CHECK(strstr(t, "guest_ttbr1_el12: 0x8004b000\n"));
        CHECK(strstr(t, "guest_x0: 0x10\n"));
        CHECK(strstr(t, "guest_x1: 0x20\n"));
        CHECK(strstr(t, "guest_x2: 0x3333333333333333\n"));
        CHECK(strstr(t, "guest_x3: 0x40\n"));
        CHECK(strstr(t, "guest_insn: 0xf94002c0\n"));
        CHECK(strstr(t, "guest_insn_m4: 0xd503201f\n"));
        CHECK(strstr(t, "guest_last_insn: 0x91000400\n"));
        CHECK(strstr(t, "guest_pc: 0x8003da0c\n"));
        CHECK(strstr(t, "guest_pc_insn: 0xf94002a1\n"));
        CHECK(strstr(t, "guest_pc_insn_m4: 0xd503203f\n"));
        CHECK(last_is("OK"));
    }
}



TEST(mon_el2_prints_vgic_mmio_and_icc_counters) {
    const char *t;

    start();
    mbox.main_stage = DBG_STAGE_IN_UEFI;
    mbox.el2_status = EL2ST_BASE;
    el2st = (struct el2_status){.magic = EL2_STATUS_MAGIC};
    el2st.vgic_mmio_read = 11;
    el2st.vgic_mmio_write = 12;
    el2st.vgic_mmio_reject = 13;
    el2st.vgic_mmio_last = 0x1f000000fd0ULL;
    el2st.vgic_icc_trap = 0;
    el2st.vgic_icc_first = 1;
    el2st.vgic_icc_first_esr = 0x65300c2dULL; /* a raw EC 0x18 ESR with its ISS, as the trap recorded it */
    t = qrcmd_out("el2");
    CHECK(strstr(t, "vgic_mmio_read: 11\n"));
    CHECK(strstr(t, "vgic_mmio_write: 12\n"));
    CHECK(strstr(t, "vgic_mmio_reject: 13\n"));
    CHECK(strstr(t, "vgic_mmio_last: 0x1f000000fd0\n"));
    CHECK(strstr(t, "vgic_icc_trap: 0\n"));
    CHECK(strstr(t, "vgic_icc_first: 1\n"));
    CHECK(strstr(t, "vgic_icc_first_esr: 0x65300c2d\n"));
    CHECK(last_is("OK"));
}

TEST(mon_el2_prints_vgic_maintenance_counters) {
    const char *t;

    start();
    mbox.main_stage = DBG_STAGE_IN_UEFI;
    mbox.el2_status = EL2ST_BASE;
    el2st = (struct el2_status){.magic = EL2_STATUS_MAGIC};
    el2st.vgic_maint_eoi = 31;
    el2st.vgic_maint_eoicount = 32;
    el2st.vgic_maint_npie = 33;
    el2st.vgic_maint_lrenpie = 34;
    el2st.vgic_maint_uie = 35;
    el2st.vgic_maint_unknown = 36;
    el2st.vgic_maint_unknown_misr = 0x41; /* EOI with VGrp1E: a cause the service does not know */
    el2st.irq_unknown_streak_max = 37;
    el2st.vgic_icc_unexp_esr = 0x62300c25ULL; /* a raw EC 0x18 ESR, as the late ICC trap recorded it */
    t = qrcmd_out("el2");
    CHECK(strstr(t, "vgic_maint_eoi: 31\n"));
    CHECK(strstr(t, "vgic_maint_eoicount: 32\n"));
    CHECK(strstr(t, "vgic_maint_npie: 33\n"));
    CHECK(strstr(t, "vgic_maint_lrenpie: 34\n"));
    CHECK(strstr(t, "vgic_maint_uie: 35\n"));
    CHECK(strstr(t, "vgic_maint_unknown: 36\n"));
    CHECK(strstr(t, "vgic_maint_unknown_misr: 0x41\n"));
    CHECK(strstr(t, "irq_unknown_streak_max: 37\n"));
    CHECK(strstr(t, "vgic_icc_unexp_esr: 0x62300c25\n"));
    CHECK(last_is("OK"));
}

TEST(mon_el2_prints_vgic_timer_counters) {
    const char *t;

    start();
    mbox.main_stage = DBG_STAGE_IN_UEFI;
    mbox.el2_status = EL2ST_BASE;
    el2st = (struct el2_status){.magic = EL2_STATUS_MAGIC};
    el2st.fiq_cntp = 41;
    el2st.vgic_ppi_inject_cntp = 42;
    el2st.vgic_ppi_inject_cntv = 43;
    el2st.vgic_isenabler0 = 0x48000000; /* PPIs 27 and 30 */
    t = qrcmd_out("el2");
    CHECK(strstr(t, "fiq_cntp: 41\n"));
    CHECK(strstr(t, "vgic_ppi_inject_cntp: 42\n"));
    CHECK(strstr(t, "vgic_ppi_inject_cntv: 43\n"));
    CHECK(strstr(t, "vgic_isenabler0: 0x48000000\n"));
    CHECK(last_is("OK"));
}

TEST(mon_el2_prints_sgi_and_wfi_counters) {
    const char *t;

    start();
    mbox.main_stage = DBG_STAGE_IN_UEFI;
    mbox.el2_status = EL2ST_BASE;
    el2st = (struct el2_status){.magic = EL2_STATUS_MAGIC};
    el2st.vgic_sgi_trap = 51;
    el2st.vgic_sgi_self = 52;
    el2st.vgic_sgi_remote_reject = 53;
    el2st.wfi_traps = 54;
    el2st.wfi_waiting_now = 1;
    t = qrcmd_out("el2");
    CHECK(strstr(t, "vgic_sgi_trap: 51\n"));
    CHECK(strstr(t, "vgic_sgi_self: 52\n"));
    CHECK(strstr(t, "vgic_sgi_remote_reject: 53\n"));
    CHECK(strstr(t, "wfi_traps: 54\n"));
    CHECK(strstr(t, "wfi_waiting_now: 1\n"));
    CHECK(last_is("OK"));
}

TEST(mon_el2_prints_the_proxy_vector_entry_counters) {
    const char *t;

    start();
    mbox.main_stage = DBG_STAGE_IN_UEFI;
    mbox.el2_status = EL2ST_BASE;
    el2st = (struct el2_status){.magic = EL2_STATUS_MAGIC};
    el2st.proxy_displaced = 224;
    el2st.proxy_restore_fallback = 3;
    t = qrcmd_out("el2");
    CHECK(strstr(t, "proxy_displaced: 224\n"));
    CHECK(strstr(t, "proxy_restore_fallback: 3\n"));
    CHECK(last_is("OK"));
}

TEST(mon_el2_prints_the_stage_2_split_counters) {
    const char *t;

    start();
    mbox.main_stage = DBG_STAGE_IN_UEFI;
    mbox.el2_status = EL2ST_BASE;
    el2st = (struct el2_status){.magic = EL2_STATUS_MAGIC};
    el2st.s2_splits = 7;
    el2st.s2_split_retry = 2;
    el2st.s2_pool_tables = 21253;
    el2st.s2_pool_used = 19;
    el2st.s2_fatal_kind = 3;
    el2st.s2_fatal_ipa = 0x10004800000ULL;
    t = qrcmd_out("el2");
    CHECK(strstr(t, "s2_splits: 7\n"));
    CHECK(strstr(t, "s2_split_retry: 2\n"));
    CHECK(strstr(t, "s2_pool_tables: 21253\n"));
    CHECK(strstr(t, "s2_pool_used: 19\n"));
    CHECK(strstr(t, "s2_fatal_kind: 3\n"));
    CHECK(strstr(t, "s2_fatal_ipa: 0x10004800000\n"));
    CHECK(last_is("OK"));
}

TEST(mon_el2_prints_one_row_per_vcpu_from_its_own_page) {
    const char *t;

    start();
    mbox.main_stage = DBG_STAGE_IN_UEFI;
    mbox.el2_status = EL2ST_BASE;
    el2st = (struct el2_status){.magic = EL2_STATUS_MAGIC};
    el2st_vcpu1 = (struct el2_status){.magic = EL2_STATUS_MAGIC};
    el2st.vcpu_idx = 0;
    el2st.vsplits = 3;
    el2st.split_ipa = 0x10004800000ULL;
    el2st.split_esr = 0x92000007;
    el2st.pmu_emulated = 100;
    el2st_vcpu1.pmu_emulated = 23;
    el2st.pmu_fast = 1000;
    el2st_vcpu1.pmu_fast = 234;
    el2st.sync_fast = 5000;
    el2st_vcpu1.sync_fast = 70;
    el2st.fast_forced = 40;
    el2st_vcpu1.fast_forced = 2;
    el2st.eret_fast = 900;
    el2st_vcpu1.eret_fast = 9;
    el2st_vcpu1.vcpu_idx = 1;
    el2st_vcpu1.vsplits = 5;
    el2st_vcpu1.split_ipa = 0x10005200000ULL;
    el2st_vcpu1.split_esr = 0x92000047;
    el2st.vcpu_status[0] = EL2ST_BASE;
    el2st.vcpu_status[1] = EL2ST1_BASE;
    el2st.vcpu_status[2] = 0x7000000000ULL; /* not mapped: the row says so */
    t = qrcmd_out("el2");
    CHECK(strstr(t, "vcpu0: splits=3 ipa=0x10004800000 esr=0x92000007\n"));
    CHECK(strstr(t, "vcpu1: splits=5 ipa=0x10005200000 esr=0x92000047\n"));
    CHECK(strstr(t, "vcpu2: unreadable\n"));
    CHECK(strstr(t, "pmu_all: emulated=123 fast=1234\n"));
    CHECK(strstr(t, "sync_all: fast=5070 forced=42 eret=909\n"));
    CHECK(!strstr(t, "vcpu3"));
    CHECK(last_is("OK"));
}

TEST(mon_el2cpus_prints_one_line_per_vcpu) {
    const char *t;

    start();
    mbox.main_stage = DBG_STAGE_IN_UEFI;
    memset(sums, 0, sizeof sums);
    mbox.el2_vcpus = 0;
    mbox.el2_vcpu_count = 0;
    t = qrcmd_out("el2cpus");
    CHECK(strstr(t, "el2cpus: not resident\n"));
    CHECK(last_is("OK"));

    sums[0] = (struct el2_vcpu_sum){.mpidr = 0x040000, .ticks = 77, .exits = 900, .wfi = 12, .sgi_tx = 3, .sgi_rx = 4,
                                    .splits = 1, .psci_on = 0, .last_esr = 0x92000047, .cpu = 0, .state = EL2_SUM_ON,
                                    .seq = 8, .split_ipa = 0x10005273000ULL, .split_esr = 0x92000047, .sgi_lr = 7, .sgi_taken = 6,
                                    .ppi_cntv = 300, .maint = 10, .mmio_w = 1072, .isenabler0 = 0x8000000, .gpc = 0xfffff80403e56c30ULL,
                                    .gelr = 0xfffff80403e56c4cULL, .hint_wakes = 11, .pend_wakes = 9, .actlr = 0x12,
                                    .actlr_readback = 0x22, .actlr_last_write = 0x10, .actlr_reads = 13, .actlr_writes = 14,
                                    .aidr = 0x8800000000000000ULL, .actlr_mask = 0x72, .actlr_el2 = 0xc72,
                                    .actlr_el2_readback = 0xc02, .actlr_el2_explicit_readback = 0xc72,
                                    .actlr_refused = EL2_TSO_REFUSED_NOSTICK};
    sums[1] = (struct el2_vcpu_sum){.mpidr = 0x040001, .ticks = 5, .splits = 2, .psci_on = 1, .cpu = 1,
                                    .state = EL2_SUM_WFI, .seq = 4};
    mbox.el2_vcpus = EL2SUM_BASE;
    mbox.el2_vcpu_count = 2;
    t = qrcmd_out("el2cpus");
    CHECK(strstr(t, "vcpu0 cpu=0 mpidr=0x040000 state=ON ticks=77 exits=900 wfi=12 sgi_tx=3 sgi_rx=4 splits=1 psci_on=0 "
                    "last_esr=0x92000047 split_ipa=0x10005273000 split_esr=0x92000047 sgi_lr=7 sgi_taken=6 ppi_cntv=300 maint=10 mmio_w=1072 isenabler0=0x8000000 "
                    "gpc=0xfffff80403e56c30 gelr=0xfffff80403e56c4c hint_wakes=11 pend_wakes=9 actlr=0x12 actlr_readback=0x22 actlr_last_write=0x10 actlr_reads=13 actlr_writes=14 "
                    "aidr=0x8800000000000000 actlr_mask=0x72 actlr_el2=0xc72 actlr_el2_readback=0xc02 "
                    "actlr_el2_explicit_readback=0xc72 actlr_refused=3\n"));
    CHECK(strstr(t, "vcpu1 cpu=1 mpidr=0x040001 state=WFI ticks=5"));
    CHECK(strstr(t, "splits=2 psci_on=1"));
    CHECK(last_is("OK"));

    /* a row caught mid-write (odd seq, it never settles in a single-threaded read) is not printed as a number */
    sums[1].seq = 5;
    t = qrcmd_out("el2cpus");
    CHECK(strstr(t, "vcpu0 cpu=0"));
    CHECK(strstr(t, "vcpu1: busy\n"));
    CHECK(last_is("OK"));

    /* a count that runs past the array is unreadable, not a crash */
    sums[1].seq = 4;
    mbox.el2_vcpus = 0x7000000000ULL;
    t = qrcmd_out("el2cpus");
    CHECK(strstr(t, "vcpu0: unreadable\n"));
    CHECK(last_is("OK"));
    mbox.el2_vcpus = 0;
    mbox.el2_vcpu_count = 0;
}

#ifdef TSO_GUEST
#define H2A_BASE 0x20a00000ULL /* the tsoh2a rows table */
static struct tso_h2a_row h2a_rows[4];
extern u64 fake_tsoh2a_own_valid; /* fake_mem.c: lets a test drop an own-row field's valid bit */

/* HCR_EL2 with E2H=1, the main-core state after exception_initialize (BIT(34)). */
#define H2A_HCR_E2H BIT(34)

TEST(mon_tsoh2a_refuses_once_a_guest_launch_has_run) {
    const char *t;

    start();
    fake_mem_map(H2A_BASE, h2a_rows, sizeof h2a_rows);
    mbox.el2_vcpus = EL2SUM_BASE; /* the el2-resident gate, same word both sides */
    t = qrcmd_out("tsoh2a");
    CHECK(strstr(t, "tsoh2a: refused: a guest launch has run (el2 resident)"));
    CHECK(last_is("E01"));
    mbox.el2_vcpus = 0;
}

TEST(mon_tsoh2a_prints_its_own_row_first_then_the_answered_rows) {
    const char *t;

    start();
    fake_mem_map(H2A_BASE, h2a_rows, sizeof h2a_rows);
    mbox.cfg.dbg_cpu = 3;
    qrcmd_send("tsoh2a");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_TSOH2A);
    /* the own row goes out with the reply: canned fake values, the debug core's cpu.
     * The fake's HCR carries E2H=0 (the real debug-core state): its line must show e2h=0, the honest
     * label that actlr_el1/actlr_el12 on cpu17 are not EL2-bank measurements. */
    h2a_rows[0] = (struct tso_h2a_row){.val = {H2A_HCR_E2H, 0xe4410c8e, 0x40000, 0x8800000000000000ULL, 0xc00, 0xc00, 0xc02},
                                       .valid = TSO_H2A_F_ALL, .state = TSO_H2A_DONE};
    h2a_rows[1] = (struct tso_h2a_row){.val = {H2A_HCR_E2H, 0xe4410c8e, 0x40001, 0x8800000000000000ULL, 0xc00, 0xc00, 0xc02},
                                       .valid = TSO_H2A_F(HCR) | TSO_H2A_F(MIDR) | TSO_H2A_F(MPIDR), .state = TSO_H2A_DONE};
    h2a_rows[2] = (struct tso_h2a_row){.state = TSO_H2A_EXPECTED};
    dbg_mbox_answer(&mbox, mbox.req_seq, 0, H2A_BASE, 0, "tsoh2a: done=2 of 3");
    t = collect(drain());
    CHECK(strstr(t, "tsoh2a: done=2 of 3"));
    /* the debug core's own row: first, e2h=0, and never also as an answered row */
    CHECK(strstr(t, "TSO-H2A cpu=3 e2h=0 midr=0x11111111 mpidr=0x777 aidr=0x8800000000000000 actlr_el2=0x222 "
                    "actlr_el1=0x333 actlr_el12=0x444"));
    CHECK(strstr(t, "TSO-H2A cpu=0 e2h=1 midr=0xe4410c8e mpidr=0x40000 aidr=0x8800000000000000 actlr_el2=0xc00 "
                    "actlr_el1=0xc00 actlr_el12=0xc02"));
    /* a guarded read that faulted is "undef", never a made-up 0 */
    CHECK(strstr(t, "TSO-H2A cpu=1 e2h=1 midr=0xe4410c8e mpidr=0x40001 aidr=undef actlr_el2=undef actlr_el1=undef "
                    "actlr_el12=undef"));
    /* a valid core whose row never came back is "absent" */
    CHECK(strstr(t, "TSO-H2A cpu=2 absent"));
    CHECK(!strstr(t, "TSO-H2A cpu=3 absent"));
    CHECK(last_is("OK"));

    /* a refused answer (the main side's el2-resident gate racing the probe) prints the status, no rows */
    qrcmd_send("tsoh2a");
    dbg_mbox_answer(&mbox, mbox.req_seq, -1, 0, 0, "tsoh2a: refused: a guest launch has run (el2 resident)");
    t = collect(drain());
    CHECK(strstr(t, "tsoh2a: refused: a guest launch has run"));
    CHECK(!strstr(t, "TSO-H2A cpu=0 "));
    CHECK(last_is("E01"));
}

TEST(mon_tsoh2a_own_row_undef_field_still_posts_the_main_rows) {
    const char *t;

    start();
    fake_mem_map(H2A_BASE, h2a_rows, sizeof h2a_rows);
    mbox.cfg.dbg_cpu = 3;
    /* simulate the guarded fault of the H2a crash (ACTLR_EL12 UNDEF at EL2 with E2H=0): the field
     * prints undef, the command still posts DBG_CMD_TSOH2A and the answered rows still print */
    fake_tsoh2a_own_valid = TSO_H2A_F_ALL & ~TSO_H2A_F(ACTLR_EL12);
    qrcmd_send("tsoh2a");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_TSOH2A);
    h2a_rows[0] = (struct tso_h2a_row){.val = {H2A_HCR_E2H, 0xe4410c8e, 0x40000, 0x8800000000000000ULL, 0xc00, 0xc00, 0xc02},
                                       .valid = TSO_H2A_F_ALL, .state = TSO_H2A_DONE};
    dbg_mbox_answer(&mbox, mbox.req_seq, 0, H2A_BASE, 0, "tsoh2a: done=1 of 1");
    t = collect(drain());
    CHECK(strstr(t, "TSO-H2A cpu=3 e2h=0 midr=0x11111111 mpidr=0x777 aidr=0x8800000000000000 actlr_el2=0x222 "
                    "actlr_el1=0x333 actlr_el12=undef"));
    CHECK(strstr(t, "TSO-H2A cpu=0 e2h=1 midr=0xe4410c8e"));
    CHECK(last_is("OK"));
    fake_tsoh2a_own_valid = TSO_H2A_F_ALL;
}
#endif

TEST(mon_el2_names_a_vcpu_page) {
    const char *t;

    start();
    mbox.main_stage = DBG_STAGE_IN_UEFI;
    mbox.el2_status = EL2ST_BASE;
    el2st = (struct el2_status){.magic = EL2_STATUS_MAGIC, .ticks = 11};
    el2st_vcpu1 = (struct el2_status){.magic = EL2_STATUS_MAGIC, .ticks = 22};
    el2st.vcpu_status[1] = EL2ST1_BASE;
    t = qrcmd_out("el2 1");
    CHECK(strstr(t, "ticks: 22\n"));
    CHECK(last_is("OK"));
    t = qrcmd_out("el2 0");
    CHECK(strstr(t, "ticks: 11\n"));
    t = qrcmd_out("el2 2");
    CHECK(strstr(t, "el2: vcpu2 has no status page\n"));
    qrcmd_out("el2 99");
    CHECK(last_is("E01"));
}

#include "vgic.h"
#define VGIC_M_BASE 0x2f000000ULL /* the model `vgic` reads */
static struct vgic vgm;

/* `vgic dump <intid>` and `vgic stats` (the 2026-11-17 lost-interrupt hunt): one SPI's state from the model's memory, the list registers that hold it
 * from the regs blocks, the counters. The fixture is the stuck case of run wifi7-a2 as the old model left it: active, acknowledged by vCPU 0, routed to vCPU 1. */
TEST(mon_vgic_dumps_one_spi_and_the_counters) {
    static bool mapped;
    const char *t;
    struct el2_vcpu_regs s = {0};
    struct vgic_spi_state *sp = &vgm.spi[161 - VGIC_INTID_SPI_BASE];

    start();
    if (!mapped) {
        fake_mem_map(VGIC_M_BASE, &vgm, sizeof vgm);
        mapped = true;
    }
    mbox.main_stage = DBG_STAGE_IN_UEFI;
    mbox.el2_vgic = 0;
    t = qrcmd_out("vgic stats");
    CHECK(strstr(t, "vgic: not resident\n"));
    qrcmd_out("vgic");
    CHECK(last_is("E01"));
    qrcmd_out("vgic dump");
    CHECK(last_is("E01"));

    memset(&vgm, 0, sizeof vgm);
    mbox.el2_vgic = VGIC_M_BASE;
    t = qrcmd_out("vgic stats");
    CHECK(strstr(t, "vgic: no model (cpus 0 intids 0)\n"));

    vgm.cfg.num_cpus = 2;
    vgm.cfg.spi_count = 1024;
    vgm.gicd_ctlr = 0x12;
    *sp = (struct vgic_spi_state){.priority = 0x60, .enabled = 1, .group = 1, .edge = 1, .latched = 1, .active = 1, .active_cpu = 0, .target = 1,
                                  .route_aff = 0x40001, .n_raise = 7350, .n_taken = 6027};
    vgm.cpu[1].loaded[161 / 32] = 1u << (161 % 32);
    vgm.cpu[1].sgi_pending = 1u << 5;
    vgm.cpu[1].sgi_priority[5] = 0x90;
    vgm.cpu[0].ppi_enabled = vgm.cpu[0].ppi_line = 1u << (27 - 16);
    vgm.diag = (struct vgic_spi_diag){.edges = 7350, .merged = 3, .repend = 4, .kept = 2, .level_pulse = 5, .unrouted = 6, .retarget_busy = 1,
                                      .fold_foreign = 8, .active_foreign = 9, .eoicount_miss = 10, .lr_overflow = 11};
    memset(regs_rows, 0, sizeof regs_rows);
    s.cpu = 1;
    s.fill_lr[0] = 0xd0600000000000a1ULL; /* active + pending, group 1, priority 0x60, INTID 161 */
    s.fold_lr[0] = 0xd0600000000000a1ULL;
    s.fill_lr[1] = 0x909000000000001bULL; /* an active PPI 27 */
    el2_vcpu_regs_write(&regs_rows[1], &s);
    mbox.el2_vregs = EL2REGS_BASE;
    mbox.el2_vcpu_count = 2;

    t = qrcmd_out("vgic dump 161");
    CHECK(strstr(t, "vgic: spi 161 en=1 edge prio=0x60 group=1 line=0 latched=1 sw_pending=0 repend=0 active=1 active_cpu=0 target=1 irouter=0x40001 "
                    "raise=7350 taken=6027 loaded_cpus=0x2\n"));
    CHECK(strstr(t, "vgic: vcpu1 lr0 fill=0xd0600000000000a1 fold=0xd0600000000000a1\n"));
    CHECK(!strstr(t, "lr1"));
    CHECK(last_is("OK"));
    t = qrcmd_out("vgic dump 5");
    CHECK(strstr(t, "vgic: vcpu0 sgi 5 prio=0x0 pending=0 active=0 repend=0 loaded=0\n"));
    CHECK(strstr(t, "vgic: vcpu1 sgi 5 prio=0x90 pending=1 active=0 repend=0 loaded=0\n"));
    t = qrcmd_out("vgic dump 27");
    CHECK(strstr(t, "vgic: vcpu0 ppi 27 en=1 level prio=0x0 line=1 latched=0 sw_pending=0 active=0 loaded=0\n"));
    CHECK(strstr(t, "vgic: vcpu1 lr1 fill=0x909000000000001b fold=0x0\n"));
    qrcmd_out("vgic dump 1024");
    CHECK(last_is("E01"));

    t = qrcmd_out("vgic stats");
    CHECK(strstr(t, "vgic: cpus 2 intids 1024 gicd_ctlr 0x12\n"));
    CHECK(strstr(t, "vgic: edges 7350 merged 3 repend 4 kept 2 level_pulse 5 unrouted 6\n"));
    CHECK(strstr(t, "vgic: retarget_busy 1 fold_foreign 8 active_foreign 9 eoicount_miss 10 lr_overflow 11\n"));
    CHECK(strstr(t, "vgic: vcpu1 lrs 2 of 8 (active 2 pending 1)\n"));
    CHECK(strstr(t, "vgic: spi 161 en=1 edge "));
    CHECK(!strstr(t, "vgic: spi 160 "));
    CHECK(last_is("OK"));
    mbox.el2_vgic = 0;
    mbox.el2_vregs = 0;
    mbox.el2_vcpu_count = 0;
}

TEST(mon_el2regs_prints_the_blocks_and_the_sgi_rings_newest_first) {
    const char *t;
    struct el2_vcpu_regs s = {0};

    start();
    mbox.main_stage = DBG_STAGE_IN_UEFI;
    memset(regs_rows, 0, sizeof regs_rows);
    mbox.el2_vregs = 0;
    mbox.el2_vcpu_count = 0;
    t = qrcmd_out("el2regs");
    CHECK(strstr(t, "el2regs: not resident\n"));

    s.cpu = 1;
    s.hcr = 0x32480002039ULL;
    s.vttbr = 0x10004c14000ULL;
    s.vpidr = 0x611f0640;
    s.vmpidr = 0x80040001;
    s.gpc = 0xfffff800c1c7fe48ULL;
    s.cntvct = 1000;
    s.sgi_lr = 10;
    s.sgi_taken = 6;
    s.sgi_kept = 2;
    s.fill_lr[0] = 0x9000000000000005ULL;
    s.fold_lr[0] = 0x5000000000000005ULL;
    s.tx_n = 9; /* wrapped: the newest is slot 0 */
    s.tx[0][0] = 5 | (1ULL << 8);
    s.tx[0][1] = 777;
    s.tx[7][0] = 5 | (0x3ULL << 16);
    s.tx[7][1] = 555;
    s.fold_n = 1;
    s.fold[0][0] = 5 | (1ULL << 8) | (1ULL << 16) | (1ULL << 17);
    s.fold[0][1] = 888;
    el2_vcpu_regs_write(&regs_rows[1], &s);
    s.cpu = 0;
    s.cntvct = 940;
    s.tx_n = 0;
    s.fold_n = 0;
    el2_vcpu_regs_write(&regs_rows[0], &s);
    mbox.el2_vregs = EL2REGS_BASE;
    mbox.el2_vcpu_count = 2;
    t = qrcmd_out("el2regs");
    CHECK(strstr(t, "vcpu0 regs: seq=2 hcr=0x32480002039 vttbr=0x10004c14000"));
    CHECK(strstr(t, "vcpu1 regs: seq=2 "));
    CHECK(strstr(t, "vpidr=0x611f0640 vmpidr=0x80040001"));
    CHECK(strstr(t, "vcpu1 guest: pc=0xfffff800c1c7fe48"));
    CHECK(strstr(t, "cntvct=940 cntvct_delta=0"));
    CHECK(strstr(t, "cntvct=1000 cntvct_delta=60"));
    CHECK(strstr(t, "vcpu1 model: sgi_pending=0x0 sgi_active=0x0 sgi_loaded=0x0 sgi_repend=0x0 sgi_lr=10 sgi_taken=6 sgi_kept=2\n"));
    CHECK(strstr(t, "vcpu1 lr0: fill=0x9000000000000005 fold=0x5000000000000005\n"));
    CHECK(strstr(t, "vcpu1 sgi_tx[-0]: intid=5 irm=1 list=0x0 t=777\n"));
    CHECK(strstr(t, "vcpu1 sgi_tx[-1]: intid=5 irm=0 list=0x3 t=555\n"));
    CHECK(strstr(t, "vcpu1 sgi_fold[-0]: intid=5 lr_state=1 loaded_pending=1 model_pending=1 t=888\n"));
    CHECK(!strstr(t, "vcpu0 sgi_tx"));
    CHECK(last_is("OK"));

    t = qrcmd_out("el2regs 1");
    CHECK(strstr(t, "vcpu1 regs:") && !strstr(t, "vcpu0 regs:"));
    CHECK(strstr(t, "cntvct=1000 cntvct_delta=0"));
    qrcmd_out("el2regs 99");
    CHECK(last_is("E01"));

    /* a block caught mid-write is busy, one never written says so */
    regs_rows[1].seq = 3;
    regs_rows[0].seq = 0;
    t = qrcmd_out("el2regs");
    CHECK(strstr(t, "vcpu0: not sampled yet\n"));
    CHECK(strstr(t, "vcpu1: busy\n"));
    mbox.el2_vregs = 0;
    mbox.el2_vcpu_count = 0;
}

TEST(el2_vcpu_regs_write_leaves_an_even_seq_and_every_word) {
    struct el2_vcpu_regs d = {0}, s = {0};
    const u64 *dw = (const u64 *)&d, *sw = (const u64 *)&s;

    for (u32 i = 1; i < sizeof s / 8; i++)
        ((u64 *)&s)[i] = 0x1000 + i; /* every body word distinct */
    el2_vcpu_regs_write(&d, &s);
    CHECK_EQ(d.seq, 2);
    CHECK(el2_vcpu_regs_stable(d.seq, d.seq));
    CHECK(!el2_vcpu_regs_stable(3, 3));
    CHECK(!el2_vcpu_regs_stable(2, 4));
    CHECK_EQ(d.cpu, s.cpu);
    for (u32 i = 1; i < sizeof s / 8; i++)
        CHECK_EQ(dw[i], sw[i]);
    el2_vcpu_regs_write(&d, &s);
    CHECK_EQ(d.seq, 4);
}

TEST(el2_vcpu_sum_write_leaves_an_even_seq_and_the_fields) {
    struct el2_vcpu_sum d = {0}, s = {.ticks = 9, .state = EL2_SUM_WFI, .split_ipa = 0x1000, .sgi_lr = 3, .sgi_taken = 2,
                                      .gpc = 0xfff0, .pend_wakes = 5, .actlr = 0x12, .actlr_readback = 0x22,
                                      .actlr_last_write = 0x10, .actlr_reads = 13, .actlr_writes = 14};

    el2_vcpu_sum_write(&d, &s);
    CHECK_EQ(d.seq, 2);
    CHECK(el2_vcpu_sum_stable(d.seq, d.seq));
    CHECK(!el2_vcpu_sum_stable(3, 3));
    CHECK(!el2_vcpu_sum_stable(2, 4));
    CHECK_EQ(d.ticks, 9);
    CHECK_EQ(d.split_ipa, 0x1000);
    CHECK_EQ(d.sgi_lr, 3);
    CHECK_EQ(d.sgi_taken, 2);
    CHECK_EQ(d.gpc, 0xfff0);
    CHECK_EQ(d.pend_wakes, 5);
    CHECK_EQ(d.actlr, 0x12);
    CHECK_EQ(d.actlr_readback, 0x22);
    CHECK_EQ(d.actlr_last_write, 0x10);
    CHECK_EQ(d.actlr_reads, 13);
    CHECK_EQ(d.actlr_writes, 14);
    el2_vcpu_sum_write(&d, &s);
    CHECK_EQ(d.seq, 4);
}

TEST(mon_el2_prints_the_lr_counters_and_the_exit_vmcr) {
    const char *t;

    start();
    mbox.main_stage = DBG_STAGE_IN_UEFI;
    mbox.el2_status = EL2ST_BASE;
    el2st = (struct el2_status){.magic = EL2_STATUS_MAGIC};
    el2st.vgic_lr_fill = 61;
    el2st.vgic_lr_fold = 62;
    el2st.vgic_lr_refill = 63;
    el2st.vgic_vmcr = 0x4f0e09ULL;
    t = qrcmd_out("el2");
    CHECK(strstr(t, "vgic_lr_fill: 61\n"));
    CHECK(strstr(t, "vgic_lr_fold: 62\n"));
    CHECK(strstr(t, "vgic_lr_refill: 63\n"));
    CHECK(strstr(t, "vgic_vmcr: 0x4f0e09\n"));
    CHECK(last_is("OK"));
}

TEST(mon_el2_prints_cntfrq_exit_classes_and_handler_time) {
    const char *t;

    start();
    mbox.main_stage = DBG_STAGE_IN_UEFI;
    mbox.el2_status = EL2ST_BASE;
    el2st = (struct el2_status){.magic = EL2_STATUS_MAGIC};
    el2st.cntfrq = 1000000000ULL;
    el2st.exit_count[EL2_EXIT_SYNC] = 71;
    el2st.exit_count[EL2_EXIT_IRQ] = 72;
    el2st.exit_count[EL2_EXIT_FIQ] = 73;
    el2st.exit_count[EL2_EXIT_SERR] = 74;
    el2st.exit_ec[0x16] = 75;
    el2st.exit_ec[0x24] = 76;
    el2st.exit_ticks[EL2_EXIT_SYNC] = 8100;
    el2st.exit_ticks[EL2_EXIT_IRQ] = 8200;
    el2st.exit_ticks[EL2_EXIT_FIQ] = 8300;
    el2st.exit_ticks[EL2_EXIT_SERR] = 8400;
    el2st.exit_ticks_max[EL2_EXIT_SYNC] = 910;
    el2st.exit_ticks_max[EL2_EXIT_IRQ] = 920;
    el2st.exit_ticks_max[EL2_EXIT_FIQ] = 930;
    el2st.exit_ticks_max[EL2_EXIT_SERR] = 940;
    el2st.wfi_ticks = 5550;
    t = qrcmd_out("el2");
    CHECK(strstr(t, "cntfrq: 1000000000\n"));
    CHECK(strstr(t, "exit_sync: 71\n"));
    CHECK(strstr(t, "exit_irq: 72\n"));
    CHECK(strstr(t, "exit_fiq: 73\n"));
    CHECK(strstr(t, "exit_serr: 74\n"));
    CHECK(strstr(t, "exit_ec_0x16: 75\n"));
    CHECK(strstr(t, "exit_ec_0x24: 76\n"));
    CHECK(!strstr(t, "exit_ec_0x18")); /* an EC that never fired is not listed */
    CHECK(strstr(t, "exit_ticks_sync: 8100\n"));
    CHECK(strstr(t, "exit_ticks_irq: 8200\n"));
    CHECK(strstr(t, "exit_ticks_fiq: 8300\n"));
    CHECK(strstr(t, "exit_ticks_serr: 8400\n"));
    CHECK(strstr(t, "exit_ticks_max_sync: 910\n"));
    CHECK(strstr(t, "exit_ticks_max_irq: 920\n"));
    CHECK(strstr(t, "exit_ticks_max_fiq: 930\n"));
    CHECK(strstr(t, "exit_ticks_max_serr: 940\n"));
    CHECK(strstr(t, "wfi_ticks: 5550\n"));
    CHECK(last_is("OK"));
}

TEST(mon_el2vgic_prints_vmcr_with_veoim_and_cntfrq) {
    const char *t;

    start();
    mbox.main_stage = DBG_STAGE_IN_UEFI;
    mbox.el2_status = EL2ST_BASE;
    el2st = (struct el2_status){.magic = EL2_STATUS_MAGIC};
    el2st.cntfrq = 1000000000ULL;
    el2st.vgic_vmcr = 0xf0000000ULL | BIT(1) | BIT(0); /* VPMR 0xf0, VENG1, VENG0 as the entry shadow starts */
    t = qrcmd_out("el2vgic");
    CHECK(strstr(t, "vmcr: 0xf0000003 veoim=0\n"));
    CHECK(strstr(t, "cntfrq: 1000000000\n"));
    el2st.vgic_vmcr |= BIT(9); /* VEOIM: EOIR only drops priority, DIR deactivates */
    t = qrcmd_out("el2vgic");
    CHECK(strstr(t, "vmcr: 0xf0000203 veoim=1\n"));
    CHECK(last_is("OK"));
}

TEST(mon_el2vgic_prints_the_exit_ring_and_the_second_ring_oldest_first) {
    const char *t;

    start();
    mbox.main_stage = DBG_STAGE_IN_UEFI;
    mbox.el2_status = EL2ST_BASE;
    el2st = (struct el2_status){.magic = EL2_STATUS_MAGIC};
    /* 18 exits recorded and 9 seconds sampled: both rings have wrapped, the labels are monotonic */
    el2st.exit_ring_total = 18;
    el2st.exit_ring[17 & 15] = (struct el2_exit_rec){.t = 900, .esr = 0x5a000010ULL, .elr = 0xfffff802aa000010ULL,
                                                     .cls = EL2_EXIT_SYNC};
    el2st.exit_ring[16 & 15] = (struct el2_exit_rec){.t = 800, .elr = 0xfffff802aa000008ULL, .cls = EL2_EXIT_IRQ};
    el2st.exit_ring[2 & 15] = (struct el2_exit_rec){.t = 100, .esr = 0x62000000ULL, .elr = 0x1000, .cls = EL2_EXIT_SERR};
    el2st.sec_total = 9;
    el2st.sec[8 & 7] = (struct el2_sec_rec){.t = 9000, .dt = 1000, .fiq_timer = 101, .ppi_inject = 102,
                                            .maint = 103, .lr_fill = 104, .lr_refill = 105, .irq_ignored = 0,
                                            .icc_trap = 0, .exits = 107, .handler_ticks = 108};
    el2st.sec[1 & 7].t = 2000;
    t = qrcmd_out("el2vgic");
    CHECK(strstr(t, "exits recorded: 18\n"));
    CHECK(strstr(t, "exit[17] t=900 sync ec=0x16 esr=0x5a000010 elr=0xfffff802aa000010\n"));
    CHECK(strstr(t, "exit[16] t=800 irq ec=0x0 esr=0x0 elr=0xfffff802aa000008\n"));
    CHECK(strstr(t, "exit[2] t=100 serr ec=0x18 esr=0x62000000 elr=0x1000\n"));
    CHECK(strstr(t, "seconds recorded: 9\n"));
    CHECK(strstr(t, "sec[8] t=9000 dt=1000 fiq=101 inject=102 maint=103 fill=104 refill=105 ignored=0 icc=0 "
                    "exits=107 ticks=108\n"));
    CHECK(strstr(t, "sec[1] t=2000 dt=0 "));
    CHECK(!strstr(t, "sec[0] ")); /* only the latest eight are printed */
    CHECK(!strstr(t, "exit[1] ")); /* only the latest sixteen */
    CHECK(last_is("OK"));
}

TEST(mon_el2_state_offsets_match_the_vector_asm) {
    /* el2_guest_asm.S addresses the frame, host_sp and the stack top by these; el2_guest.c asserts
     * the same at firmware build time, this catches a stale pair in the host build of a clean export */
    CHECK_EQ(offsetof(struct el2_vcpu, frame), 0);
    CHECK_EQ(offsetof(struct el2_frame, elr), EL2_FRAME_ELR);
    CHECK_EQ(offsetof(struct el2_vcpu, host_sp), EL2_STATE_HOST_SP);
    CHECK_EQ(offsetof(struct el2_vcpu, stack) + sizeof(((struct el2_vcpu *)0)->stack), EL2_STATE_STACK_TOP);
}

TEST(mon_vgic_icc_trace_classifies_sysreg_iss) {
    /* the ICC_EL1 register set at op1 0: PMR (CRn 4), the DIR/SGI block (CRm 11),
     * AP0R/AP1R (CRm 8/9) and the IAR/EOIR/CTLR/SRE/IGRPEN block (CRm 12) */
    const struct el2_sysreg_iss icc_pmr = {3, 0, 4, 6, 0, 0, true};
    const struct el2_sysreg_iss icc_igrpen1 = {3, 0, 12, 12, 7, 0, false};
    const struct el2_sysreg_iss icc_iar1 = {3, 0, 12, 12, 0, 0, true};
    const struct el2_sysreg_iss icc_sgi1r = {3, 0, 12, 11, 5, 0, false};
    const struct el2_sysreg_iss icc_asgi1r = {3, 0, 12, 11, 6, 0, false};
    const struct el2_sysreg_iss icc_sgi0r = {3, 0, 12, 11, 7, 0, false};
    const struct el2_sysreg_iss icc_ap1r0 = {3, 0, 12, 9, 0, 0, true};
    /* traps that are not ICC and must stay with the vbar/pmu filters */
    const struct el2_sysreg_iss vbar_write = {3, 0, 12, 0, 0, 0, false};
    const struct el2_sysreg_iss ttbr0_write = {3, 0, 2, 0, 0, 0, false};
    const struct el2_sysreg_iss pmccntr_read = {3, 3, 9, 13, 0, 0, true};
    const struct el2_sysreg_iss cnthctl_write = {3, 4, 14, 0, 0, 0, false}; /* EL1 cannot name it, decode still fills it */

    CHECK(el2_vgic_iss_is_icc(&icc_pmr));
    CHECK(el2_vgic_iss_is_icc(&icc_igrpen1));
    CHECK(el2_vgic_iss_is_icc(&icc_iar1));
    CHECK(el2_vgic_iss_is_icc(&icc_sgi1r));
    CHECK(el2_vgic_iss_is_icc(&icc_ap1r0));
    CHECK(!el2_vgic_iss_is_icc(&vbar_write));
    CHECK(!el2_vgic_iss_is_icc(&ttbr0_write));
    CHECK(!el2_vgic_iss_is_icc(&pmccntr_read)); /* op1 3, the EL0/EL1 common PMU register */
    CHECK(!el2_vgic_iss_is_icc(&cnthctl_write)); /* op1 4: not an EL1 register at all */

    /* the first ICC trap while the one-shot is armed is consumed; afterwards the same trap is unexpected */
    CHECK(el2_vgic_trace_classify(false, &icc_iar1) == EL2_VGIC_TRACE_CONSUME);
    CHECK(el2_vgic_trace_classify(false, &icc_igrpen1) == EL2_VGIC_TRACE_CONSUME);
    CHECK(el2_vgic_trace_classify(true, &icc_iar1) == EL2_VGIC_TRACE_UNEXPECTED);
    /* SGI1R write, the decode of the measured ESR 0x623a3016, is its own class: armed or not it
     * never consumes the one-shot and never counts as an unexpected ICC trap */
    CHECK(el2_vgic_trace_classify(false, &icc_sgi1r) == EL2_VGIC_TRACE_SGI);
    CHECK(el2_vgic_trace_classify(true, &icc_sgi1r) == EL2_VGIC_TRACE_SGI);
    /* the other SGI registers are not: ASGI1R (op2 6) and SGI0R (op2 7) */
    CHECK(el2_vgic_trace_classify(true, &icc_asgi1r) == EL2_VGIC_TRACE_UNEXPECTED);
    CHECK(el2_vgic_trace_classify(true, &icc_sgi0r) == EL2_VGIC_TRACE_UNEXPECTED);
    /* a non-ICC trap is never the trace's business, armed or not */
    CHECK(el2_vgic_trace_classify(false, &pmccntr_read) == EL2_VGIC_TRACE_IGNORE);
    CHECK(el2_vgic_trace_classify(true, &vbar_write) == EL2_VGIC_TRACE_IGNORE);
}

TEST(mon_el2brk_prints_the_brk_ring_newest_last) {
    const char *t;

    start();
    mbox.main_stage = DBG_STAGE_IN_UEFI;
    mbox.el2_status = EL2ST_BASE;
    el2st = (struct el2_status){.magic = EL2_STATUS_MAGIC};
    /* six BRKs taken: the ring keeps slots 2,3,0,1, printed oldest of the four first */
    el2st.brk_total = 6;
    el2st.brk[0].esr = 0xf20003e8ULL; /* EC 0x3c BRK, IL 1 */
    el2st.brk[0].elr = 0xfffff80110001000ULL;
    el2st.brk[0].far = 0xfffff80120002000ULL;
    el2st.brk[0].vec = 4;
    el2st.brk[0].vbar = 0xfffff80130003000ULL;
    el2st.brk[0].sp = 0xfffff80140004000ULL;
    el2st.brk[0].x0 = 0xaaa0;
    el2st.brk[0].x1 = 0xaaa1;
    el2st.brk[0].x2 = 0xaaa2;
    el2st.brk[0].x3 = 0xaaa3;
    el2st.brk[0].x30 = 0xaaa4;
    el2st.brk[2].esr = 0xf20007d0ULL;
    el2st.brk[2].elr = 0xfffff80110005000ULL;
    el2st.brk[2].vec = 4;
    el2st.brk[2].vbar = 0xfffff80130003000ULL;
    el2st.brk[2].x0 = 0xccc0;
    el2st.brk[2].x30 = 0xccc4;
    t = qrcmd_out("el2brk");
    CHECK(strstr(t, "el2brk: 6 total, 4 recorded\n"));
    /* chronological: [2], [3](unset), [0], [1](unset) */
    CHECK(strstr(t, "[2] esr=0xf20007d0 elr=0xfffff80110005000 far=0x0 vec=4 vbar=0xfffff80130003000 sp=0x0\n"));
    CHECK(strstr(t, "    x0=0xccc0 x1=0x0 x2=0x0 x3=0x0 x30=0xccc4\n"));
    CHECK(strstr(t, "[3] esr=0x0 elr=0x0 far=0x0 vec=0 vbar=0x0 sp=0x0\n"));
    /* slot 0 holds sequence number 4: the labels are monotonic, the slots rotate */
    CHECK(strstr(t, "[4] esr=0xf20003e8 elr=0xfffff80110001000 far=0xfffff80120002000 vec=4 vbar=0xfffff80130003000 sp=0xfffff80140004000\n"));
    CHECK(strstr(t, "    x0=0xaaa0 x1=0xaaa1 x2=0xaaa2 x3=0xaaa3 x30=0xaaa4\n"));
    CHECK(last_is("OK"));
}

TEST(mon_el2vgic_prints_the_mmio_ring_chronological_with_values) {
    const char *t;
    struct el2_vgic_mmio_rec *r;

    start();
    mbox.main_stage = DBG_STAGE_IN_UEFI;
    mbox.el2_status = EL2ST_BASE;
    el2st = (struct el2_status){.magic = EL2_STATUS_MAGIC};
    el2st.vgic_mmio_read = 11;
    el2st.vgic_mmio_write = 12;
    el2st.vgic_mmio_reject = 13;
    el2st.vgic_mmio_last = 0x8;
    el2st.vgic_icc_trap = 0;
    /* ten accesses taken: the ring keeps slots 2..7,0,1, printed oldest first with
       monotonic sequence labels; slot 4 is a 64-bit GICR_TYPER read, slot 5 a rejection */
    el2st.vgic_mmio_total = 10;
    r = &el2st.vgic_mmio_ring[4];
    r->off = 0x8;
    r->val = 0x40001bULL; /* GICR_TYPER: affinity 0x40000, Last, PZP-less */
    r->size = 8;
    r->read = 1;
    r->elr = 0xfffff804076b0a80ULL; /* the instruction that read the TYPER */
    r = &el2st.vgic_mmio_ring[5];
    r->off = 0xffe8;
    r->val = 0;
    r->size = 4;
    r->read = 1;
    r->rejected = 1;
    r->elr = 0xfffff804076b0a90ULL;
    r = &el2st.vgic_mmio_ring[0];
    r->off = 0xffe8;
    r->val = 0x3b;
    r->size = 4;
    r->read = 1;
    r->elr = 0xfffff804076b0a70ULL;
    t = qrcmd_out("el2vgic");
    CHECK(strstr(t, "el2vgic: read=11 write=12 reject=13 icc_trap=0 recorded=10\n"));
    CHECK(strstr(t, "[2] off=0x0 val=0x0 size=0 write elr=0x0\n"));  /* rotated-in, untouched slot */
    CHECK(strstr(t, "[4] off=0x8 val=0x40001b size=8 read elr=0xfffff804076b0a80\n")); /* the 64-bit TYPER */
    CHECK(strstr(t, "[5] off=0xffe8 val=0x0 size=4 read rejected elr=0xfffff804076b0a90\n")); /* the rejection */
    CHECK(strstr(t, "[8] off=0xffe8 val=0x3b size=4 read elr=0xfffff804076b0a70\n"));       /* slot 0 holds seq 8 */
    CHECK(last_is("OK"));
}

TEST(mon_guest_sync_forward_slot_follows_the_interrupted_mode) {
    /* the synchronous entry of the guest VBAR the architecture picks: current EL with SP0 (0x000)
     * from EL1t, current EL with SPx (0x200) from EL1h, lower EL AArch64 (0x400) from EL0 */
    CHECK_EQ(el2_guest_sync_slot(SPSR_M_EL1T) * 0x80, 0x000);
    CHECK_EQ(el2_guest_sync_slot(SPSR_M_EL1H) * 0x80, 0x200);
    CHECK_EQ(el2_guest_sync_slot(SPSR_M_EL0) * 0x80, 0x400);
    CHECK_EQ(el2_guest_sync_slot(SPSR_D | SPSR_I | SPSR_M_EL1H), 4); /* only M[3:0] counts */
}

TEST(mon_guest_sync_forward_esr_is_ec25_from_el1_and_ec24_from_el0) {
    const u64 esr = 0x92000047ULL; /* EC 0x24: a data abort from a lower EL, ISS/DFSC below */
    const u64 fwd = el2_guest_sync_fwd_esr(esr, SPSR_M_EL1H);

    /* from EL1 the abort is taken without a level change: EC 0x24 becomes 0x25 */
    CHECK((fwd & ESR_EC) == ((u64)ESR_EC_DABORT << 26));
    CHECK((fwd & ~ESR_EC) == (esr & ~ESR_EC)); /* ISS, DFSC and everything else unchanged */
    CHECK(el2_guest_sync_fwd_esr(esr, SPSR_M_EL1T) == fwd);
    /* from EL0 it is still taken from a lower EL */
    CHECK(el2_guest_sync_fwd_esr(esr, SPSR_M_EL0) == esr);
}

TEST(mon_el2_prints_vbar_history_only_while_populated) {
    const char *t;

    start();
    mbox.main_stage = DBG_STAGE_IN_UEFI;
    mbox.el2_status = EL2ST_BASE;
    el2st = (struct el2_status){.magic = EL2_STATUS_MAGIC};
#ifdef EL2_STATUS_HAS_VBAR_HISTORY
    el2st.s2_vbar_history_pos = 2;
    el2st.s2_vbar_history[0] = 0x1005e879800ULL;
    el2st.s2_vbar_history[1] = 0x10047cc8000ULL;
    el2st.s2_vbar_history[2] = 0xdeadbeefULL;
#endif
    t = qrcmd_out("el2");
    CHECK(strstr(t, "s2_vbar_history_pos: 2\n"));
    CHECK(strstr(t, "s2_vbar_history[0]: 0x1005e879800\n"));
    CHECK(strstr(t, "s2_vbar_history[1]: 0x10047cc8000\n"));
    CHECK(!strstr(t, "s2_vbar_history[2]:"));
    CHECK(last_is("OK"));
}

TEST(mon_el2_bad_magic_prints_no_counters) {
    const char *t;

    start();
    mbox.el2_status = EL2ST_BASE;
    el2st = (struct el2_status){.magic = 0x1234, .ticks = 99};
    t = qrcmd_out("el2");
    CHECK(strstr(t, "el2: bad magic 0x1234\n"));
    CHECK(!strstr(t, "ticks"));
}

TEST(mon_cpus) {
    start();
    mbox.cfg.ncpus = 3;
    mbox.cfg.boot_cpu = 0;
    mbox.cfg.dbg_cpu = 2;
    mbox.cfg.cpu_mpidr[1] = 1;
    mbox.cfg.cpu_mpidr[2] = 0x100;
    CHECK_STR(qrcmd_out("cpus"), "cpu0 mpidr 0x0 boot\ncpu1 mpidr 0x1\ncpu2 mpidr 0x100 reserved (debug)\n");
}

TEST(mon_rd32_ok_and_fault) {
    start();
    memcpy(membuf, "\x47\x55\x44\x31", 4);
    CHECK_STR(qrcmd_out("rd32 0x20000000"), "0x31445547\n");
    CHECK(last_is("OK"));
    fake_mem_fault(MEM_BASE + 0x800, 0x100);
    CHECK(strstr(qrcmd_out("rd32 0x20000800"), "fault ESR 0x96000005"));
    CHECK(last_is("E01"));
}

TEST(mon_wr16_width_exact) {
    start();
    memset(membuf, 0xff, 8);
    CHECK_STR(qrcmd_out("wr16 0x20000002 0x1234"), "OK\n");
    CHECK_MEM(membuf, "\xff\xff\x34\x12\xff\xff\xff\xff", 8);
}

/* The exec pool is 0x20000100..0x20000200 here: a write that starts inside it and runs past the end (or starts below it and runs in) would
 * overwrite heap data next to the pool, so it is refused; writes wholly inside or wholly outside it are ordinary guarded writes. */
TEST(mon_wr_that_straddles_the_exec_pool_is_refused) {
    start();
    mbox.exec_pool = 0x20000100ULL;
    mbox.exec_pool_size = 0x100;
    memset(membuf, 0xff, 0x400);
    CHECK(strstr(qrcmd_out("wr64 0x200001fc 0x1122334455667788"), "exec pool"));
    CHECK(last_is("E01"));
    CHECK(strstr(qrcmd_out("wr32 0x200000fe 0x11223344"), "exec pool"));
    CHECK_MEM(membuf + 0x1fc, "\xff\xff\xff\xff\xff\xff\xff\xff", 8);
    CHECK_MEM(membuf + 0xfe, "\xff\xff\xff\xff", 4);
    CHECK_STR(qrcmd_out("wr32 0x200001fc 0x11223344"), "OK\n"); /* the last word of the pool */
    CHECK_STR(qrcmd_out("wr32 0x200000fc 0x11223344"), "OK\n"); /* the word below it */
    CHECK_STR(qrcmd_out("wr32 0x20000200 0x11223344"), "OK\n"); /* the word above it */
    CHECK_MEM(membuf + 0x1fc, "\x44\x33\x22\x11", 4);
    mbox.exec_pool = 0;
    mbox.exec_pool_size = 0; /* no pool: nothing is bounded */
    CHECK_STR(qrcmd_out("wr64 0x200001fc 0x1122334455667788"), "OK\n");
}

/* 0x1100 bytes from 0xf00 cross the 4 KiB read chunk; the value is zlib.crc32 of the same bytes in Python.
 * It stays clear of 0x800..0x900, which mon_rd32_ok_and_fault leaves faulting. */
TEST(mon_crc32_over_dram) {
    start();
    for (u32 i = 0; i < sizeof membuf; i++)
        membuf[i] = i * 7 + 1;
    CHECK_STR(qrcmd_out("crc32 0x20000f00 0x1100"), "crc32 0xd6cc8386 len 0x1100\n");
}




TEST(mon_kis_tadfu_prints_the_sink_counters_and_reset_clears_them) {
    start();
    CHECK_STR(qrcmd_out("kis tadfu"),
              "tadfu: paws=0 bytes=0 crc=0x00000000 ms=0 rate=0 addr=0x0..0x0 complete=0 bad=0 maxlen=0\n"
              "tadfu: pcr=0 par=0 pcw=0 pcw_reg=0x0 pcw_val=0x0 good=0 open=0\n"
              "tadfu: window=0x0+0x0 written=0 refused=0 refused_bytes=0 werr=0 err=0x0 ready=1 limit=0\n"
              "tadfu: echoq=0 max=0 dropped=0 deferred=0 drop_busy=0 send_err=0 bad_len=0 skipped=0\n"
              "tadfu: push=0 state=none paws=0 bytes=0 written=0 refused=0 crc=0x00000000 ms=0 rate=0 span=0x0..0x0\n");
    dbg_sideload_set_window(&kis.tadfu, 0x10006200000ull, 0x4000000ull);
    kis.tadfu.s = (struct dbg_sideload_stats){.paws = 64, .good = 64, .bytes = 1048576, .crc = 0xdeadbeef, .first = 1000,
                                           .last = 11000, .addr_min = 0x10006200000ull, .addr_max = 0x100062fc000ull,
                                           .complete = true, .bad = 2, .maxlen = 16384, .pcr = 5, .pcw = 1,
                                           .pcw_reg = 0x103, .pcw_val = 0x4000, .refused = 3, .refused_bytes = 48000,
                                           .written = 1000000};
    kis.tadfu.push = (struct dbg_sideload_push){.id = 2, .paws = 61, .refused = 3, .bytes = 1000000, .written = 951568,
                                             .refused_bytes = 48000, .crc = 0xcafef00d, .lo = 0x10006200000ull,
                                             .hi = 0x100062e8f10ull, .first = 2000, .last = 7000, .done = true};
    /* 1000 ticks a ms: 10 ms, and 1048576 bytes in 10 ms is 104857600 bytes a second; the push's 5 ms for 1000000 bytes 200000000 */
    CHECK_STR(qrcmd_out("kis tadfu"),
              "tadfu: paws=64 bytes=1048576 crc=0xdeadbeef ms=10 rate=104857600 addr=0x10006200000..0x100062fc000 complete=1 bad=2 "
              "maxlen=16384\n"
              "tadfu: pcr=5 par=0 pcw=1 pcw_reg=0x103 pcw_val=0x4000 good=64 open=0\n"
              "tadfu: window=0x10006200000+0x4000000 written=1000000 refused=3 refused_bytes=48000 werr=0 err=0x0 ready=1 limit=0\n"
              "tadfu: echoq=0 max=0 dropped=0 deferred=0 drop_busy=0 send_err=0 bad_len=0 skipped=0\n"
              "tadfu: push=2 state=done paws=61 bytes=1000000 written=951568 refused=3 crc=0xcafef00d ms=5 rate=200000000 "
              "span=0x10006200000..0x100062e8f10\n");
    CHECK_EQ(kis.tadfu.s.bytes, 1048576); /* printing changes nothing */
    CHECK(strstr(qrcmd_out("kis tadfu reset"), "tadfu: paws=0 bytes=0 crc=0x00000000 ms=0 rate=0 addr=0x0..0x0 complete=0 bad=0 maxlen=0\n"));
    CHECK_EQ(kis.tadfu.s.paws, 0);
    CHECK_EQ(kis.tadfu.s.bytes, 0);
    CHECK_EQ(kis.tadfu.s.complete, 0);
    CHECK_EQ(kis.tadfu.push.id, 0);
    CHECK_EQ(kis.tadfu.win.size, 0x4000000ull); /* reset keeps the window */
    CHECK(strstr(qrcmd_out("kis tadfu"), "tadfu: window=0x10006200000+0x4000000 written=0 refused=0 refused_bytes=0 werr=0 err=0x0 ready=1 limit=0\n"));
    CHECK(strstr(qrcmd_out("kis tadfu bogus"), "bad arguments"));
    CHECK(strstr(qrcmd_out("kis tadfu reset now"), "bad arguments"));
    /* the rate limit: set before a push, shown in the output, kept by reset, 0 lifts it */
    CHECK(strstr(qrcmd_out("kis tadfu rate 5000"), " ready=1 limit=5000\n"));
    CHECK_EQ(kis.tadfu.rate_kbs, 5000);
    CHECK(strstr(qrcmd_out("kis tadfu reset"), " limit=5000\n"));
    CHECK(strstr(qrcmd_out("kis tadfu"), " limit=5000\n"));
    CHECK(strstr(qrcmd_out("kis tadfu rate 0"), " limit=0\n"));
    CHECK(strstr(qrcmd_out("kis tadfu rate 0x2710"), " limit=10000\n"));
    CHECK(strstr(qrcmd_out("kis tadfu rate"), "bad arguments"));
    CHECK(strstr(qrcmd_out("kis tadfu rate x"), "bad arguments"));
    CHECK(strstr(qrcmd_out("kis tadfu rate 1000001"), "bad arguments")); /* a limit above 1 GB/s is a typo */
    CHECK(strstr(qrcmd_out("kis tadfu rate 5 6"), "bad arguments"));
    CHECK(strstr(qrcmd_out("kis tadfu reset 5"), "bad arguments"));
    CHECK_EQ(kis.tadfu.rate_kbs, 10000); /* a refused line changed nothing */
}







TEST(mon_crc32_outside_dram_refused) {
    start();
    CHECK(strstr(qrcmd_out("crc32 0x8 16"), "range is not DRAM"));
}

/* A framebuffer the debug core can see: depth is boot_args' (flags above the low byte), the pixels flat. */
static void fb_up(u32 depth, u32 px)
{
    mbox.cfg.dram[2] = (struct dbg_dram_range){FB_BASE, sizeof fbuf};
    mbox.cfg.n_dram = 3;
    mbox.cfg.fb_base = FB_BASE;
    mbox.cfg.fb_stride = FB_STRIDE;
    mbox.cfg.fb_width = 36;
    mbox.cfg.fb_height = 18;
    mbox.cfg.fb_depth = depth;
    for (u32 i = 0; i < sizeof fbuf / 4; i++)
        fbuf[i] = px;
}

/* 36 x 18 at scale 6 is 6 x 3 pixels, all 0xfc08: one run of 18 (0x80 + 16), 3 bytes; the crc32 is zlib's over
 * 90 08 fc. The depth carries the retina flag, which is not a bit of the format. */
TEST(mon_fbshot_reply_and_buffer) {
    start();
    fb_up(0x10000 | 30, 0x3ff80100);
    CHECK_STR(qrcmd_out("fbshot"),
              "fbshot: w=6 h=3 fmt=rgb565-rle scale=6 bytes=3 addr=0x10023250000 crc32=0x7e8055dd\n");
    CHECK_MEM(shotbuf, "\x90\x08\xfc", 3);
    CHECK(fake_mem_civac_covers((void *)(FB_BASE + 3 * FB_STRIDE + 3 * 4), 4)); /* the sampled row is evicted first */
}

TEST(mon_fbshot_scale_argument) {
    start();
    fb_up(32, 0);
    CHECK(strstr(qrcmd_out("fbshot 2"), "w=18 h=9 fmt=rgb565-rle scale=2 "));
    CHECK(strstr(qrcmd_out("fbshot 1"), "bad arguments"));
    CHECK(strstr(qrcmd_out("fbshot 17"), "bad arguments"));
}

TEST(mon_fbshot_no_framebuffer_refused) {
    start();
    fb_up(32, 0);
    mbox.cfg.fb_base = 0; /* dbg_republish_fb is changing the geometry */
    CHECK(strstr(qrcmd_out("fbshot"), "no framebuffer"));
}

TEST(mon_fbshot_unsupported_depth_refused) {
    start();
    fb_up(16, 0);
    CHECK(strstr(qrcmd_out("fbshot"), "depth 0x10 is not 30 or 32"));
}

TEST(mon_fbshot_output_too_big_refused) {
    start();
    fb_up(32, 0);
    mon.env.shot_size = 2; /* a run is 3 bytes */
    CHECK(strstr(qrcmd_out("fbshot"), "does not fit 2 bytes, use a larger scale"));
}

TEST(mon_fbshot_shadow_refused_without_a_shadow) {
    start();
    fb_up(0x10000 | 30, 0);
    CHECK(strstr(qrcmd_out("fbshot shadow"), "fbshot: no shadow framebuffer\n"));
    CHECK(last_is("E01"));
}

/* A 4 x 4 red picture two ways: the shadow (x8r8g8b8, packed) and the scanout (x2r10g10b10, stride 16) encode to
 * the same 2 x 2 picture, one run of 4 (0x82) of 0xf800, so the same crc32 (zlib's over 82 00 f8): what the
 * hardware gate's fbconv-crc-match compares. */
TEST(mon_fbshot_shadow_matches_the_converted_scanout) {
    const char *crc = "fbshot: w=2 h=2 fmt=rgb565-rle scale=2 bytes=3 addr=0x10023250000 crc32=0xae966cd2\n";

    start();
    fb_up(0x10000 | 30, 0x3ff00000);
    mbox.cfg.fb_width = 4;
    mbox.cfg.fb_height = 4;
    mbox.cfg.fb_stride = 16;
    for (u32 i = 0; i < 16; i++)
        shadowbuf[i] = 0x00ff0000;
    mbox.fb_shadow = SHADOW_BASE;
    CHECK_STR(qrcmd_out("fbshot shadow 2"), crc);
    CHECK_STR(qrcmd_out("fbshot 2"), crc);
}

/* The shadow is packed x8r8g8b8 whatever the scanout is: its depth and stride are not the shadow's. */
TEST(mon_fbshot_shadow_ignores_the_scanout_format) {
    start();
    fb_up(16, 0);
    mbox.cfg.fb_width = 4;
    mbox.cfg.fb_height = 4;
    mbox.cfg.fb_stride = 8;
    mbox.fb_shadow = SHADOW_BASE;
    CHECK(strstr(qrcmd_out("fbshot shadow 2"), "fbshot: w=2 h=2 fmt=rgb565-rle scale=2 "));
    CHECK(strstr(qrcmd_out("fbshot 2"), "depth 0x10 is not 30 or 32"));
}

TEST(mon_fbshot_gop_refused_without_a_zero_copy_gop) {
    start();
    fb_up(0x10000 | 30, 0);
    CHECK(strstr(qrcmd_out("fbshot gop"), "fbshot: no zero-copy GOP\n"));
    CHECK(last_is("E01"));
}

/* The zero-copy GOP is the packed BGRA buffer the DCP scans, read like the shadow: depth and stride of the iBoot
 * scanout do not describe it. The same red 4 x 4 picture gives the shadow's crc. */
TEST(mon_fbshot_gop_reads_zc_fb_as_packed_bgra) {
    start();
    fb_up(16, 0);
    mbox.cfg.fb_width = 4;
    mbox.cfg.fb_height = 4;
    mbox.cfg.fb_stride = 8;
    for (u32 i = 0; i < 16; i++)
        shadowbuf[i] = 0xffff0000;
    mbox.zc_fb = SHADOW_BASE;
    mbox.zc_state = 1;
    CHECK_STR(qrcmd_out("fbshot gop 2"),
              "fbshot: w=2 h=2 fmt=rgb565-rle scale=2 bytes=3 addr=0x10023250000 crc32=0xae966cd2\n");
    CHECK(strstr(qrcmd_out("fbshot 2"), "depth 0x10 is not 30 or 32"));
}

TEST(mon_log_tail) {
    start();
    ring_write("abc\ndef\n");
    CHECK_STR(qrcmd_out("log 4"), "def\n");
    CHECK_STR(qrcmd_out("log"), "abc\ndef\n");
}

TEST(mon_log_verbose_switches_one_subsystem_at_a_time) {
    start();
    lv_word = 0;
    mbox.log_verbose = LV_BASE;
    CHECK_STR(qrcmd_out("log verbose"), "log: verbose mtp=off usb=off dockch=off\n");
    CHECK_STR(qrcmd_out("log verbose mtp on"), "log: verbose mtp=on usb=off dockch=off\n");
    CHECK_EQ(lv_word, LV_MTP);
    CHECK_STR(qrcmd_out("log verbose usb on"), "log: verbose mtp=on usb=on dockch=off\n");
    CHECK_STR(qrcmd_out("log verbose mtp off"), "log: verbose mtp=off usb=on dockch=off\n");
    CHECK_EQ(lv_word, LV_USB);
    CHECK_STR(qrcmd_out("log verbose dockch on"), "log: verbose mtp=off usb=on dockch=on\n");
    CHECK_STR(qrcmd_out("log verbose usb off"), "log: verbose mtp=off usb=off dockch=on\n");
    CHECK_EQ(lv_word, LV_DOCKCH);
    CHECK_STR(qrcmd_out("log verbose all on"), "log: verbose mtp=on usb=on dockch=on\n");
    CHECK_STR(qrcmd_out("log verbose all off"), "log: verbose mtp=off usb=off dockch=off\n");
    CHECK_EQ(lv_word, 0);
}

TEST(mon_log_verbose_refuses_what_it_does_not_know) {
    start();
    lv_word = 0;
    mbox.log_verbose = LV_BASE;
    CHECK(strstr(qrcmd_out("log verbose nope on"), "bad arguments"));
    CHECK(strstr(qrcmd_out("log verbose mtp maybe"), "bad arguments"));
    CHECK(strstr(qrcmd_out("log verbose mtp"), "bad arguments"));
    CHECK(strstr(qrcmd_out("log verbose mtp on extra"), "bad arguments"));
    CHECK_EQ(lv_word, 0);
    mbox.log_verbose = 0; /* the main core published no mask */
    CHECK(strstr(qrcmd_out("log verbose mtp on"), "no verbose mask"));
}

TEST(mon_dbglog_tail) {
    start();
    dbg_trace("kis rx probe line");
    CHECK(strstr(qrcmd_out("dbglog"), "kis rx probe line\n"));
}

TEST(mon_wdt_registers) {
    start();
    redisarm = 2;
    wdt_reg[0x0c / 4] = 1;
    wdt_reg[0x100 / 4] = 0x1234;
    CHECK_STR(qrcmd_out("wdt"), "wdt: armed=1 redisarm=2 ctrl=0x1 aon=0x0 apcfg=0x1234 tick=0\n");
}

/* `reboot` is the watchdog alone in an image without the platform restart (SMC_RESTART and the guard requests); the group mon_restart tests the other one. `reboot wdt` is it in every image. */
#if !(defined(SMC_RESTART) && defined(CPUPERF_RAISE))
#define REBOOT_WDT "reboot"
#else
#define REBOOT_WDT "reboot wdt"
#endif

TEST(mon_reboot_wdt_sequence) {
    start();
    CHECK_STR(qrcmd_out(REBOOT_WDT), "rebooting\n");
    CHECK_EQ(nwdt_writes, 0); /* the answer goes out first */
    tick(99);
    CHECK_EQ(nwdt_writes, 0);
    tick(1);
    CHECK_EQ(nwdt_writes, 3);
    CHECK(wdt_writes[0].off == WDT_B0_TIMEOUT1 && wdt_writes[0].val == 0x100000);
    CHECK(wdt_writes[1].off == WDT_B0_CMD1 && wdt_writes[1].val == 0);
    CHECK(wdt_writes[2].off == WDT_B0_GO && wdt_writes[2].val == 4);
}

TEST(mon_reboot_wdt_argument_is_the_old_reboot_and_anything_else_is_refused) {
    start();
    CHECK_STR(qrcmd_out("reboot wdt"), "rebooting\n");
    tick(100);
    CHECK_EQ(nwdt_writes, 3);
    start();
    CHECK(strstr(qrcmd_out("reboot now"), "bad arguments"));
    CHECK(strstr(qrcmd_out("reboot wdt wdt"), "bad arguments"));
    tick(1000);
    CHECK_EQ(nwdt_writes, 0); /* a refused command arms nothing */
}

TEST(mon_usb_reset_restarts_after_100ms) {
    struct dbg_dwc3_cfg cfg = {.regs = FAKE_DWC3_BASE,
                               .iova_base = DBG_IOVA_BASE_DEFAULT,
                               .dma = dma,
                               .dma_size = sizeof dma,
                               .tun = &dbg_cfgpage_default.tun};

    start();
    fake_dwc3_reset(dma, cfg.iova_base, cfg.dma_size);
    CHECK_EQ(dwc3_init(&usb, &cfg, fake_now), 0);
    fake_dwc3_attach(&usb);
    fdw.run_stop_clear_allowed = true;
    CHECK_STR(qrcmd_out("usb reset"), "usb: restarting\n");
    tick(99);
    CHECK_EQ(usb.stats.restarts, 0);
    tick(1);
    CHECK_EQ(usb.stats.restarts, 1);
}

TEST(mon_usb_reset_traces_a_failed_restart) {
    struct dbg_dwc3_cfg cfg = {.regs = FAKE_DWC3_BASE,
                               .iova_base = DBG_IOVA_BASE_DEFAULT,
                               .dma = dma,
                               .dma_size = sizeof dma,
                               .tun = &dbg_cfgpage_default.tun};

    start();
    fake_dwc3_reset(dma, cfg.iova_base, cfg.dma_size);
    CHECK_EQ(dwc3_init(&usb, &cfg, fake_now), 0);
    fake_dwc3_attach(&usb);
    fdw.run_stop_clear_allowed = true;
    CHECK_STR(qrcmd_out("usb reset"), "usb: restarting\n");
    fdw.csftrst_stuck = true;
    tick(100);
    CHECK(strstr(qrcmd_out("dbglog"), "mon: usb reset failed"));
}

TEST(mon_call_args_reach_the_mailbox) {
    start();
    qrcmd_send("call 0x1000 1 2 -t 100");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_CALL);
    CHECK_EQ(mbox.req_arg[0], 0x1000);
    CHECK_EQ(mbox.req_arg[1], 1);
    CHECK_EQ(mbox.req_arg[2], 2);
    CHECK_EQ(mbox.req_arg[3], 0); /* -t and its value are not arguments */
}

TEST(mon_nvram_and_bootvol_post_main_commands_and_return_long_text) {
    static char longtext[1800];
    char *o = longtext;
    const char *got;

    for (int i = 0; i < 40; i++)
        o += sprintf(o, "bank%02d: v3 gen=%d state=0x01 size=0x10000\n", i, i); /* 40 lines, about 1.7 KiB */
    start();
    qrcmd_send("nvram");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_NVRAM);
    answer_mbox(0, longtext);
    got = collect(drain());
    CHECK(strstr(got, "bank00: v3"));
    CHECK(strstr(got, "bank39: v3 gen=39")); /* the tail of a text well past 256 bytes */
    CHECK(last_is("OK"));

    qrcmd_send("bootvol");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_BOOTVOL);
    answer_mbox(-1, "bootvol: nvme not available");
    CHECK(strstr(collect(drain()), "bootvol: nvme not available"));
    CHECK(last_is("E01"));
    CHECK(strstr(qrcmd_out("nvram extra"), "bad arguments")); /* neither takes arguments */
}

TEST(mon_pmu_errcount_posts_a_main_command_and_takes_no_arguments) {
    start();
    qrcmd_send("pmu errcount");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_PMU_ERRCOUNT);
    answer_mbox(0, "pmu: boot error counter 0 (spmi spmi-abbeyL1 reg 0xe off 0xf802); this boot: reset at debug hold up\n");
    CHECK(strstr(collect(drain()), "pmu: boot error counter 0 (spmi spmi-abbeyL1 reg 0xe off 0xf802)"));
    CHECK(last_is("OK"));

    qrcmd_send("pmu errcount");
    answer_mbox(-1, "pmu: boot error counter unavailable: no primary SPMI PMU");
    CHECK(strstr(collect(drain()), "unavailable: no primary SPMI PMU"));
    CHECK(last_is("E01"));
    CHECK(strstr(qrcmd_out("pmu errcount 0"), "bad arguments")); /* a read only command: no value to write */
}

TEST(mon_hpm_posts_a_main_command_and_takes_no_arguments) {
    start();
    qrcmd_send("hpm");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_HPM);
    answer_mbox(0, "hpm: hpm0 status=0db20c1000 data=1000000000 mode=APP plug=1 usb2=1 usb3=0 dp=0 tbt=0 ufp=0 power_state=0x00 claim=00000000 cc_only=0\n");
    CHECK(strstr(collect(drain()), "hpm: hpm0 status=0db20c1000 data=1000000000 mode=APP"));
    CHECK(last_is("OK"));

    qrcmd_send("hpm");
    answer_mbox(-1, "hpm: hpm0 unavailable: did not open (rc -3)\n");
    CHECK(strstr(collect(drain()), "unavailable: did not open"));
    CHECK(last_is("E01"));
    CHECK(strstr(qrcmd_out("hpm rearm"), "bad arguments")); /* read only: nothing to ask it to do */
}

TEST(mon_hpm_vdm_posts_its_own_main_command_and_takes_no_arguments) {
    start();
    qrcmd_send("hpm vdm");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_HPM_VDM);
    answer_mbox(0, "hpm vdm: 0x4f len=00 raw=000000000000000000 seq=0 sop=0 n=0\n");
    CHECK(strstr(collect(drain()), "hpm vdm: 0x4f len=00"));
    CHECK(last_is("OK"));
    CHECK(strstr(qrcmd_out("hpm vdm 1"), "bad arguments"));
}

TEST(mon_usb_and_ms_show_the_link_counters_the_console_watch_prints) {
    const char *t;

    start();
    usb.stats.restarts = 3;
    usb.reenum_tries = 2;
    usb.cmd_fail = 1;
    usb.stats.evt_overflow = 4;
    usb.link_state = 3;
    t = qrcmd_out("usb");
    CHECK(strstr(t, " link=3 reenum=2 cmd_fail=1\n"));
    CHECK(strstr(t, "restarts=3"));
    mbox.el2_status = mbox.el2_vcpus = mbox.vinput = 0; /* no guest */
    mbox.el2_vcpu_count = 0;
    t = qrcmd_out("ms");
    CHECK(strstr(t, " up="));
    CHECK(strstr(t, " usb=0/3/2/1/4/3 off=0 vcpus=")); /* configured/restarts/reenum/cmd_fail/lost/link, then off */
}

TEST(mon_obset_posts_a_main_command_and_returns_its_text) {
    start();
    qrcmd_send("obset");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_OBSET);
    answer_mbox(0, "obset: store=ok gen=187 recs=43 guid=FD403708-AA82-4678-8ABD-058176114E5A\nobset: unknown=0\n");
    CHECK(strstr(collect(drain()), "obset: store=ok gen=187 recs=43"));
    CHECK(last_is("OK"));
    CHECK(strstr(qrcmd_out("obset extra"), "bad arguments")); /* a name needs a value */
    CHECK(strstr(qrcmd_out("obset a b 1 2"), "bad arguments"));
    CHECK(strstr(qrcmd_out("obset ob-autoboot 0 zz"), "bad arguments"));
}

TEST(mon_obset_write_posts_name_value_and_token) {
    char long_cmd[200];

    start();
    qrcmd_send("obset ob-autoboot 0");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_OBSET);
    CHECK_STR(mbox.req_text, "ob-autoboot 0");
    CHECK_EQ(mbox.req_arg[0], 0); /* a plan */
    answer_mbox(0, "obset: nothing written. To write it: obset ob-autoboot 0 0x1234abcd");
    CHECK(strstr(collect(drain()), "obset ob-autoboot 0 0x1234abcd"));
    CHECK(last_is("OK"));

    qrcmd_send("obset ob-autoboot 0 0x1234abcd");
    CHECK_STR(mbox.req_text, "ob-autoboot 0");
    CHECK_EQ(mbox.req_arg[0], 0x1234abcd);
    answer_mbox(0, "obset: written and verified");
    CHECK(strstr(collect(drain()), "written and verified"));
    CHECK(last_is("OK"));

    qrcmd_send("obset ob-default -d");
    CHECK_STR(mbox.req_text, "ob-default -d");
    answer_mbox(0, "obset: ob-default deleted");
    CHECK(strstr(collect(drain()), "deleted"));

    memset(long_cmd, 0, sizeof long_cmd);
    strcpy(long_cmd, "obset ob-default ");
    memset(long_cmd + strlen(long_cmd), 'v', 120); /* name + value do not fit the request text */
    CHECK(strstr(qrcmd_out(long_cmd), "bad arguments"));
}

TEST(mon_altboot_plans_without_an_argument_and_commits_with_the_token) {
    start();
    qrcmd_send("altboot");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_ALTBOOT);
    CHECK_EQ(mbox.req_arg[0], 0); /* no token: a plan, nothing is written */
    answer_mbox(0, "altboot: nothing written. To write it: altboot 0x1234abcd");
    CHECK(strstr(collect(drain()), "altboot 0x1234abcd"));
    CHECK(last_is("OK"));

    qrcmd_send("altboot 0x1234abcd");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_ALTBOOT);
    CHECK_EQ(mbox.req_arg[0], 0x1234abcd);
    answer_mbox(-1, "altboot: token 0x1234abcd is not the plan's 0x1234abce, nothing written");
    CHECK(strstr(collect(drain()), "nothing written"));
    CHECK(last_is("E01"));

    CHECK(strstr(qrcmd_out("altboot 1 2"), "bad arguments")); /* one token at most */
    CHECK(strstr(qrcmd_out("altboot zz"), "bad arguments"));
}

TEST(mon_uefi_launch_ack) {
    start();
    qrcmd_send("uefi launch");
    answer_mbox(0, "launching entry=0x10020011400 handoff=0x1");
    CHECK(strstr(collect(drain()), "launching entry=0x10020011400"));
    CHECK(last_is("OK"));
}

TEST(mon_uefi_launch_mode_is_the_sixth_argument) {
    start();
    qrcmd_send("uefi launch 0 0 0 0 0 2");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_UEFI_LAUNCH);
    CHECK_EQ(mbox.req_arg[5], 2);
    answer_mbox(0, "launching entry=0x1 handoff=0x1");
    drain();
    /* five arguments, as before the mode existed: the firmware reads 0 as EL1 */
    qrcmd_send("uefi launch 0 0 0 0 0");
    CHECK_EQ(mbox.req_arg[5], 0);
    answer_mbox(0, "launching entry=0x1 handoff=0x1");
    drain();
}

TEST(mon_uefi_launch_refuses_an_unknown_mode) {
    start();
    CHECK(strstr(qrcmd_out("uefi launch 0 0 0 0 0 7"), "bad arguments"));
    CHECK(last_is("E01"));
    CHECK_EQ(mbox.req_seq, 0);
}

/* zc=0 is a flag of uefi prepare and uefi launch (UEFI_FLAG_ZC_OFF, bit 8 of the mode word, which prepare has no
 * positional argument for); zc=1 is the default spelled out. */
TEST(mon_uefi_zc_off_is_bit_8_of_the_mode_word) {
    start();
    qrcmd_send("uefi prepare zc=0");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_UEFI_PREPARE);
    CHECK_EQ(mbox.req_arg[5], 0x100);
    answer_mbox(0, "prepare rc=0");
    drain();
    qrcmd_send("uefi launch 0 0 0 0 0 2 zc=0");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_UEFI_LAUNCH);
    CHECK_EQ(mbox.req_arg[5], 0x102);
    answer_mbox(0, "launching entry=0x1 handoff=0x1");
    drain();
    qrcmd_send("uefi launch zc=0 -t 5000");
    CHECK_EQ(mbox.req_arg[5], 0x100);
    CHECK_EQ(mbox.req_arg[0], 0);
    answer_mbox(0, "launching entry=0x1 handoff=0x1");
    drain();
    qrcmd_send("uefi launch zc=1");
    CHECK_EQ(mbox.req_arg[5], 0);
    answer_mbox(0, "launching entry=0x1 handoff=0x1");
    drain();
}

/* target= esp= loader= ride in the request text (the main core parses them, boot_launch_parse); the positional arguments and zc= are unaffected, and a
 * word given twice is refused here. */
TEST(mon_uefi_policy_words_travel_in_the_request_text) {
    start();
    qrcmd_send("uefi launch target=removable");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_UEFI_LAUNCH);
    CHECK_STR(mbox.req_text, "target=removable");
    CHECK_EQ(mbox.req_arg[5], 0);
    answer_mbox(0, "launching entry=0x1 handoff=0x1");
    drain();
    qrcmd_send("uefi prepare 0x1 2 3 4 5 target=internal zc=0 esp=184DEB02-559C-4FF4-9451-DC8E645CAD76");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_UEFI_PREPARE);
    CHECK_STR(mbox.req_text, "target=internal esp=184DEB02-559C-4FF4-9451-DC8E645CAD76");
    CHECK_EQ(mbox.req_arg[0], 1);
    CHECK_EQ(mbox.req_arg[4], 5);
    CHECK_EQ(mbox.req_arg[5], 0x100);
    answer_mbox(0, "prepare rc=0");
    drain();
    qrcmd_send("uefi launch");
    CHECK_STR(mbox.req_text, "");
    answer_mbox(0, "launching entry=0x1 handoff=0x1");
    drain();
}

TEST(mon_uefi_policy_words_given_twice_or_elsewhere_are_refused) {
    start();
    CHECK(strstr(qrcmd_out("uefi launch target=removable target=auto"), "bad arguments"));
    CHECK(strstr(qrcmd_out("uefi launch esp=x esp=y"), "bad arguments"));
    CHECK(strstr(qrcmd_out("uefi launch targett=removable"), "bad arguments"));
    CHECK(strstr(qrcmd_out("call 0x1000 target=removable"), "bad arguments"));
    CHECK_EQ(mbox.req_seq, 0);
}

TEST(mon_uefi_zc_refuses_other_values_and_other_commands) {
    start();
    CHECK(strstr(qrcmd_out("uefi launch zc=2"), "bad arguments"));
    CHECK(strstr(qrcmd_out("uefi prepare zc="), "bad arguments"));
    CHECK(strstr(qrcmd_out("call 0x1000 zc=0"), "bad arguments"));
    CHECK_EQ(mbox.req_seq, 0);
}

/* ob.secureboot=on|1 on uefi prepare and uefi launch is the monitor-side one-shot Secure Boot flag
 * (UEFI_FLAG_SECBOOT, bit 9 of the mode word), OR-ed with the command-line producer by uefi_prepare_once;
 * it mirrors the exact run command `uefi launch target=removable ob.secureboot=on`. */
TEST(mon_uefi_secboot_word_sets_bit_9_of_the_mode_word) {
    start();
    qrcmd_send("uefi launch target=removable ob.secureboot=on");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_UEFI_LAUNCH);
    CHECK_STR(mbox.req_text, "target=removable");
    CHECK_EQ(mbox.req_arg[5], 0x200);
    CHECK_EQ(mbox.req_arg[0], 0);
    answer_mbox(0, "launching entry=0x1 handoff=0x1");
    drain();
    qrcmd_send("uefi launch ob.secureboot=1");
    CHECK_EQ(mbox.req_arg[5], 0x200);
    answer_mbox(0, "launching entry=0x1 handoff=0x1");
    drain();
    qrcmd_send("uefi prepare ob.secureboot=on");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_UEFI_PREPARE);
    CHECK_EQ(mbox.req_arg[5], 0x200);
    answer_mbox(0, "prepare rc=0");
    drain();
    /* combined with zc=0 and the policy words */
    qrcmd_send("uefi prepare target=removable ob.secureboot=on zc=0");
    CHECK_STR(mbox.req_text, "target=removable");
    CHECK_EQ(mbox.req_arg[5], 0x300);
    answer_mbox(0, "prepare rc=0");
    drain();
}

TEST(mon_uefi_secboot_word_refuses_other_values_and_other_commands) {
    start();
    CHECK(strstr(qrcmd_out("uefi launch ob.secureboot=off"), "bad arguments"));
    CHECK(strstr(qrcmd_out("uefi launch ob.secureboot=2"), "bad arguments"));
    CHECK(strstr(qrcmd_out("uefi launch ob.secureboot="), "bad arguments"));
    CHECK(strstr(qrcmd_out("uefi launch ob.secureboot=on ob.secureboot=on"), "bad arguments"));
    CHECK(strstr(qrcmd_out("uefi launch ob.secureboot=1 ob.secureboot=on"), "bad arguments"));
    CHECK(strstr(qrcmd_out("call 0x1000 ob.secureboot=on"), "bad arguments"));
    CHECK(strstr(qrcmd_out("uefi launch ob.secureboot=on zc=2"), "bad arguments"));
    CHECK(strstr(qrcmd_out("uefi prepare ob.secureboot=ON"), "bad arguments"));
    CHECK_EQ(mbox.req_seq, 0);
}

/* A8B security review: the word must not ride a text command either. obset and (CPUPERF_SMC_POKE=1) `cpuperf
 * smc read` join their leftover words into req_text without a numeric check, so without an explicit refusal
 * `obset ob.secureboot=on 1` / `cpuperf smc read ob.secureboot=on` were posted to the main core. */
TEST(mon_secboot_word_on_obset_is_refused) {
    start();
    CHECK(strstr(qrcmd_out("obset ob.secureboot=on 1"), "bad arguments"));
    CHECK(strstr(qrcmd_out("obset ob.secureboot=1 0"), "bad arguments"));
    CHECK(strstr(qrcmd_out("call 0x1000 ob.secureboot=on"), "bad arguments"));
    CHECK_EQ(mbox.req_seq, 0);
    /* the word-less commands still post */
    qrcmd_send("obset ob-autoboot 0");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_OBSET);
    answer_mbox(0, "obset: nothing written. To write it: obset ob-autoboot 0 0x1234abcd");
    drain();
}

#ifdef CPUPERF_SMC_POKE /* the command exists only in these builds (mon_smcpoke group) */
TEST(mon_secboot_word_on_cpuperf_smc_read_is_refused) {
    start();
    CHECK(strstr(qrcmd_out("cpuperf smc read ob.secureboot=on"), "bad arguments"));
    CHECK_EQ(mbox.req_seq, 0);
    /* a plain key still posts */
    qrcmd_send("cpuperf smc read SMB0");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_CPUPERF_SMC_READ);
    CHECK_STR(mbox.req_text, "SMB0");
    answer_mbox(0, "cpuperf smc read: len=2 type=ch8 flags=0 val=0000");
    drain();
}
#endif

TEST(mon_usb2_commands_reach_the_mailbox) {
    start();
    qrcmd_send("usb2 start -t 30000");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_USB2_START);
    answer_mbox(0, "usb2 start rc=0 (steps in the boot log)");
    CHECK(strstr(collect(drain()), "usb2 start rc=0"));
    CHECK(last_is("OK"));
    qrcmd_send("usb2 tick");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_USB2_TICK);
    answer_mbox(-1, "usb2 tick rc=-1");
    CHECK(strstr(collect(drain()), "usb2 tick rc=-1"));
    CHECK(last_is("E01"));
    CHECK(strstr(qrcmd_out("usb2 start 1"), "bad arguments"));
    CHECK(last_is("E01"));
    CHECK(strstr(qrcmd_out("usb2"), "unknown command"));
    CHECK(last_is("E01"));
}

TEST(mon_sysregs_reaches_the_mailbox_and_a_long_reply_arrives_whole) {
    char big[601];

    memset(big, 'a', 600);
    big[600] = 0;
    start();
    qrcmd_send("sysregs");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_SYSREGS);
    answer_mbox(0, big);
    CHECK(strstr(collect(drain()), big));
    CHECK(last_is("OK"));
}

TEST(mon_el1probe_reaches_the_mailbox) {
    start();
    qrcmd_send("el1probe");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_EL1PROBE);
    answer_mbox(0, "selftest-return OK CurrentEL=0x4");
    CHECK(strstr(collect(drain()), "selftest-return OK CurrentEL=0x4"));
    CHECK(last_is("OK"));
}

TEST(mon_el1probe_hacr_is_its_own_command) {
    start();
    qrcmd_send("el1probe hacr");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_EL1PROBE_HACR);
    answer_mbox(0, "hacr-bits host sticky=0x0 ones=0x0 sptm41f=0x0 sptm61f=0x0");
    CHECK(strstr(collect(drain()), "hacr-bits host sticky=0x0"));
}

TEST(mon_el1probe_reset_is_its_own_command) {
    start();
    qrcmd_send("el1probe reset");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_EL1PROBE_RESET);
    answer_mbox(0, "reset-hvc FAIL EL1 vec=4");
    CHECK(strstr(collect(drain()), "reset-hvc FAIL EL1 vec=4"));
}

TEST(mon_ichprobe_reaches_the_mailbox) {
    start();
    qrcmd_send("ichprobe");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_ICHPROBE);
    answer_mbox(0, "ich-hcr-rw OK hcr=0x3c01 tdir=0x4000");
    CHECK(strstr(collect(drain()), "ich-hcr-rw OK hcr=0x3c01"));
    CHECK(last_is("OK"));
}

TEST(mon_ichprobe_rejects_an_unknown_subcommand) {
    start();
    CHECK(strstr(qrcmd_out("ichprobe bogus"), "bad arguments"));
    CHECK(last_is("E01"));
    CHECK_EQ(mbox.req_seq, 0);
}

TEST(mon_ichprobe_smp_selects_the_smp_command) {
    start();
    qrcmd_send("ichprobe smp");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_ICHPROBE_SMP);
    answer_mbox(0, "ich-ipi-bound OK ret=0xe12e000000000101 cnthp=1 ipi=0 maint=0\n"
                   "ich-ipi-doorbell OK ret=0x51 ipi=1 maint=0");
    const char *t = collect(drain());

    CHECK(strstr(t, "ich-ipi-bound OK ret=0xe12e000000000101"));
    CHECK(strstr(t, "ich-ipi-doorbell OK ret=0x51 ipi=1"));
    CHECK(last_is("OK"));
}

TEST(mon_ichprobe_smp_takes_zero_or_one_cpu) {
    start();
    qrcmd_send("ichprobe smp");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_ICHPROBE_SMP);
    CHECK_EQ(mbox.req_arg[1], 0); /* no cpu named: the first alive free core */
    answer_mbox(0, "ich-ipi-bound OK ret=0x1");
    drain();
    qrcmd_send("ichprobe smp 0"); /* cpu 0 named is not the same as none */
    CHECK_EQ(mbox.req_cmd, DBG_CMD_ICHPROBE_SMP);
    CHECK_EQ(mbox.req_arg[0], 0);
    CHECK_EQ(mbox.req_arg[1], 1);
    answer_mbox(0, "ich-ipi-bound OK ret=0x1");
    drain();
    qrcmd_send("ichprobe smp 6");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_ICHPROBE_SMP);
    CHECK_EQ(mbox.req_arg[0], 6);
    CHECK_EQ(mbox.req_arg[1], 1);
    answer_mbox(-1, "ich-ipi-bound UNDEF cpu6 is held (debug or service core)");
    CHECK(strstr(collect(drain()), "ich-ipi-bound UNDEF cpu6 is held"));
}

TEST(mon_ichprobe_smp_rejects_two_cpus) {
    u32 seq;

    start();
    seq = mbox.req_seq;
    CHECK(strstr(qrcmd_out("ichprobe smp 1 2"), "bad arguments"));
    CHECK(last_is("E01"));
    CHECK_EQ(mbox.req_seq, seq);
}

TEST(mon_cpuscan_posts_the_cpu_to_the_mailbox) {
    start();
    qrcmd_send("cpuscan 3");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_CPUSCAN);
    CHECK_EQ(mbox.req_arg[0], 3);
    answer_mbox(0, "cpuscan cpu=3 midr=0x0 loop=1\ns2shape cpu=3 shape=4k-l2blk r=0x1 w=0x1");
    CHECK(strstr(collect(drain()), "s2shape cpu=3 shape=4k-l2blk"));
    CHECK(last_is("OK"));
}

TEST(mon_cpuscan_needs_exactly_one_cpu) {
    start();
    CHECK(strstr(qrcmd_out("cpuscan"), "bad arguments"));
    CHECK(last_is("E01"));
    CHECK(strstr(qrcmd_out("cpuscan 1 2"), "bad arguments"));
    CHECK(last_is("E01"));
    CHECK_EQ(mbox.req_seq, 0);
}

TEST(mon_cpuscan_prod_is_its_own_command) {
    start();
    qrcmd_send("cpuscan prod 6");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_CPUSCAN_PROD);
    CHECK_EQ(mbox.req_arg[0], 6);
    answer_mbox(0, "cpuscan cpu=6 set=prod vtcr4=0x1 vtcr16=0x2 hcr_bare=0x3 hcr_guest=0x4");
    CHECK(strstr(collect(drain()), "set=prod"));
    CHECK(last_is("OK"));
    qrcmd_send("cpuscan 7"); /* the word is still not an argument of the old command */
    CHECK_EQ(mbox.req_cmd, DBG_CMD_CPUSCAN);
    CHECK_EQ(mbox.req_arg[0], 7);
    answer_mbox(0, "cpuscan cpu=7");
    drain();
}

TEST(mon_cpuscan_prod_takes_the_timeout_after_the_words) {
    start();
    qrcmd_send("cpuscan prod -t 60000 1");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_CPUSCAN_PROD);
    CHECK_EQ(mbox.req_arg[0], 1);
    answer_mbox(0, "cpuscan cpu=1 set=prod");
    drain();
    CHECK(strstr(qrcmd_out("cpuscan -t 60000 prod 1"), "bad arguments")); /* -t before the command words: cpuscan with two args */
    CHECK(last_is("E01"));
}

TEST(mon_cpuscan_prod_needs_exactly_one_cpu) {
    u32 seq;

    start();
    seq = mbox.req_seq;
    CHECK(strstr(qrcmd_out("cpuscan prod"), "bad arguments"));
    CHECK(last_is("E01"));
    CHECK(strstr(qrcmd_out("cpuscan prod 1 2"), "bad arguments"));
    CHECK(last_is("E01"));
    CHECK_EQ(mbox.req_seq, seq);
}

TEST(mon_ichprobe_stays_the_single_core_command) {
    start();
    qrcmd_send("ichprobe");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_ICHPROBE);
    answer_mbox(0, "ich-hcr-rw OK hcr=0x3c01");
    CHECK(strstr(collect(drain()), "ich-hcr-rw OK hcr=0x3c01"));
    CHECK(last_is("OK"));
}

TEST(mon_ichprobe_smp_rejects_an_extra_argument) {
    start();
    CHECK(strstr(qrcmd_out("ichprobe smp extra"), "bad arguments"));
    CHECK(last_is("E01"));
    CHECK_EQ(mbox.req_seq, 0);
}

TEST(mon_main_error_status_is_E01) {
    start();
    qrcmd_send("alloc 0x1000");
    answer_mbox(-12, "alloc failed");
    CHECK(strstr(collect(drain()), "alloc failed"));
    CHECK(last_is("E01"));
}

/* `boot auto`: the KIS hold's way back to the stored settings policy; the main core runs it (uefi_boot_auto) */
TEST(mon_boot_auto_posts_the_release) {
    start();
    qrcmd_send("boot auto");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_BOOT_AUTO);
    answer_mbox(0, "boot auto: debug hold released");
    CHECK(strstr(collect(drain()), "debug hold released"));
    CHECK(last_is("OK"));

    qrcmd_send("boot auto");
    answer_mbox(-22, "boot auto: this boot is not held");
    CHECK(strstr(collect(drain()), "not held"));
    CHECK(last_is("E01"));

    CHECK(strstr(qrcmd_out("boot auto now"), "bad arguments")); /* takes no argument */
    CHECK(strstr(qrcmd_out("boot"), "unknown command"));        /* `boot` alone is not a command */
}

/* `sideload fd` and `sideload image`: the main core validates and starts; the monitor only parses the words into the request */
TEST(mon_sideload_fd_posts_the_range_the_flags_and_the_crc) {
    start();
    qrcmd_send("sideload fd 0x10008000000 0x804000");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_SIDELOAD_FD);
    CHECK_EQ(mbox.req_arg[0], 0x10008000000ull);
    CHECK_EQ(mbox.req_arg[1], 0x804000);
    CHECK_EQ(mbox.req_arg[2], 0);
    CHECK_EQ(mbox.req_arg[3], 0);
    CHECK_EQ(mbox.req_arg[5], 0);
    answer_mbox(0, "launching entry=0x10110011800 handoff=0x1");
    CHECK(strstr(collect(drain()), "launching entry"));
    CHECK(last_is("OK"));

    /* check, a CRC (an explicit 0 is a value), zc=0 and -t in any order */
    qrcmd_send("sideload fd 0x10008000000 8388608 zc=0 crc=0x0 check -t 30000");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_SIDELOAD_FD);
    CHECK_EQ(mbox.req_arg[0], 0x10008000000ull);
    CHECK_EQ(mbox.req_arg[1], 8388608);
    CHECK_EQ(mbox.req_arg[2], DBG_SL_CHECK | DBG_SL_CRC);
    CHECK_EQ(mbox.req_arg[3], 0);
    CHECK_EQ(mbox.req_arg[5], DBG_UEFI_FLAG_ZC_OFF);
    answer_mbox(0, "sideload fd: check ok");
    CHECK(strstr(collect(drain()), "check ok"));
    qrcmd_send("sideload fd 0x10008000000 0x800000 crc=0xdeadbeef");
    CHECK_EQ(mbox.req_arg[2], DBG_SL_CRC);
    CHECK_EQ(mbox.req_arg[3], 0xdeadbeef);
    answer_mbox(-22, "sideload fd: refused: crc32 of the staged bytes is not the one named");
    CHECK(strstr(collect(drain()), "refused"));
    CHECK(last_is("E01"));
}

TEST(mon_sideload_image_posts_full_check_and_crc) {
    start();
    qrcmd_send("sideload image 0x10008000000 0x2000000");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_SIDELOAD_IMAGE);
    CHECK_EQ(mbox.req_arg[0], 0x10008000000ull);
    CHECK_EQ(mbox.req_arg[1], 0x2000000);
    CHECK_EQ(mbox.req_arg[2], 0);
    answer_mbox(0, "sideload image: handing over");
    CHECK(strstr(collect(drain()), "handing over"));
    qrcmd_send("sideload image 0x10008000000 0x2804000 full check crc=0x12345678");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_SIDELOAD_IMAGE);
    CHECK_EQ(mbox.req_arg[1], 0x2804000);
    CHECK_EQ(mbox.req_arg[2], DBG_SL_FULL | DBG_SL_CHECK | DBG_SL_CRC);
    CHECK_EQ(mbox.req_arg[3], 0x12345678);
    CHECK_EQ(mbox.req_arg[5], 0);
    answer_mbox(0, "sideload image: check ok");
    CHECK(strstr(collect(drain()), "check ok"));
}

TEST(mon_sideload_image_noslot_is_an_image_word) {
    start();
    qrcmd_send("sideload image 0x10008000000 0x2000000 kc noslot crc=0x1");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_SIDELOAD_IMAGE);
    CHECK_EQ(mbox.req_arg[2], DBG_SL_KC | DBG_SL_NOSLOT | DBG_SL_CRC);
    answer_mbox(0, "sideload image: handing over");
    CHECK(strstr(collect(drain()), "handing over"));
    CHECK(strstr(qrcmd_out("sideload fd 0x10008000000 0x804000 noslot"), "bad arguments")); /* the image's word */
    CHECK(strstr(qrcmd_out("sideload image 0x10008000000 0x2000000 noslot noslot"), "bad arguments"));
}

TEST(mon_sideload_bad_arguments_post_nothing) {
    start();
    CHECK(strstr(qrcmd_out("sideload"), "unknown command"));
    CHECK(strstr(qrcmd_out("sideload fd"), "bad arguments"));
    CHECK(strstr(qrcmd_out("sideload fd 0x10008000000"), "bad arguments"));
    CHECK(strstr(qrcmd_out("sideload fd 0x10008000000 0x804000 0x1"), "bad arguments")); /* a third number is not a word of the command */
    CHECK(strstr(qrcmd_out("sideload fd 0x10008000000 0x804000 full"), "bad arguments")); /* `full` is the image's */
    CHECK(strstr(qrcmd_out("sideload fd 0x10008000000 0x804000 bogus"), "bad arguments"));
    CHECK(strstr(qrcmd_out("sideload fd 0x10008000000 0x804000 check check"), "bad arguments")); /* a word twice */
    CHECK(strstr(qrcmd_out("sideload fd 0x10008000000 0x804000 crc=1 crc=2"), "bad arguments"));
    CHECK(strstr(qrcmd_out("sideload fd 0x10008000000 0x804000 crc="), "bad arguments"));
    CHECK(strstr(qrcmd_out("sideload fd 0x10008000000 0x804000 crc=zz"), "bad arguments"));
    CHECK(strstr(qrcmd_out("sideload fd 0x10008000000 0x804000 crc=0x100000000"), "bad arguments")); /* more than 32 bits */
    CHECK(strstr(qrcmd_out("sideload fd 0x10008000000 0x804000 zc=2"), "bad arguments"));
    CHECK(strstr(qrcmd_out("sideload fd zz 0x804000"), "bad arguments"));
    CHECK(strstr(qrcmd_out("sideload image 0x10008000000"), "bad arguments"));
    CHECK(strstr(qrcmd_out("sideload image 0x10008000000 0x2000000 zc=0"), "bad arguments")); /* no GOP flag on an image */
    CHECK(strstr(qrcmd_out("sideload image 0x10008000000 0x2000000 full full"), "bad arguments"));
    CHECK(strstr(qrcmd_out("sideload image 0x10008000000 0x2000000 7"), "bad arguments"));
    CHECK(strstr(qrcmd_out("sideload bogus 0x1 0x2"), "unknown command"));
    CHECK_EQ(mbox.req_cmd, DBG_CMD_NONE);
}

TEST(mon_sideload_needs_the_main_loop) {
    start();
    mbox.main_stage = DBG_STAGE_LAUNCHING;
    CHECK(strstr(qrcmd_out("sideload image 0x10008000000 0x2000000"), "cannot serve sideload image"));
    CHECK(strstr(qrcmd_out("sideload fd 0x10008000000 0x804000"), "cannot serve sideload fd"));
    mbox.main_stage = DBG_STAGE_IN_UEFI;
    CHECK(strstr(qrcmd_out("sideload image 0x10008000000 0x2000000"), "cannot serve sideload image"));
    mbox.main_stage = DBG_STAGE_MAINLOOP;
}

static void ms_no_guest(void);

/* the address word `win`: the sideload window's base, so a script needs no address (it differs from boot to boot) */
TEST(mon_win_is_the_window_base_for_crc32_and_sideload) {
    start();
    for (u32 i = 0; i < sizeof membuf; i++)
        membuf[i] = i * 5 + 3;
    CHECK(strstr(qrcmd_out("crc32 win 0x100"), "bad arguments")); /* no window this boot */
    CHECK(strstr(qrcmd_out("sideload image win 0x2000000"), "bad arguments"));
    CHECK(strstr(qrcmd_out("sideload fd win 0x804000"), "bad arguments"));
    CHECK_EQ(mbox.req_cmd, DBG_CMD_NONE);
    dbg_sideload_set_window(&kis.tadfu, MEM_BASE, 0x1000);
    {
        u32 want = dbg_crc32(0, membuf, 0x100);
        char exp[64];

        snprintf(exp, sizeof exp, "crc32 0x%08x len 0x100\n", want);
        CHECK_STR(qrcmd_out("crc32 win 0x100"), exp);
        snprintf(exp, sizeof exp, "crc32 0x%08x len 0x100\n", dbg_crc32(0, membuf, 0x100));
        CHECK_STR(qrcmd_out("crc32 0x20000000 0x100"), exp); /* the same bytes by their address */
    }
    qrcmd_send("sideload image win 0x2000000 check");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_SIDELOAD_IMAGE);
    CHECK_EQ(mbox.req_arg[0], MEM_BASE);
    CHECK_EQ(mbox.req_arg[1], 0x2000000);
    answer_mbox(0, "ok");
    collect(drain());
    qrcmd_send("sideload fd win 0x804000");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_SIDELOAD_FD);
    CHECK_EQ(mbox.req_arg[0], MEM_BASE);
    answer_mbox(0, "ok");
    collect(drain());
    CHECK(strstr(qrcmd_out("crc32 0x20000000 win"), "bad arguments")); /* `win` is an address, not a length */
    CHECK(strstr(qrcmd_out("sideload image 0x2000000 win"), "bad arguments"));
    dbg_sideload_set_window(&kis.tadfu, 0, 0);
}

TEST(mon_wait_tadfu_holds_until_a_push_completes) {
    const char *t;

    start();
    ms_no_guest();
    dbg_sideload_stats_reset(&kis.tadfu);
    qrcmd_send("wait tadfu -t 2000");
    tick(500);
    CHECK_STR(collect(drain()), ""); /* held: no push yet */
    kis.tadfu.push = (struct dbg_sideload_push){.id = 1, .paws = 3, .last = fake_now}; /* a push is running, not complete */
    tick(100);
    CHECK_STR(collect(drain()), "");
    tick(250); /* no PAW for 300 ms: the host's stock download sends no complete_dfu, this is its end */
    t = collect(drain());
    CHECK(strstr(t, "wait: reached\nms: stage="));
    CHECK(last_is("OK"));
    CHECK(strstr(qrcmd_out("kis tadfu"), "state=idle")); /* the push line says so too */
    dbg_sideload_stats_reset(&kis.tadfu);
    qrcmd_send("wait tadfu -t 2000");
    kis.tadfu.push = (struct dbg_sideload_push){.id = 1, .paws = 3, .last = fake_now};
    kis.tadfu.push.done = true; /* complete_dfu came: at once */
    tick(10);
    CHECK(strstr(collect(drain()), "wait: reached\n"));
    CHECK(strstr(qrcmd_out("kis tadfu"), "state=done"));
    t = qrcmd_out("wait tadfu"); /* a completed push is still there: no waiting */
    CHECK(strstr(t, "wait: reached\n"));
    dbg_sideload_stats_reset(&kis.tadfu);
    qrcmd_send("wait tadfu -t 100");
    tick(100);
    CHECK(strstr(collect(drain()), "wait: timeout\nms: "));
}

/* `wait tadfu -n <bytes>`: idle is not enough, the push must also have written that many bytes (the whole file, not its first pause) */
TEST(mon_wait_tadfu_n_needs_the_bytes_written) {
    const char *t;

    start();
    ms_no_guest();
    dbg_sideload_stats_reset(&kis.tadfu);
    qrcmd_send("wait tadfu -n 1000 -t 5000");
    kis.tadfu.push = (struct dbg_sideload_push){.id = 1, .paws = 1, .written = 600, .last = fake_now}; /* a pause after 600 of 1000 bytes */
    tick(500);
    CHECK_STR(collect(drain()), ""); /* idle for 300 ms, but short */
    kis.tadfu.push.written = 1000; /* the rest came, then silence */
    kis.tadfu.push.last = fake_now;
    tick(100);
    CHECK_STR(collect(drain()), ""); /* not idle yet */
    tick(250);
    t = collect(drain());
    CHECK(strstr(t, "wait: reached\nms: stage="));
    CHECK(last_is("OK"));
    /* complete_dfu with fewer bytes does not end it either */
    dbg_sideload_stats_reset(&kis.tadfu);
    kis.tadfu.push = (struct dbg_sideload_push){.id = 1, .paws = 1, .written = 999, .done = true};
    qrcmd_send("wait tadfu -t 100 -n 1000");
    tick(100);
    CHECK(strstr(collect(drain()), "wait: timeout\n"));
    kis.tadfu.push.written = 1000;
    CHECK(strstr(qrcmd_out("wait tadfu -n 1000"), "wait: reached\n")); /* done and enough: at once; an explicit 0x number works too */
    CHECK(strstr(qrcmd_out("wait tadfu -n 0x3e8"), "wait: reached\n"));
    CHECK(strstr(qrcmd_out("wait tadfu"), "wait: reached\n")); /* without -n as before */
    /* no push at all */
    dbg_sideload_stats_reset(&kis.tadfu);
    qrcmd_send("wait tadfu -n 1 -t 10");
    tick(10);
    CHECK(strstr(collect(drain()), "wait: timeout\n"));
    /* bad forms */
    CHECK(strstr(qrcmd_out("wait tadfu -n"), "bad arguments"));
    CHECK(strstr(qrcmd_out("wait tadfu -n x"), "bad arguments"));
    CHECK(strstr(qrcmd_out("wait tadfu -n 1 -n 2"), "bad arguments"));
    CHECK(strstr(qrcmd_out("wait kbd -n 1"), "bad arguments")); /* only the tadfu wait counts bytes */
    CHECK(strstr(qrcmd_out("wait -n 1"), "bad arguments"));
}

TEST(mon_main_timeout_message) {
    start();
    qrcmd_send("smp start");
    tick(4999);
    CHECK_STR(collect(drain()), "");
    tick(1);
    CHECK(strstr(collect(drain()), "main core not responding (stage MAINLOOP, heartbeat age 5000 ms)"));
    CHECK(last_is("E01"));
}

TEST(mon_t_overrides_the_timeout) {
    start();
    qrcmd_send("smp start -t 100");
    tick(99);
    CHECK_STR(collect(drain()), "");
    tick(1);
    CHECK(strstr(collect(drain()), "main core not responding"));
}

TEST(mon_stage_refusal_immediate) {
    start();
    mbox.main_stage = DBG_STAGE_IN_UEFI;
    CHECK(strstr(qrcmd_out("uefi launch"), "main core stage IN_UEFI cannot serve uefi launch"));
    CHECK(last_is("E01"));
    CHECK_EQ(mbox.req_seq, 0);
}

TEST(mon_inline_refuses_tests) {
    start();
    mon.env.inline_mode = true;
    CHECK(strstr(qrcmd_out("test hang-main"), "DBG_INLINE: refused (no lifeline)"));
    CHECK(last_is("E01"));
    CHECK_EQ(mbox.req_seq, 0);
}

TEST(mon_inline_uefi_launch_adds_O_line) {
    start();
    mon.env.inline_mode = true;
    qrcmd_send("uefi launch");
    answer_mbox(0, "launching entry=0x1 handoff=0x1");
    CHECK(strstr(collect(drain()), "DBG_INLINE: the link ends at the jump"));
    CHECK(last_is("OK"));
    mon.env.inline_mode = false;
    qrcmd_send("uefi launch");
    answer_mbox(0, "launching entry=0x1 handoff=0x1");
    CHECK(!strstr(collect(drain()), "DBG_INLINE"));
    CHECK(last_is("OK"));
}

TEST(rsp_reset_drops_late_monitor_reply) {
    u32 first;

    start();
    qrcmd_send("smp start");
    first = mbox.req_seq;
    rsp_reset(&r); /* the next session */
    qrcmd_send("smp start");
    CHECK(mbox.req_seq > first);
    dbg_mbox_answer(&mbox, first, 0, 0, 0, "late");
    tick(1);
    CHECK(!strstr(collect(drain()), "late"));
    answer_mbox(0, "fresh");
    tick(1);
    CHECK(strstr(collect(drain()), "fresh"));
}

TEST(rsp_k_D_never_reboot) {
    start();
    req("QStartNoAckMode");
    req("c");
    CHECK(!r.ack && r.running);
    CHECK_STR(req("k"), ""); /* no reply */
    CHECK(r.ack && !r.running); /* the session is over */
    CHECK_EQ(nwdt_writes, 0);
    CHECK_EQ(mbox.req_seq, 0);
    CHECK_STR(lastpay(req("D")), "OK");
    tick(1000);
    CHECK_EQ(nwdt_writes, 0);
    CHECK_EQ(mbox.req_seq, 0);
}

static void nvst_fill(void)
{
    memset(&nvst, 0, sizeof nvst);
    nvst.state = NVME_S1_UP;
    nvst.probe_ok = 1;
    nvst.probe = (struct nvme_probe){.boot9 = 0xde71ce55, .boot3 = 0xde71ce55, .cpuctl = 0x10, .cc = 0x460001, .csts = 1,
                                     .lsq = 0, .r13c8 = 0x1234};
    for (u32 i = 0; i < 16; i++) {
        nvst.probe.sart[i][0] = i ? 0 : 0x41dd4;
        nvst.probe.sart[i][1] = i ? 0 : 0x100;
    }
    nvst.idns_ok = 1;
    nvst.nsze = 0x1d1c0be0;
    nvst.ncap = 0x1d1c0be0;
    nvst.lbads = 12;
    nvst.nlbaf = 1;
    nvst.flbas = 1;
    nvst.noiob = 8;
    for (u32 i = 0; i < 16; i++)
        nvst.nguid[i] = i < 8 ? 0 : 0xa0 + i;
    for (u32 i = 0; i < 8; i++)
        nvst.eui64[i] = 0x10 + i;
    nvst.gpt_ok = 1;
    nvst.gpt_lines = 2;
    nvst.gpt_total = 2;
    strcpy(nvst.gpt[0], "gpt: primary crc=ok backup crc=ok match=1 alt=0x1d1c0bdf last_usable=0x1d1c0bbe entries=1");
    strcpy(nvst.gpt[1], "gpt: part 0 first=0x6 last=0x13 type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B uniq=00000000-0000-0000-0000-000000000001 name=EFI");
    mbox.nvme_status = NVME_ST_BASE;
}

TEST(mon_nvme_reply) {
    const char *t;

    start();
    nvst_fill();
    t = qrcmd_out("nvme");
    CHECK(strstr(t, "nvme-probe: boot9=0xde71ce55 boot3=0xde71ce55 cpuctl=0x10 cc=0x460001 csts=0x1 lsq=0x0 r13c8=0x1234\n"));
    CHECK(strstr(t, "nvme-probe: sart[0]=0x41dd4 0x100\n"));
    CHECK(strstr(t, "nvme-probe: sart[15]=0x0 0x0\n"));
    CHECK(strstr(t, "nvme: idns nsze=0x1d1c0be0 ncap=0x1d1c0be0 lbads=12 nlbaf=1 flbas=1 "
                    "nguid=0000000000000000a8a9aaabacadaeaf eui64=1011121314151617 noiob=8\n"));
    CHECK(strstr(t, "gpt: primary crc=ok backup crc=ok match=1 alt=0x1d1c0bdf last_usable=0x1d1c0bbe entries=1\n"));
    CHECK(strstr(t, "gpt: part 0 first=0x6 last=0x13 type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B uniq=00000000-0000-0000-0000-000000000001 name=EFI\n"));
    CHECK(strstr(t, "nvme: s1 state=up\n"));
    CHECK(!strstr(t, "dead"));
    CHECK(last_is("OK"));
}

TEST(mon_nvme_says_writes_disabled) {
    const char *t;

    start();
    nvst_fill();
    nvst.med.seq = 2;
    nvst.med.on = 1;
    t = qrcmd_out("nvme");
    CHECK(!strstr(t, "WRITES DISABLED") && !strstr(t, "flush swallowed")); /* a build without a write path says nothing */
    nvst.med.writes = NVME_MED_WRITES_ON;
    t = qrcmd_out("nvme");
    CHECK(!strstr(t, "WRITES DISABLED"));
    nvst.med.writes = NVME_MED_WRITES_OFF;
    nvst.med.flush_dropped = 4;
    strcpy(nvst.med.wdis, "overlap 3");
    t = qrcmd_out("nvme");
#ifdef NVME_NO_WRITE /* the lines are compiled out of a NO_WRITE image: the string is not in it */
    CHECK(!strstr(t, "WRITES DISABLED") && !strstr(t, "flush swallowed"));
#else
    CHECK(strstr(t, "nvme-med: WRITES DISABLED: window refused (overlap 3)\nnvme-med: flush swallowed=4\n"));
    nvst.med.writes = NVME_MED_WRITES_ON;
    t = qrcmd_out("nvme");
    CHECK(strstr(t, "nvme-med: flush swallowed=4\n") && !strstr(t, "WRITES DISABLED"));
#endif
}

TEST(mon_nvme_prints_the_serr_record) {
    const char *t;

    start();
    nvst_fill();
    nvst.med.seq = 2;
    nvst.med.on = 1;
    t = qrcmd_out("nvme");
    CHECK(!strstr(t, "serr-rec")); /* no SError absorbed: no record line */
    nvst.med.serr = 1;
    nvst.med.serr_hw = 0x20000;
    nvst.med.serr_rec = (struct nvme_serr_rec){.valid = 1, .cpu = 0, .crumb = 0x20000, .last_real = 0x10005, .op = NVME_HWOP_SQ_DB, .tag = 5, .n_submit = 4,
                                               .n_reap = 3, .n_drain = 17, .us_op = 3, .us_submit = 3, .us_prev_submit = 6000, .us_reap = 5000, .us_drain = 11,
                                               .us_init = 360000, .ps_init = {0xf0, NVME_SERR_NEVER}, .ps_now = {0x1f0, NVME_SERR_NEVER}};
    t = qrcmd_out("nvme");
    CHECK(strstr(t, "nvme-med: serr=1 hw-off last-hw=0x20000"));
    CHECK(strstr(t, "nvme-med: serr-rec cpu=0 crumb=0x20000 last-real=0x10005 op=2 tag=5 io#=4 reaped=3 drains=17 age-us op=3 submit=3 prev-submit=6000 reap=5000 "
                    "drain=11 init=360000 ps-init=f0/ffffffff ps-now=1f0/ffffffff"));
}

TEST(mon_nvme_starts_with_build_line) {
    const char *t;

    start();
    nvst_fill();
    t = qrcmd_out("nvme");
    CHECK(strstr(t, NVME_BUILD_TEXT "\nnvme-probe: ") == t);
}

TEST(mon_fd_names_the_source) {
    start();
    CHECK_STR(qrcmd_out("fd"), "fd: no state yet\n");
    fdst = (struct fd_embed_state){.src = FD_SRC_EMBEDDED, .rc = FDPKG_OK, .crc = 0x1ad2bc45, .fd_tag = "f"};
    mbox.fd_state = FD_ST_BASE;
    CHECK_STR(qrcmd_out("fd"), "fd: source=embedded rc=ok crc=0x1ad2bc45 tag=f\nfd: base=0x10110000000\n");
    fdst.src = FD_SRC_NONE;
    fdst.rc = FDPKG_BAD_CRC;
    CHECK(strstr(qrcmd_out("fd"), "fd: source=none rc=bad-crc "));
}

TEST(nvme_s1_dead_names) {
    CHECK_STR(nvme_s1_dead_name(NVME_S1_DEAD_BOOT_STATUS), "boot-status");
    CHECK_STR(nvme_s1_dead_name(NVME_S1_DEAD_INIT), "init");
    CHECK_STR(nvme_s1_dead_name(NVME_S1_DEAD_IDNS), "idns");
    CHECK_STR(nvme_s1_dead_name(NVME_S1_DEAD_NONE), "none");
}

TEST(mon_nvme_off_dead_busy_and_unreadable) {
    const char *t;

    start();
    t = qrcmd_out("nvme");
    CHECK_STR(t, NVME_BUILD_TEXT "\nnvme: s1 state=off\n");
    CHECK(last_is("OK"));

    nvst_fill();
    nvst.state = NVME_S1_DEAD;
    nvst.dead = NVME_S1_DEAD_IDNS;
    nvst.idns_ok = nvst.gpt_ok = 0;
    t = qrcmd_out("nvme");
    CHECK(strstr(t, "nvme-s1: dead (idns)\nnvme: s1 state=dead\n"));
    CHECK(!strstr(t, "nvme: idns"));
    CHECK(!strstr(t, "gpt:"));

    nvst.seq = 3; /* caught mid-write: it never settles in a single-threaded read */
    t = qrcmd_out("nvme");
    CHECK(strstr(t, "nvme: s1 busy\n"));
    CHECK(!strstr(t, "nvme-probe"));

    nvst.seq = 0;
    mbox.nvme_status = 0x7000000000ULL;
    t = qrcmd_out("nvme");
    CHECK(strstr(t, "nvme: s1 unreadable\n"));
    CHECK(last_is("OK"));
}

TEST(mon_nvme_gpt_hex) {
    const char *t;

    start();
    nvst_fill();
    t = qrcmd_out("nvme gpt-hex");
    CHECK_STR(t, "gpt-hex: no S1 copy\n");

    nvraw.bak_arr_lba = 0x100;
    nvraw.bak_hdr_lba = 0x200;
    for (u32 i = 0; i < GPT_RAW_LBAS; i++)
        for (u32 j = 0; j < 4096; j++)
            nvraw.blk[i][j] = (u8)(i * 16 + j);
    nvst.gpt_raw = NVME_RAW_BASE;
    t = qrcmd_out("nvme gpt-hex");
    CHECK(strstr(t, "gpt-hex: 0 lba=0 off=0000 000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\n"));
    CHECK(strstr(t, "gpt-hex: 1 lba=1 off=0fe0 "));
    CHECK(strstr(t, "gpt-hex: stopped before block "));
    CHECK(!strstr(t, "gpt-hex: 10 "));

    t = qrcmd_out("nvme gpt-hex 6");
    CHECK(strstr(t, "gpt-hex: 6 lba=100 off=0000 606162"));
    CHECK(strstr(t, "gpt-hex: 9 lba=103 off=0fe0 "));

    t = qrcmd_out("nvme gpt-hex 10");
    CHECK(strstr(t, "gpt-hex: 10 lba=200 off=0020 c0c1c2"));
    CHECK(!strstr(t, "stopped"));

    t = qrcmd_out("nvme gpt-hex 11");
    CHECK(strstr(t, "bad arguments"));
}

/* `nvme start`: in a build without NVME_S1_KC_START every invocation answers the build refusal (the bad-arguments
 * check still runs first). */
#ifndef NVME_S1_KC_START
TEST(mon_nvme_start_refused_without_the_flag) {
    const char *t;

    start();
    t = qrcmd_out("nvme start");
    CHECK(strstr(t, NVME_S1_KC_REFUSED_BUILD));
    CHECK(!strstr(t, "nvme-kc: start"));
    t = qrcmd_out("nvme start extra");
    CHECK(strstr(t, "bad arguments"));
    t = qrcmd_out("nvme");
    CHECK(!strstr(t, "nvme-kc")); /* the plain read names nothing of the start path */
}
#endif

#ifdef NVME_S1_KC_START
/* `nvme start` posts DBG_CMD_NVME_S1_KC_START; the parked main core (the halting image's wfe loop) serves it and the
 * answer text is relayed. The host plays the main core: it checks the posted command and answers the canned text. */
TEST(mon_nvme_start_posts_to_the_parked_main_core) {
    u32 seq;

    start();
    mbox.main_stage = DBG_STAGE_PARKED;
    qrcmd_send("nvme start");
    CHECK(mbox.req_seq > 0);
    CHECK_EQ(mbox.req_cmd, DBG_CMD_NVME_S1_KC_START);
    seq = mbox.req_seq;
    answer_mbox(0, "nvme-probe: boot9=0x0 boot3=0x0 cpuctl=0x0 cc=0x460001 csts=0x0 lsq=0x0 r13c8=0x4321");
    tick(1);
    CHECK(strstr(collect(drain()), "nvme-probe: boot9=0x0 boot3=0x0 cpuctl=0x0 cc=0x460001 csts=0x0 lsq=0x0 r13c8=0x4321"));
    CHECK_EQ(mbox.req_seq, seq);
}

/* outside PARKED the post is refused by dbg_cmd_allowed: no request lands, the stage names the reason */
TEST(mon_nvme_start_refused_unless_parked) {
    const char *t;

    start();
    mbox.main_stage = DBG_STAGE_MAINLOOP;
    t = qrcmd_out("nvme start");
    CHECK(strstr(t, "main core stage MAINLOOP cannot serve nvme start"));
    CHECK_EQ(mbox.req_seq, 0);
    CHECK(strstr(qrcmd_out("nvme start extra"), "bad arguments"));
    CHECK_EQ(mbox.req_seq, 0);
}

/* dbg_cmd_allowed admits the KC start in PARKED only; the other commands keep the MAINLOOP rule */
TEST(mon_nvme_start_allowed_stage) {
    CHECK(dbg_cmd_allowed(DBG_CMD_NVME_S1_KC_START, DBG_STAGE_PARKED));
    CHECK(!dbg_cmd_allowed(DBG_CMD_NVME_S1_KC_START, DBG_STAGE_MAINLOOP));
    CHECK(!dbg_cmd_allowed(DBG_CMD_NVME_S1_KC_START, DBG_STAGE_IN_UEFI));
    CHECK(!dbg_cmd_allowed(DBG_CMD_LOG_CLEAR, DBG_STAGE_PARKED));
    CHECK(dbg_cmd_allowed(DBG_CMD_LOG_CLEAR, DBG_STAGE_MAINLOOP));
}
#endif

TEST(mon_nvme_rehearsal) {
    const char *t;

    start();
    nvst_fill();
    t = qrcmd_out("nvme rehearsal");
    CHECK_STR(t, "nvme-reh: off\n");

    strcpy(nvring, "first\nsecond\nthird\n");
    nvst.med.seq = 2;
    nvst.med.on = 1;
    nvst.med.reh = (struct nvme_reh_snap){.armed = 1, .ring = NVME_REH_RING_BASE, .ring_used = 19, .flushes = 2, .used_pages = 5, .cap_pages = 16, .full = 1, .lines = 3};
    nvst.med.reh.blocks[5] = 7;
    nvst.med.reh.writes[5] = 3;
    t = qrcmd_out("nvme rehearsal");
    CHECK(strstr(t, "nvme-reh: totals PMBR=0/0 PGPT-H=0/0 PGPT-E=0/0 BGPT-E=0/0 BGPT-H=0/0 WIN=7/3 WIN-GAP=0/0 APPLE=0/0 OBLLLOG=0/0 FREE=0/0 flushes=2 used=5/16 full=1 dropped=0 lines=3\n"));

    t = qrcmd_out("nvme rehearsal log 1");
    CHECK(strstr(t, "second\nthird\nnvme-reh: log end lines=3\n"));
    CHECK(!strstr(t, "first"));
    t = qrcmd_out("nvme rehearsal log");
    CHECK(strstr(t, "bad arguments"));

    nvst.med.seq = 3; /* odd: the record is being written and stays so */
    t = qrcmd_out("nvme rehearsal");
    CHECK_STR(t, "nvme-reh: busy\n");
}

TEST(mon_execpool_names_the_pool_and_its_view_or_says_none) {
    const char *t;

    start();
    mbox.exec_pool = 0;
    mbox.exec_pool_size = 0;
    t = qrcmd_out("execpool");
    CHECK(strstr(t, "execpool: none"));
    CHECK(last_is("OK"));
    mbox.exec_pool = 0x10007c00000ULL;
    mbox.exec_pool_size = 0x1000000;
    t = qrcmd_out("execpool");
    CHECK(strstr(t, "execpool: base 0x10007c00000 size 0x1000000 view 0xd0007c00000\n") != NULL);
    CHECK(last_is("OK"));
}

/* `ms`: the run state in one line, each word read the way `info`, `el2`, `el2cpus` and `vxhci` read it. */
static void ms_guest(u64 vbar, u32 kbd_ms)
{
    memset(&el2st, 0, sizeof el2st);
    memset(sums, 0, sizeof sums);
    memset(&vpage, 0, sizeof vpage);
    el2st.magic = EL2_STATUS_MAGIC;
    el2st.vbar_tracked = vbar;
    sums[0] = (struct el2_vcpu_sum){.psci_on = 0, .seq = 2};
    sums[1] = (struct el2_vcpu_sum){.psci_on = 1, .seq = 4, .cpu = 1};
    vpage.magic = VINPUT_MAGIC;
    vpage.ms_t[VX_MS_CONFIGURED] = kbd_ms;
    mbox.main_stage = DBG_STAGE_IN_UEFI;
    mbox.el2_status = EL2ST_BASE;
    mbox.el2_vcpus = EL2SUM_BASE;
    mbox.el2_vcpu_count = 2;
    mbox.vinput = VPAGE_BASE;
}

static void ms_no_guest(void)
{
    mbox.el2_status = mbox.el2_vcpus = mbox.vinput = 0;
    mbox.el2_vcpu_count = 0;
}

TEST(mon_ms_is_the_run_state_in_one_line) {
    const char *t;

    start();
    ms_no_guest();
    t = qrcmd_out("ms");
    CHECK(strstr(t, "ms: stage=MAINLOOP hb=0 fault=0 crashes=0 serror=0 el2=0 kernel=0 cpus_on=0 kbd=0 up="));
    CHECK_EQ(strlen(t) < 160, 1);
    CHECK(strchr(t, '\n') == t + strlen(t) - 1); /* one line */
    CHECK(last_is("OK"));

    ms_guest(0x10137faa800ULL, 0); /* the firmware's vectors: launched, not in the kernel, no keyboard yet */
    CHECK(strstr(qrcmd_out("ms"), "ms: stage=IN_UEFI hb=0 fault=0 crashes=0 serror=0 el2=1 kernel=0 cpus_on=1 kbd=0 up="));
    /* cpus_on never counts the boot vCPU (it is not started by CPU_ON); vcpus= does: both rows run, one of them in WFI */
    sums[0].state = EL2_SUM_ON;
    sums[1].state = EL2_SUM_WFI;
    CHECK(strstr(qrcmd_out("ms"), "cpus_on=1 kbd=0 up="));
    CHECK(strstr(qrcmd_out("ms"), " vcpus=2/2\n"));
    sums[1].state = EL2_SUM_OFF;
    CHECK(strstr(qrcmd_out("ms"), " vcpus=1/2\n"));
    sums[1].state = EL2_SUM_WFI;
    el2st.vbar_tracked = 0xfffff802f9a36800ULL;
    vpage.ms_t[VX_MS_CONFIGURED] = 41501;
    CHECK(strstr(qrcmd_out("ms"), "el2=1 kernel=1 cpus_on=1 kbd=1 up="));

    sums[1].seq = 5; /* a row caught mid-write is not counted */
    CHECK(strstr(qrcmd_out("ms"), "cpus_on=0 kbd=1"));
    vpage.magic = 1; /* not our page: no keyboard claimed */
    CHECK(strstr(qrcmd_out("ms"), "cpus_on=0 kbd=0"));
    mbox.vinput = 0x7000000000ULL; /* unreadable: the same */
    mbox.el2_status = 0x7000000000ULL;
    CHECK(strstr(qrcmd_out("ms"), "el2=0 kernel=0 cpus_on=0 kbd=0"));

    crashes = 2;
    fake_mem_set_serror(true);
    fault_frame(0x1234);
    mbox.main_stage = DBG_STAGE_PARKED;
    tick(250);
    CHECK(strstr(qrcmd_out("ms"), "ms: stage=PARKED hb=250 fault=1 crashes=2 serror=1 "));
    CHECK(strstr(qrcmd_out("ms now"), "bad arguments"));
    CHECK(last_is("E01"));
    ms_no_guest();
}

/* a launcher may reset the M5 over a guest that is OFF (PSCI SYSTEM_OFF, the "Windows has shut down" panel), never over one that runs */
TEST(mon_ms_off_is_the_guest_did_system_off) {
    const char *t;

    start();
    ms_guest(0x10137faa800ULL, 0);
    t = qrcmd_out("ms");
    CHECK(strstr(t, "kbd=0 up="));
    CHECK(strstr(t, " off=0 vcpus=")); /* a running guest */
    CHECK_EQ(strlen(t) < 160, 1);
    mbox.guest_off = 1; /* EL2 set it where it parked the guest on the shutdown panel */
    t = qrcmd_out("ms");
    CHECK(strstr(t, "ms: stage=IN_UEFI "));
    CHECK(strstr(t, " off=1 vcpus="));
    CHECK(strstr(qrcmd_out("wait uefi"), "wait: reached\nms: stage=IN_UEFI "));
    CHECK(strstr(qrcmd_out("wait uefi"), " off=1 vcpus=")); /* the same word after a wait */
    mbox.guest_off = 0;
    ms_no_guest();
}

TEST(mon_wait_answers_when_the_milestone_is_there) {
    const char *t;

    start();
    ms_guest(0x10137faa800ULL, 0);
    qrcmd_send("wait kernel -t 2000");
    tick(500);
    CHECK_STR(collect(drain()), ""); /* held: the guest is still in the firmware */
    el2st.vbar_tracked = 0xfffff802f9a36800ULL;
    tick(10); /* the pages are read every 10 ms */
    t = collect(drain());
    CHECK(strstr(t, "wait: reached\nms: stage=IN_UEFI hb=510 fault=0 crashes=0 serror=0 el2=1 kernel=1 cpus_on=1 kbd=0 up="));
    CHECK(last_is("OK"));

    t = qrcmd_out("wait kernel"); /* already there: no waiting */
    CHECK(strstr(t, "wait: reached\nms: "));
    CHECK(last_is("OK"));
    t = qrcmd_out("wait uefi");
    CHECK(strstr(t, "wait: reached\n"));

    qrcmd_send("wait kbd -t 100");
    tick(99);
    CHECK_STR(collect(drain()), "");
    tick(1);
    t = collect(drain());
    CHECK(strstr(t, "wait: timeout\nms: stage=IN_UEFI"));
    CHECK(strstr(t, "kbd=0"));
    CHECK(last_is("E01"));

    qrcmd_send("wait kbd"); /* 10 s by default */
    tick(9000);
    CHECK_STR(collect(drain()), "");
    vpage.ms_t[VX_MS_CONFIGURED] = 3;
    tick(10);
    CHECK(strstr(collect(drain()), "wait: reached\n"));
    CHECK(strstr(qrcmd_out("info"), "main: IN_UEFI")); /* the stub serves the next command */
    ms_no_guest();
}

TEST(mon_wait_ends_when_the_main_core_parks) {
    const char *t;

    start();
    ms_guest(0x10137faa800ULL, 0);
    qrcmd_send("wait kbd -t 60000");
    tick(1000);
    CHECK_STR(collect(drain()), "");
    mbox.main_stage = DBG_STAGE_PARKED; /* a guest FATAL parks the main core: nothing more will be reached */
    tick(10);
    t = collect(drain());
    CHECK(strstr(t, "wait: failed\nms: stage=PARKED"));
    CHECK(last_is("E01"));

    mbox.main_stage = DBG_STAGE_IN_UEFI;
    fault_frame(0x1234);
    t = qrcmd_out("wait kbd");
    CHECK(strstr(t, "wait: failed\n"));
    CHECK(strstr(t, "fault=1"));
    ms_no_guest();
}

TEST(mon_wait_arguments_and_cancel) {
    start();
    ms_no_guest();
    CHECK(strstr(qrcmd_out("wait"), "bad arguments"));
    CHECK(strstr(qrcmd_out("wait setup"), "bad arguments"));
    CHECK(strstr(qrcmd_out("wait kbd extra"), "bad arguments"));
    CHECK(strstr(qrcmd_out("wait kbd -t 600001"), "bad arguments"));
    CHECK(strstr(qrcmd_out("wait mainloop"), "wait: reached\nms: stage=MAINLOOP"));
    CHECK_EQ(mon.wait_what, 0);

    qrcmd_send("wait kbd -t 600000");
    tick(100);
    CHECK_EQ(mon.wait_what != 0, 1);
    mon_cancel(&mon); /* the session closed: nobody listens, the wait is over */
    CHECK_EQ(mon.wait_what, 0);
    CHECK_EQ(mon_poll(&mon, &(struct dbg_mon_out){text, 0, sizeof text}, fake_now), MON_OK);
}

/* The daily KC's ANS boot start (nvme_s1.h): only a kernel-collection-layout image, only when BOOT_STATUS does not say the firmware booted. */
TEST(nvme_kc_boot_start_only_for_a_kc_layout_with_ans_not_booted) {
    CHECK(nvme_s1_kc_boot_start(true, 0));                     /* KC install, ANS stopped */
    CHECK(nvme_s1_kc_boot_start(true, 0xdeadbeef));
    CHECK(!nvme_s1_kc_boot_start(true, 0xde71ce55));            /* iBoot booted it: the normal path */
    CHECK(!nvme_s1_kc_boot_start(false, 0));                    /* a raw-layout image keeps the gate */
    CHECK(!nvme_s1_kc_boot_start(false, 0xde71ce55));
}
