// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "agx_test.h"
#include "fake_os.h"
#include "agx_gpu.h"

/* S4: agx_gpu_wait and friends over a zeroed device (no firmware: rtkit NULL, rings unbound). */

static fake_os f;
static struct agx_gpu g;
static unsigned steps, last_step;

static void setup(void)
{
    fake_os_init(&f);
    memset(&g, 0, sizeof g);
    g.dev.os = &f.os;
    steps = 0;
    last_step = 99;
}

static void count_step(void *ctx, uint32_t i)
{
    (void)ctx;
    steps++;
    last_step = i;
}

static unsigned polls_left;
static _Bool done_after(struct agx_gpu *gg)
{
    (void)gg;
    return polls_left-- == 0;
}

static _Bool fault_now(agx_os *os)
{
    (void)os;
    return 1;
}

TEST(wait_runs_ms_steps_with_a_ms_delay_each_and_the_step_hook_first) {
    uint32_t ev = 7, dr = 9;

    setup();
    CHECK_EQ(agx_gpu_wait(&g, 5, NULL, count_step, NULL, &ev, &dr), 5);
    CHECK_EQ(steps, 5);
    CHECK_EQ(last_step, 4);
    CHECK_EQ(f.udelays, 5);
    CHECK_EQ(f.udelay_us, 5000);
    CHECK_EQ(ev, 7); /* no rtkit, no rings: nothing added */
    CHECK_EQ(dr, 9);
}

TEST(wait_stops_when_done_and_checks_done_before_the_first_step) {
    setup();
    polls_left = 3;
    CHECK_EQ(agx_gpu_wait(&g, 50, done_after, count_step, NULL, NULL, NULL), 3);
    CHECK_EQ(steps, 3);
    polls_left = 0;
    CHECK_EQ(agx_gpu_wait(&g, 50, done_after, count_step, NULL, NULL, NULL), 0);
}

TEST(wait_ends_at_once_on_a_latched_fault_or_a_fatal_sapt_fault) {
    setup();
    f.os.faulted = fault_now;
    CHECK_EQ(agx_gpu_wait(&g, 10, NULL, count_step, NULL, NULL, NULL), 0);
    CHECK_EQ(f.udelays, 0);
    f.os.faulted = NULL;
    g.dev.sapt_fatal = 1;
    CHECK_EQ(agx_gpu_wait(&g, 10, NULL, count_step, NULL, NULL, NULL), 0);
}

TEST(wait_with_ms_zero_and_null_hooks_is_a_no_op) {
    setup();
    CHECK_EQ(agx_gpu_wait(&g, 0, NULL, NULL, NULL, NULL, NULL), 0);
    CHECK_EQ(agx_gpu_wait(&g, 2, NULL, NULL, NULL, NULL, NULL), 2);
}

TEST(regs_ok_is_one_without_idle_off_and_zero_with_idle_off_and_no_power_block) {
    setup();
    CHECK(agx_gpu_regs_ok(&g));
    g.fw.params.pwr_idle_off = 1;
    CHECK(!agx_gpu_regs_ok(&g)); /* res[T1].va == NULL */
    CHECK_EQ(f.cleans, 0);
}

TEST(poll_and_drain_without_firmware_are_quiet) {
    uint32_t ev = 5;

    setup();
    CHECK_EQ(agx_gpu_poll_rtkit(&g, &ev), AGX_OK);
    CHECK_EQ(agx_gpu_drain_both(&g), 0);
    (void)agx_gpu_dm_done(&g); /* both run on a zeroed device without a fault */
    (void)agx_gpu_nop_done(&g);
}

/* S5: agx_gpu_setup maps the inputs onto the device the way agx_fwboot_boot did */
TEST(setup_wires_the_device_and_maps_the_inputs) {
    struct agx_gpu_in in;

    setup();
    memset(&in, 0, sizeof in);
    in.handoff_pa = 0x10000;
    in.handoff_size = 0x4000;
    in.shl2_pa = 0x20000;
    in.shl2_size = 0x4000;
    in.shl2_write_ok = 1;
    in.fw1_absent = 1;
    in.fw1_boot = 1;
    in.fw1_pwrctl = 1;
    in.hw_afr = 5;
    in.pwr_idle_off = 1;
    in.perf_mhz[3] = 700;
    in.ksm_gen_valloc = 1;
    in.rtkit_buf_flags = 3;
    in.regwin_fwva = 0x1234000;
    in.pio_regions = 1;
    in.init_magic = AGX_INIT_MAGIC_3514_60;
    CHECK_EQ(agx_gpu_setup(&g, &f.os, &in, 0x80000000ull), 0);
    CHECK_EQ(g.dev.winram_top, 0x80000000ull);
    CHECK(g.dev.uat == &g.uat && g.dev.rtkit == &g.rtkit && g.dev.fw == &g.fw && g.dev.chans == &g.chans && g.dev.mm == &g.mm);
    CHECK(g.dev.asc_outbox_late);
    CHECK_EQ(g.handoff.pa, 0x10000);
    CHECK_EQ(g.fw.params.shl2_pa, 0x20000);
    CHECK(g.fw.params.shl2_write_ok);
    CHECK(!g.fw.params.fw1_absent); /* booting GFX1 means the macOS init words */
    CHECK(g.fw.params.fw1_pwrctl);
    CHECK_EQ(g.fw.params.hw_afr, 5);
    CHECK(g.fw.params.pwr_idle_off);
    CHECK_EQ(g.fw.params.perf_mhz[3], 700);
    CHECK(g.ksm.gen_layout && g.ksm.gen_valloc);
    CHECK(g.bu.armed);
    CHECK(g.bu.dev == &g.dev && g.bu.fw == &g.fw && g.bu.handoff == &g.handoff);
    CHECK(g.bu.map_phys == f.os.map_phys && g.bu.unmap_phys == f.os.unmap_phys);
    CHECK_EQ(g.bu.rtkit_buf_flags, 3);
    CHECK_EQ(g.bu.regwin_fwva, 0x1234000);
    CHECK(g.bu.pio_regions);
    CHECK(g.bu.ksm == &g.ksm);
    CHECK(g.bu.fw1 == &g.fw1);
    /* another image: no KSM block; no role 1: fw1_absent kept, idle-off needs role 1 */
    setup();
    in.init_magic = 0;
    in.fw1_boot = 0;
    CHECK_EQ(agx_gpu_setup(&g, &f.os, &in, 1), 0);
    CHECK(g.bu.ksm == NULL && g.bu.fw1 == NULL);
    CHECK(g.fw.params.fw1_absent);
    CHECK(!g.fw.params.pwr_idle_off);
    CHECK_EQ(g.fw.params.hw_afr, 0);
}

TEST(after_ready_follows_the_ksm_pointer_and_leaves_the_rings_unbound_without_firmware) {
    setup();
    g.bu.ksm = &g.ksm;
    agx_gpu_after_ready(&g, 2);
    CHECK(g.ksm_on);
    CHECK(!g.rings);
}

/* S6: stamps, once-only hardware config, the NOP knob decode (no KSM resources allocated: the send is refused, the knobs are still set) */
TEST(next_stamp_counts_jobs_and_leaves_the_value_in_nop_v) {
    setup();
    CHECK_EQ(agx_gpu_next_stamp(&g), 0x5a5a0001u);
    CHECK_EQ(agx_gpu_next_stamp(&g), 0x5a5a0002u);
    CHECK_EQ(g.nop_v, 0x5a5a0002u);
    CHECK_EQ(g.nops, 2);
}

TEST(hw_config_once_is_a_no_op_when_the_queue_is_already_configured) {
    setup();
    g.ksm.hw = 1;
    CHECK(!agx_gpu_hw_config_once(&g));
    CHECK_EQ(f.nwrites, 0);
}

TEST(nop_send_decodes_the_kind_knobs_into_the_ksm_fields) {
    setup();
    (void)agx_gpu_nop_send(&g, 0x4c800 | 0x1000 | 0x2000 | 0x4000 | 0x8000);
    CHECK_EQ(g.ksm.cl_store, 4);
    CHECK(g.ksm.cl_scratch && g.ksm.cl_tail && g.ksm.cl_zero);
    CHECK_EQ(g.ksm.cl_uma, 1);
    CHECK_EQ(g.ksm.cl_ubase, 0x10000000000ull);
    CHECK_EQ(g.ksm.cl_state0, 0); /* 0x400, not 0x500 */
    (void)agx_gpu_nop_send(&g, 0x500);
    CHECK_EQ(g.ksm.cl_state0, 0x0eu);
    CHECK_EQ(g.ksm.cl_store, 0);
    CHECK(agx_gpu_nop_send(&g, 0) != AGX_OK); /* no KSM resources */
}

TEST(ctx_attach_failure_records_nothing) {
    setup();
    CHECK(agx_gpu_ctx_attach(&g, 2) != AGX_OK); /* no UAT on the zeroed device */
    CHECK_EQ(g.ctx_att, 0);
}

/* S7: recovery handshake over a host buffer standing in for the firmware's e730 region; a scripted "firmware" in the step hook */
static uint8_t rec_mem[0x6000] __attribute__((aligned(64)));
static enum agx_gpu_rec_ev rec_log_ev[32];
static uint32_t rec_log_a[32];
static unsigned rec_nev, rec_waits, rec_fw_acks;
static _Bool rec_fw_resets; /* the scripted firmware answers state 2 with state 3 */

static volatile uint32_t *rec_w(uint32_t off)
{
    return (volatile uint32_t *)(rec_mem + 0x100 + off);
}

static void rec_setup(void)
{
    setup();
    memset(rec_mem, 0, sizeof rec_mem);
    g.fw.res[AGX_FWRES_T2].va = rec_mem;
    g.fw.t2_off[AGX_FWINIT_T2_E730] = 0x100;
    g.dev.rtkit = &g.rtkit;
    g.ready = 1;
    g.ksm_on = 1;
    rec_nev = rec_waits = rec_fw_acks = 0;
    rec_fw_resets = 1;
}

static void rec_event(void *ctx, enum agx_gpu_rec_ev ev, uint32_t a)
{
    (void)ctx;
    if (rec_nev < 32) {
        rec_log_ev[rec_nev] = ev;
        rec_log_a[rec_nev] = a;
        rec_nev++;
    }
}

static void rec_wait_begin(void *ctx)
{
    (void)ctx;
    rec_waits++;
}

static void rec_fw_step(void *ctx, uint32_t i)
{
    (void)ctx;
    (void)i;
    if (rec_fw_resets && *rec_w(AGX_GPU_REC_ST) == 2) {
        *rec_w(AGX_GPU_REC_ST) = 3;
        rec_fw_acks++;
    }
}

TEST(recover_refuses_without_a_ready_boot_and_with_a_busy_handshake) {
    struct agx_gpu_hooks h = {rec_wait_begin, rec_fw_step, NULL, rec_event, NULL};

    rec_setup();
    g.ksm_on = 0;
    CHECK_EQ(agx_gpu_recover(&g, 1, 10, &h), -1);
    CHECK_EQ(agx_gpu_recover(NULL, 1, 10, &h), -1);
    CHECK_EQ(rec_nev, 0);
    g.ksm_on = 1;
    *rec_w(AGX_GPU_REC_ST) = 2; /* neither 0 (idle) nor 1 (the firmware stopped itself) */
    CHECK_EQ(agx_gpu_recover(&g, 1, 10, &h), 1);
    CHECK_EQ(rec_nev, 2);
    CHECK_EQ(rec_log_ev[0], AGX_GPU_REC_EV_BEFORE);
    CHECK_EQ(rec_log_ev[1], AGX_GPU_REC_EV_REFUSED);
    CHECK_EQ(*rec_w(AGX_GPU_REC_ST), 2); /* untouched */
}

TEST(recover_after_a_self_stop_acks_waits_for_the_reset_and_releases_the_state) {
    struct agx_gpu_hooks h = {rec_wait_begin, rec_fw_step, NULL, rec_event, NULL};
    static const enum agx_gpu_rec_ev want[] = {AGX_GPU_REC_EV_BEFORE, AGX_GPU_REC_EV_SELF, AGX_GPU_REC_EV_STOPPED, AGX_GPU_REC_EV_WATCH_OPEN,
                                               AGX_GPU_REC_EV_WATCH_STEP, AGX_GPU_REC_EV_WATCH_END, AGX_GPU_REC_EV_RESET_DONE, AGX_GPU_REC_EV_AFTER,
                                               AGX_GPU_REC_EV_COMPLETE};

    rec_setup();
    *rec_w(AGX_GPU_REC_ST) = 1; /* the firmware stopped itself, count 1 */
    rec_w(AGX_GPU_REC_CNT)[0] = 1;
    CHECK_EQ(agx_gpu_recover(&g, 1, 100, &h), 0);
    CHECK_EQ(rec_nev, sizeof want / sizeof want[0]);
    for (unsigned i = 0; i < sizeof want / sizeof want[0]; i++)
        CHECK_EQ(rec_log_ev[i], want[i]);
    CHECK_EQ(rec_log_a[4], 1);  /* one 1-ms slice: the firmware answered in the first step */
    CHECK_EQ(rec_log_a[6], 1);  /* reset done after 1 ms */
    CHECK_EQ(rec_log_a[8], 1);  /* level */
    CHECK_EQ(rec_fw_acks, 1);
    CHECK_EQ(g.rec_n, 0);       /* count - 1 */
    CHECK_EQ(*rec_w(AGX_GPU_REC_ST), 0);
    CHECK_EQ(rec_waits, 2);     /* the reset wait slice and the release wait (the stop wait is skipped for a self stop) */
    CHECK(g.ksm.hw == 0);       /* cleared; level 1 does not write it again */
    CHECK_EQ(g.dev.rtkit->trace, 0);
}

/* F6V3.md Q1: a firmware MMU-fault stop (kind 3, source word 0x14 = d800 5 as in agx-int-113 p113a) whose fault record stays latched only until the reset after the ack; agx_gpu_recover
 * reads it before the ack, writes nothing but d800 and puts it back, and copies table 1 entry 5 */
static uint8_t snap_t1[0x400] __attribute__((aligned(64)));
static void fault_bank_read(struct fake_os *fo, uint64_t addr)
{
    const uint64_t sel = fake_os_get64(fo, g.dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_SEL);
    const _Bool latched = *rec_w(AGX_GPU_REC_ST) == 1; /* the firmware's reset (state 3) clears it */

    if (addr != g.dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_STAT && addr != g.dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_ADDR)
        return;
    /* valid, Page Invalid, read, requestor 0x2b, ctx 2 */
    fake_os_set64(fo, g.dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_STAT, latched && sel == 5 ? (1u | 1u << 4 | 0x2bu << 9 | 2u << 17) : 0);
    fake_os_set64(fo, g.dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_ADDR, latched && sel == 5 ? 0x1000ebe0040ull >> 6 : 0);
}

/* UMABIND report (rec_uma_snap): its only register writes are the two USC pipe selects 0xa010 / 0xa000 */
static int uma_select_write(const struct fake_os_write *w)
{
    return w->addr == g.dev.gfx_base + 0xa010 || w->addr == g.dev.gfx_base + 0xa000;
}

TEST(recover_after_a_kind_3_self_stop_snapshots_the_mmu_fault_before_the_ack) {
    struct agx_gpu_hooks h = {rec_wait_begin, rec_fw_step, NULL, rec_event, NULL};
    size_t nw;
    const struct fake_os_write *w;

    rec_setup();
    memset(snap_t1, 0, sizeof snap_t1);
    g.dev.gfx_base = 0x2300000000ull;
    g.fw.res[AGX_FWRES_T1].va = snap_t1;
    g.fw.res[AGX_FWRES_T1].bytes = sizeof snap_t1;
    g.fw.t1_off[AGX_FWINIT_T1_REC] = 0x100;
    snap_t1[0x100 + 0x48] = 3;           /* the block's kind */
    snap_t1[0x100 + 0x20] = 1;           /* F:0x9938: valid */
    g.jsnap.valid = 1;
    g.jsnap.job_n = 6;
    g.jsnap.ctx = 2;
    *rec_w(AGX_GPU_REC_ST) = 1;
    rec_w(AGX_GPU_REC_CNT)[0] = 1;
    *rec_w(AGX_E730_RCV_KIND) = 3;
    *rec_w(AGX_E730_RCV_SELECT) = 0x14;
    fake_os_set64(&f, g.dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_SEL, 0x100);
    f.on_read = fault_bank_read;
    CHECK_EQ(agx_gpu_recover(&g, 1, 100, &h), 0);
    f.on_read = NULL;
    CHECK_EQ(g.fsnap.valid, 1);
    CHECK_EQ(g.fsnap.taken, 1);
    CHECK_EQ(g.fsnap.sel, 5);
    CHECK_EQ(g.fsnap.st & 1, 1);
    CHECK_EQ(g.fsnap.aw, 0x1000ebe0040ull >> 6);
    CHECK_EQ(g.fsnap.nbank, 0);
    CHECK_EQ(g.fsnap.job_n, 6);
    CHECK_EQ(g.fsnap.ctx, 2);
    CHECK_EQ(g.fsnap.rec_cnt, 1);
    CHECK(g.fsnap.blk_ok && g.fsnap.blk[0x20 / 4] == 1 && g.fsnap.blk[0x48 / 4] == 3);
    {
        int seen = 0;

        for (unsigned i = 0; i < f.nlog && i < 64; i++)
            seen |= strstr(f.log_hist[i], "MMU fault at the firmware stop (before the ack): d800 0x5 status 0x45611 Page Invalid read va 0x1000ebe0040 requestor 43 ctx 2 level 0 (last kicked job_n 6 ctx 2)") != NULL;
        CHECK(seen);
    }
    w = fake_os_writes(&f, &nw); /* register writes: d800 only, the old value last */
    CHECK(nw >= 2);
    for (size_t i = 0; i < nw; i++)
        if (!uma_select_write(&w[i]))
            CHECK_EQ(w[i].addr, g.dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_SEL);
    CHECK_EQ(fake_os_last_write(&f)->value, 0x100);
    CHECK_EQ(*rec_w(AGX_GPU_REC_ST), 0);
    /* after the reset the live record is gone: what a report taken later would read */
    fake_os_set64(&f, g.dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_SEL, 5);
    f.on_read = fault_bank_read;
    CHECK_EQ(agx_rd64(&f.os, g.dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_STAT), 0);
    f.on_read = NULL;
}

TEST(recover_takes_no_fault_snapshot_for_a_self_stop_of_another_kind) {
    struct agx_gpu_hooks h = {rec_wait_begin, rec_fw_step, NULL, rec_event, NULL};
    size_t nw;

    rec_setup();
    g.dev.gfx_base = 0x2300000000ull;
    *rec_w(AGX_GPU_REC_ST) = 1;
    rec_w(AGX_GPU_REC_CNT)[0] = 1;
    *rec_w(AGX_E730_RCV_KIND) = 2;       /* not an MMU fault */
    CHECK_EQ(agx_gpu_recover(&g, 1, 100, &h), 0);
    CHECK_EQ(g.fsnap.taken, 0);
    {
        const struct fake_os_write *w = fake_os_writes(&f, &nw);

        CHECK_EQ(nw, 10); /* the UMABIND report: 4 pipes x 2 selects, put back */
        for (size_t i = 0; i < nw; i++)
            CHECK(uma_select_write(&w[i]));
    }
}

/* P9HANG.md round 7: a host-requested stop (our timeout recovery of a hang without stamps: packet kind 0, select 0; host flag 1 as run 155 read it after its recovery) scans every
 * bank at state 1; the fault sits in bank d800 5.  The stop request itself (agx_gpu_recover's kick, host_req) needs the mailbox, which this fake does not have. */
TEST(recover_after_a_host_stop_scans_every_mmu_fault_bank_before_the_ack) {
    struct agx_gpu_hooks h = {rec_wait_begin, rec_fw_step, NULL, rec_event, NULL};
    size_t nw;
    const struct fake_os_write *w;
    int seen = 0;

    rec_setup();
    g.dev.gfx_base = 0x2300000000ull;
    *rec_w(AGX_GPU_REC_ST) = 1;
    rec_w(AGX_GPU_REC_CNT)[0] = 1;
    *rec_w(AGX_GPU_REC_HOST) = 1;
    fake_os_set64(&f, g.dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_SEL, 0x100);
    f.on_read = fault_bank_read;
    CHECK_EQ(agx_gpu_recover(&g, 1, 100, &h), 0);
    f.on_read = NULL;
    CHECK_EQ(g.fsnap.valid, 1);
    CHECK_EQ(g.fsnap.sel, 0);
    CHECK_EQ(g.fsnap.st & 1, 0);
    CHECK_EQ(g.fsnap.nbank, 1);
    CHECK_EQ(g.fsnap.bsel[0], 5);
    CHECK_EQ(g.fsnap.baw[0], 0x1000ebe0040ull >> 6);
    for (unsigned i = 0; i < f.nlog && i < 64; i++)
        seen |= strstr(f.log_hist[i], "host stop (kind 0): no MMU fault in bank d800 0x0 (status 0x0), 1 other bank(s) latched: first d800 0x5 status 0x45611") != NULL;
    CHECK(seen);
    w = fake_os_writes(&f, &nw); /* register writes: d800 only, the old value last */
    CHECK(nw >= 2);
    for (size_t i = 0; i < nw; i++)
        if (!uma_select_write(&w[i]))
            CHECK_EQ(w[i].addr, g.dev.gfx_base + AGX_GFX_OFF_MMU_FAULT_SEL);
    CHECK_EQ(fake_os_last_write(&f)->value, 0x100);
}

TEST(recover_logs_the_umabind_report_with_the_context_store_marker_and_puts_the_pipe_selects_back) {
    struct agx_gpu_hooks h = {rec_wait_begin, rec_fw_step, NULL, rec_event, NULL};
    static uint8_t r3[0x2300];
    int seen = 0;

    rec_setup();
    g.dev.gfx_base = 0x2300000000ull;
    g.rnd.allocated = 1;
    g.rnd.b[AGX_RB_3D].va = r3;
    r3[0x222f] = 1;
    *rec_w(AGX_GPU_REC_ST) = 1;
    rec_w(AGX_GPU_REC_CNT)[0] = 1;
    fake_os_set64(&f, g.dev.gfx_base + 0xa010, 7);
    CHECK_EQ(agx_gpu_recover(&g, 1, 100, &h), 0);
    for (unsigned i = 0; i < f.nlog && i < 64; i++)
        seen |= strstr(f.log_hist[i], "UMABIND report: instance -1: 3D rec +0x222f 0x1 ") != NULL;
    CHECK(seen);
    CHECK_EQ(agx_rd64(&f.os, g.dev.gfx_base + 0xa010), 7);
}

TEST(recover_reports_a_reset_that_never_completes_after_the_full_wait) {
    struct agx_gpu_hooks h = {rec_wait_begin, rec_fw_step, NULL, rec_event, NULL};

    rec_setup();
    rec_fw_resets = 0;
    *rec_w(AGX_GPU_REC_ST) = 1;
    rec_w(AGX_GPU_REC_CNT)[0] = 1;
    CHECK_EQ(agx_gpu_recover(&g, 1, 4, &h), 1);
    CHECK_EQ(rec_log_ev[rec_nev - 1], AGX_GPU_REC_EV_RESET_TIMEOUT);
    CHECK_EQ(rec_log_ev[rec_nev - 2], AGX_GPU_REC_EV_WATCH_END);
    CHECK_EQ(rec_log_a[rec_nev - 2], 4); /* the whole ms */
    CHECK_EQ(*rec_w(AGX_GPU_REC_ST), 2); /* not released */
}

TEST(recover_level_2_with_a_render_context_drops_its_queue_registration_only_when_the_handshake_completes) {
    struct agx_gpu_hooks h = {rec_wait_begin, rec_fw_step, NULL, rec_event, NULL};

    rec_setup();
    g.rnd.allocated = 1;
    g.rnd.queues = 1;
    g.rnd.hw[0] = g.rnd.hw[1] = 1;
    rec_fw_resets = 0; /* a failed handshake leaves the render state alone */
    *rec_w(AGX_GPU_REC_ST) = 1;
    rec_w(AGX_GPU_REC_CNT)[0] = 1;
    CHECK_EQ(agx_gpu_recover(&g, 2, 3, &h), 1);
    CHECK_EQ(g.rnd.queues, 1);
    CHECK_EQ(g.rnd.hw[0], 1);
    rec_nev = 0;
    rec_fw_resets = 1;
    *rec_w(AGX_GPU_REC_ST) = 1;
    CHECK_EQ(agx_gpu_recover(&g, 2, 3, &h), 0);
    CHECK_EQ(g.rnd.queues, 0);
    CHECK_EQ(g.rnd.hw[0], 0);
    CHECK_EQ(g.rnd.hw[1], 0);
    CHECK_EQ(rec_log_ev[rec_nev - 1], AGX_GPU_REC_EV_RENDER_INVALID);
    CHECK_EQ(rec_log_a[rec_nev - 2], 2); /* COMPLETE carries the level */
    /* FWREC.md Q4 experiment (RecKeepQueues): the kext re-sends no queue registration after a recovery; the switch keeps it */
    g.rnd.queues = 1;
    g.rnd.hw[0] = g.rnd.hw[1] = 1;
    g.rec_keep_queues = 1;
    rec_nev = 0;
    *rec_w(AGX_GPU_REC_ST) = 1;
    CHECK_EQ(agx_gpu_recover(&g, 2, 3, &h), 0);
    CHECK_EQ(g.rnd.queues, 1);
    CHECK_EQ(g.rnd.hw[0], 1);
    CHECK(rec_log_ev[rec_nev - 1] != AGX_GPU_REC_EV_RENDER_INVALID);
    g.rec_keep_queues = 0;
}

/* SECRF F1 (P205-SEC rp1): the firmware crashed inside our ack of its fault-stop; its crash-log offer came in the ack's millisecond and the reset never did. The scripted firmware here answers
 * the ack with a crash-log offer instead of state 3. The watch must end on the offer (rc 2, after the first 1 ms slice, not the whole budget), mark the firmware crashed, leave REC_ST at 2. */
static _Bool rec_fw_crashes;
static void rec_fw_step_crash(void *ctx, uint32_t i)
{
    (void)ctx;
    (void)i;
    if (rec_fw_crashes && *rec_w(AGX_GPU_REC_ST) == 2) {
        g.dev.rtkit->crash_offers++;
        rec_fw_crashes = 0; /* the offer arrives once */
    }
}

TEST(recover_ends_its_reset_watch_on_the_crash_log_offer_and_returns_2) {
    struct agx_gpu_hooks h = {rec_wait_begin, rec_fw_step_crash, NULL, rec_event, NULL};

    rec_setup();
    rec_fw_crashes = 1;
    *rec_w(AGX_GPU_REC_ST) = 1;
    rec_w(AGX_GPU_REC_CNT)[0] = 1;
    CHECK_EQ(agx_gpu_recover(&g, 2, 3000, &h), 2);
    CHECK(g.fw_crashed);
    CHECK_EQ(rec_log_ev[rec_nev - 1], AGX_GPU_REC_EV_RESET_TIMEOUT);
    CHECK_EQ(rec_log_a[rec_nev - 1], 1);  /* 1 = the crash, 0 = the plain timeout */
    CHECK_EQ(rec_log_a[rec_nev - 2], 1);  /* WATCH_END after one 1-ms step, not 3000 ms */
    CHECK_EQ(*rec_w(AGX_GPU_REC_ST), 2);  /* not released, not reset */
    CHECK_EQ(g.dev.rtkit->trace, 0);
    CHECK(strstr(f.last_log, "the firmware crashed after the ack") != NULL);
}

static void rec_fw1_crash_step(void *ctx, uint32_t i)
{
    (void)ctx;
    (void)i;
    if (*rec_w(AGX_GPU_REC_ST) == 2)
        g.fw1.rtkit.crash_offers++;
}

TEST(recover_counts_the_second_firmware_roles_crash_offer_too) {
    struct agx_gpu_hooks h = {rec_wait_begin, NULL, NULL, rec_event, NULL};

    rec_setup();
    *rec_w(AGX_GPU_REC_ST) = 1;
    rec_w(AGX_GPU_REC_CNT)[0] = 1;
    g.fw1.dev.rtkit = &g.fw1.rtkit;
    g.dev.rtkit->crash_offers = 5; /* offers from before the ack do not count */
    g.fw1.rtkit.crash_offers = 2;
    CHECK_EQ(agx_gpu_recover(&g, 2, 3, &h), 1); /* nothing new: the plain timeout */
    CHECK(!g.fw_crashed);
    *rec_w(AGX_GPU_REC_ST) = 1;
    h.step = rec_fw1_crash_step;
    CHECK_EQ(agx_gpu_recover(&g, 2, 3000, &h), 2);
    CHECK(g.fw_crashed);
    g.fw1.dev.rtkit = NULL;
}

TEST(recover_without_a_crash_offer_is_unchanged_complete_and_timeout) {
    struct agx_gpu_hooks h = {rec_wait_begin, rec_fw_step, NULL, rec_event, NULL};

    rec_setup();
    *rec_w(AGX_GPU_REC_ST) = 1;
    rec_w(AGX_GPU_REC_CNT)[0] = 1;
    CHECK_EQ(agx_gpu_recover(&g, 1, 100, &h), 0);
    CHECK(!g.fw_crashed);
    rec_setup();
    rec_fw_resets = 0;
    *rec_w(AGX_GPU_REC_ST) = 1;
    rec_w(AGX_GPU_REC_CNT)[0] = 1;
    CHECK_EQ(agx_gpu_recover(&g, 1, 4, &h), 1);
    CHECK(!g.fw_crashed);
    CHECK_EQ(rec_log_a[rec_nev - 1], 0);
}

/* SECRF D1: RECPOOL lines before the ack, read only: the active instance and a live bystander, with the stand-ins' pending flag +0x64 */
static uint8_t pms_a[0x2000] __attribute__((aligned(64))), pms_b[0x2000] __attribute__((aligned(64)));
TEST(recover_writes_one_recpool_line_per_instance_before_the_ack_and_changes_nothing) {
    struct agx_gpu_hooks h = {rec_wait_begin, rec_fw_step, NULL, rec_event, NULL};
    static struct agx_gpu_rctx_pool pool;
    unsigned lines = 0, pend1 = 0;

    rec_setup();
    memset(pms_a, 0, sizeof pms_a);
    memset(pms_b, 0, sizeof pms_b);
    memset(&pool, 0, sizeof pool);
    g.rnd.allocated = 1;
    g.rnd.b[AGX_RB_PMS].va = pms_a;
    pool.state[1] = AGX_RSLOT_LIVE;
    pool.rc[1].ctx = 3;
    pool.rc[1].rnd.allocated = 1;
    pool.rc[1].rnd.b[AGX_RB_PMS].va = pms_b;
    *(uint32_t *)(pms_b + AGX_RND_PM_UMAST + 0x64) = 1;  /* the bystander's TA stand-in: pending */
    *(uint32_t *)(pms_b + AGX_RND_PM_UMAST3 + 0x08) = 0; /* id 0 */
    pool.state[2] = AGX_RSLOT_FREE;
    g.pool_log = &pool;
    g.rec_pb_release = 0;
    *rec_w(AGX_GPU_REC_ST) = 1;
    rec_w(AGX_GPU_REC_CNT)[0] = 1;
    CHECK_EQ(agx_gpu_recover(&g, 1, 100, &h), 0);
    for (unsigned i = 0; i < f.nlog && i < 64; i++)
        if (strstr(f.log_hist[i], "RECPOOL: slot ") != NULL) {
            lines++;
            pend1 += strstr(f.log_hist[i], "RECPOOL: slot 1 ctx 3 state 1 ") != NULL && strstr(f.log_hist[i], "TA stand-in id 0 pend 1 ") != NULL;
        }
    CHECK_EQ(lines, 2);
    CHECK_EQ(pend1, 1);
    CHECK_EQ(*(uint32_t *)(pms_b + AGX_RND_PM_UMAST + 0x64), 1); /* read only */
    /* off: no lines, same result */
    g.recpool_off = 1;
    memset(f.log_hist, 0, sizeof f.log_hist);
    f.nlog = 0;
    *rec_w(AGX_GPU_REC_ST) = 1;
    CHECK_EQ(agx_gpu_recover(&g, 1, 100, &h), 0);
    for (unsigned i = 0; i < 64; i++)
        CHECK(f.log_hist[i][0] == 0 || strstr(f.log_hist[i], "RECPOOL") == NULL);
    g.pool_log = NULL;
}

TEST(rec_after_budget_is_below_dxgkrnls_two_seconds) {
    CHECK(AGX_GPU_REC_AFTER_MS == 1000u && AGX_GPU_REC_AFTER_MS < 2000u && AGX_GPU_RECOVER_MS > 2000u);
}

/* S6b: agx_gpu_compute_run on a zeroed device (no KSM resources: the send is refused). The full send / wait / recover / resend flow runs in the el2 suite
 * (kern_hang_*, kern_page_fault_*) over the scripted firmware. */
static unsigned cr_calls[4];
static int cr_abandon;

static int cr_before(void *ctx, uint32_t attempt)
{
    (void)ctx;
    cr_calls[0]++;
    (void)attempt;
    return cr_abandon;
}

static void cr_after_send(void *ctx)
{
    (void)ctx;
    cr_calls[1]++;
}

TEST(compute_run_stops_before_the_stamp_when_the_hook_abandons_the_chain) {
    struct agx_gpu_compute_hooks h = {0};
    struct agx_gpu_compute_res res;
    _Bool retried = 1;

    setup();
    memset(cr_calls, 0, sizeof cr_calls);
    cr_abandon = 1;
    h.before_send = cr_before;
    h.after_send = cr_after_send;
    CHECK_EQ(agx_gpu_compute_run(&g, 3, 10, &h, &retried, &res), AGX_GPU_JOB_ABANDONED);
    CHECK_EQ(cr_calls[0], 1);
    CHECK_EQ(cr_calls[1], 0);
    CHECK_EQ(g.nops, 0); /* no stamp taken */
    CHECK(retried); /* the caller's chain state is untouched */
}

TEST(compute_run_reports_a_refused_send_with_its_status_and_drops_the_go_hook) {
    struct agx_gpu_compute_hooks h = {0};
    struct agx_gpu_compute_res res;

    setup();
    memset(cr_calls, 0, sizeof cr_calls);
    cr_abandon = 0;
    h.before_send = cr_before;
    h.after_send = cr_after_send;
    g.ksm.go_hook = (void (*)(void *))cr_after_send;
    CHECK_EQ(agx_gpu_compute_run(&g, 3, 10, &h, NULL, &res), AGX_GPU_JOB_NOT_SENT);
    CHECK(res.send_st != AGX_OK);
    CHECK_EQ(cr_calls[0], 1);
    CHECK_EQ(cr_calls[1], 0); /* not sent: no after_send, no wait */
    CHECK_EQ(g.nops, 1);      /* the stamp was taken before the send, as the monitor did */
    CHECK(g.ksm.go_hook == NULL);
    CHECK_EQ(f.udelays, 0);
    CHECK_EQ(agx_gpu_compute_run(&g, 3, 10, NULL, NULL, &res), AGX_GPU_JOB_NOT_SENT); /* NULL hooks work */
}

/* S9b: render params, stage offsets, refusals (the run / event-6 / type-4 flows run in the el2 suite over the scripted firmware: render_event_6_*, render_type_4_*) */
TEST(render_params_default_to_the_knob_table_and_follow_a_knob_set_by_hand) {
    struct agx_gpu_render_params p;

    setup();
    agx_gpu_render_params_default(&g, 2, &p);
    CHECK_EQ(p.which, 2);
    CHECK(!p.force_run);
    CHECK_EQ(p.grow, agx_rnd_knob_default(AGX_RK_GROW));
    CHECK_EQ(p.t4_wait, agx_rnd_knob_default(AGX_RK_T4_WAIT));
    CHECK_EQ(p.rec_after, agx_rnd_knob_default(AGX_RK_REC_AFTER));
    CHECK_EQ(p.pm_expose, 0);
    CHECK_EQ(agx_rnd_cfg_set(&g.rnd.cfg, AGX_RK_GROW, 1), AGX_OK);
    CHECK_EQ(agx_rnd_cfg_set(&g.rnd.cfg, AGX_RK_PM_EXPOSE, 3), AGX_OK);
    agx_gpu_render_params_default(&g, 1, &p);
    CHECK_EQ(p.grow, 1);
    CHECK_EQ(p.pm_expose, 3);
}

TEST(render_run_without_a_context_or_queues_is_not_ready_and_touches_nothing) {
    struct agx_gpu_render_params p;
    struct agx_gpu_render_res res;

    setup();
    agx_gpu_render_params_default(&g, 2, &p);
    CHECK_EQ(agx_gpu_render_run(&g, &p, 10, NULL, &res), AGX_GPU_RENDER_NOT_READY);
    g.rnd.allocated = 1;
    CHECK_EQ(agx_gpu_render_run(&g, &p, 10, NULL, &res), AGX_GPU_RENDER_NOT_READY); /* allocated, queues not registered */
    CHECK_EQ(f.udelays, 0);
    CHECK_EQ(f.nwrites, 0);
}

TEST(render_stage_off_finds_the_segment_holding_the_whole_range) {
    setup();
    g.rnd.rpl.nseg = 2;
    g.rnd.rpl.src[0] = 0x1000; g.rnd.rpl.size[0] = 0x100; g.rnd.rpl.off[0] = 0;
    g.rnd.rpl.src[1] = 0x9000; g.rnd.rpl.size[1] = 0x200; g.rnd.rpl.off[1] = 0x100;
    CHECK_EQ(agx_gpu_render_stage_off(&g, 0x1010, 0x20), 0x10);
    CHECK_EQ(agx_gpu_render_stage_off(&g, 0x9100, 0x100), 0x200);
    CHECK_EQ(agx_gpu_render_stage_off(&g, 0x9100, 0x101), -1); /* past the end of the segment */
    CHECK_EQ(agx_gpu_render_stage_off(&g, 0x5000, 4), -1);
}

/* S8: contexts */
TEST(ctx_usable_needs_ids_1_to_3_and_the_generated_layout_with_the_gpu_side_placement) {
    setup();
    CHECK(!agx_gpu_ctx_usable(&g, 1));
    g.ksm.gen_layout = 1;
    CHECK(!agx_gpu_ctx_usable(&g, 1));
    g.ksm.gpu_r6 = 1;
    CHECK(agx_gpu_ctx_usable(&g, 1) && agx_gpu_ctx_usable(&g, 3));
    CHECK(!agx_gpu_ctx_usable(&g, 0) && !agx_gpu_ctx_usable(&g, AGX_GPU_UCTX_N + 1));
    CHECK(!agx_gpu_ctx_ready(&g, 2));
    g.uctx[1].ready = 1;
    CHECK(agx_gpu_ctx_ready(&g, 2) && !agx_gpu_ctx_ready(&g, 0) && !agx_gpu_ctx_ready(&g, AGX_GPU_UCTX_N + 1));
}

TEST(ctx_install_failure_clears_ready_and_records_nothing_and_select_sets_the_context) {
    uint64_t rec[2] = {1, 1};

    setup();
    g.uctx[0].ready = 1;
    CHECK(agx_gpu_ctx_install(&g, 1, 1, 0, rec) != AGX_OK); /* no UAT on the zeroed device */
    CHECK(!g.uctx[0].ready);
    CHECK_EQ(g.ctx_att, 0);
    agx_gpu_ctx_select(&g, 2);
    CHECK_EQ(g.ctx_sel, 2);
    agx_gpu_ctx_select(&g, 0);
    CHECK_EQ(g.ctx_sel, 0);
}

TEST(m1b_render_context_limit_defaults_to_the_proven_two_and_the_registry_value_raises_it_up_to_the_slot_array) {
    static struct agx_gpu_rctx_pool p;

    agx_gpu_rctx_pool_init(&p);
    CHECK_EQ(p.limit, AGX_GPU_RCTX_PROVEN);
    CHECK_EQ(agx_gpu_rctx_pool_set_limit(&p, 3), 3u);
    CHECK_EQ(agx_gpu_rctx_pool_set_limit(&p, 16), 16u);
    CHECK_EQ(agx_gpu_rctx_pool_set_limit(&p, 99), AGX_GPU_RCTX_SLOTS);
    CHECK_EQ(agx_gpu_rctx_pool_set_limit(&p, 0), 1u);
    CHECK_EQ(agx_gpu_rctx_pool_set_limit(&p, 2), 2u);
    CHECK(AGX_GPU_RCTX_SLOTS >= 3u);
}

/* ---- CompletionMode 1 (COMPLETION-IRQ.md): the wait sleeps on the wake event instead of stalling the CPU ---- */

static unsigned wake_after; /* the firmware "completes" after this many sleeps and the DPC signals */
static unsigned wake_sleeps;
static _Bool done_flag;

static void wake_script(fake_os *ff)
{
    if (++wake_sleeps == wake_after) {
        done_flag = 1;
        ff->wake_pending = 1; /* ISR -> DPC -> agx_wake_signal */
    }
}

static _Bool done_by_flag(struct agx_gpu *gg)
{
    (void)gg;
    return done_flag;
}

static void setup_event(void)
{
    setup();
    fake_os_enable_wake(&f);
    g.compl_mode = 1;
    g.compl_slice_us = 1000;
    wake_sleeps = 0;
    wake_after = 0;
    done_flag = 0;
    f.on_wake = wake_script;
}

TEST(event_wait_sleeps_and_never_stalls_the_cpu_and_returns_when_the_signal_finds_the_job_done) {
    setup_event();
    wake_after = 2;
    CHECK_EQ(agx_gpu_wait(&g, 50, done_by_flag, NULL, NULL, NULL, NULL), 0 + (uint32_t)(f.clock_ticks / 24000)); /* the value returned is the elapsed ms */
    CHECK_EQ(f.udelays, 0);          /* not one CPU stall */
    CHECK_EQ(f.wake_waits, 2);
    CHECK_EQ(g.cstat.woken, 1);
    CHECK_EQ(g.cstat.timeouts, 1);
    CHECK_EQ(g.cstat.done_after_wake, 1);
    CHECK_EQ(g.cstat.done_after_timeout, 0);
    CHECK(f.wake_wait_us <= 2000);   /* each sleep is at most the slice */
}

TEST(event_wait_without_any_signal_ends_at_the_time_budget_not_at_a_round_count) {
    uint32_t el;

    setup_event();
    el = agx_gpu_wait(&g, 7, NULL, NULL, NULL, NULL, NULL);
    CHECK(el >= 7 && el <= 8);
    CHECK_EQ(f.udelays, 0);
    CHECK_EQ(g.cstat.woken, 0);
    CHECK(g.cstat.timeouts >= 7);    /* 1 ms slices over a 7 ms budget */
    CHECK(f.clock_ticks >= 7 * 24000);
}

static void always_signal(fake_os *ff) { ff->wake_pending = 1; }

TEST(event_wait_signals_that_arrive_early_do_not_eat_the_budget) {
    uint32_t el;

    setup_event();
    f.on_wake = always_signal; /* every sleep ends at once (a chatty firmware): the clock moves 50 us per round */
    el = agx_gpu_wait(&g, 4, NULL, NULL, NULL, NULL, NULL);
    CHECK(el >= 4 && el <= 5);
    CHECK(f.wake_waits >= 70);  /* about 80 rounds of 50 us, not 4 rounds of 1 ms */
    CHECK_EQ(g.cstat.timeouts, 0);
}

TEST(mode_one_without_the_os_hooks_or_a_clock_keeps_the_stall_loop) {
    setup();
    g.compl_mode = 1;                /* the fake has no wake_wait */
    CHECK_EQ(agx_gpu_wait(&g, 3, NULL, NULL, NULL, NULL, NULL), 3);
    CHECK_EQ(f.udelays, 3);
    CHECK_EQ(g.cstat.waits, 0);
}

TEST(event_wait_ends_at_once_on_a_latched_fault_or_a_fatal_sapt_fault) {
    setup_event();
    f.os.faulted = fault_now;
    CHECK_EQ(agx_gpu_wait(&g, 10, NULL, NULL, NULL, NULL, NULL), 0);
    CHECK_EQ(f.wake_waits, 0);
    f.os.faulted = NULL;
    g.dev.sapt_fatal = 1;
    CHECK_EQ(agx_gpu_wait(&g, 10, NULL, NULL, NULL, NULL, NULL), 0);
    CHECK_EQ(f.wake_waits, 0);
}
