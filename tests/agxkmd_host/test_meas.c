// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests 'measured 2026-11-12 a-pwr-1' (plan run 10, task A10-MEAS): the driver's decoders and preconditions fed with the words hardware run
 * a-pwr-1 read on the M5 Pro (meas_a_pwr_1.h). Each test pins the path the driver takes on these words today and where it refuses. No policy
 * and no refusal is changed here (that is unknowns round AU5's decision); a decoder that mis-read a measured word would be a plain bug.
 *
 * The fake is fake_os at the real GPU window base (0x2300000000), so every address equals the PA the run printed. Words the run did not print
 * are either left out (a test that reaches one says so) or are named placeholders labelled "not measured". */
#include <stdio.h>
#include <string.h>
#include "agx_test.h"
#include "fake_os.h"
#include "meas_a_pwr_1.h"
#include "agx_asc_mbox.h"
#include "agx_bringup.h"
#include "agx_fwinit.h"
#include "agx_power.h"
#include "agx_probe.h"
#include "agx_regs.h"
#include "agx_rtkit.h"
#include "agx_uat.h"

#define GFX AGX_GFX_WIN_BASE
#define ASC (GFX + AGX_OFF_ASC_GFX)

/* FENDER_DYN_GATE (0xd06030) was not read by a-pwr-1: this placeholder only lets agx_power_on run to its end; no test asserts its value */
#define NOT_MEASURED_DYN_GATE 0x6u

static fake_os f;
static agx_dev dev;
static unsigned nreads, gpx_writes;
static struct { int written; uint64_t t_us; } ps_w[2]; /* 0 = AFR, 1 = GFX */

/* the 22 GPU-window rows as the run read them (ps_gfx = its 'after' word, GFX on) */
static void load_rows(void)
{
    for (unsigned i = 0; i < MEAS_NROWS; i++) {
        if (meas_rows[i].width == 64)
            fake_os_set64(&f, GFX + meas_rows[i].gpu_off, meas_rows[i].value);
        else
            fake_os_set32(&f, GFX + meas_rows[i].gpu_off, (uint32_t)meas_rows[i].value);
    }
}

/* the power words as iBoot left them (the run's 'before' words): GFX and AFR off, GPX on, CS as read */
static void load_before(void)
{
    fake_os_set32(&f, MEAS_PA_PS_GFX, MEAS_BEFORE_PS_GFX);
    fake_os_set32(&f, MEAS_PA_PS_GPX, MEAS_BEFORE_PS_GPX);
    fake_os_set32(&f, MEAS_PA_PS_AFR, MEAS_BEFORE_PS_AFR);
    fake_os_set32(&f, MEAS_PA_PS_CS, MEAS_BEFORE_PS_CS);
}

/* The replay of the two measured PS writes: a written AFR or GFX word reads the written word (bits 7:4 not 0xf, the poll right after the
 * write missed) until MEAS_ON_AFTER_US of udelay have passed since the write, then the measured on word. GPX is never expected to be written. */
static void replay_on_write(fake_os *fo, uint64_t a)
{
    if (a == MEAS_PA_PS_AFR || a == MEAS_PA_PS_GFX) {
        ps_w[a == MEAS_PA_PS_GFX].written = 1;
        ps_w[a == MEAS_PA_PS_GFX].t_us = fo->udelay_us;
    }
    if (a == MEAS_PA_PS_GPX)
        gpx_writes++;
}

static void replay_on_read(fake_os *fo, uint64_t a)
{
    nreads++;
    for (int i = 0; i < 2; i++) {
        uint64_t pa = i ? MEAS_PA_PS_GFX : MEAS_PA_PS_AFR;

        if (a == pa && ps_w[i].written && fo->udelay_us - ps_w[i].t_us >= MEAS_ON_AFTER_US)
            fake_os_set32(fo, pa, i ? MEAS_ON_GFX : MEAS_ON_AFR);
    }
}

static void setup(void)
{
    fake_os_init(&f);
    dev = (agx_dev){.os = &f.os, .gfx_base = GFX, .gfx_len = AGX_GFX_WIN_LEN, .asc_base = ASC};
    nreads = gpx_writes = 0;
    memset(ps_w, 0, sizeof ps_w);
    f.on_read = replay_on_read;
    f.on_write = replay_on_write;
}

/* ---- the chip gate ------------------------------------------------------------------------------------------------- */

/* HWQ-A1: CHIP_INFO_0 0x0b031100 decodes to G17S (chip 0x18) B1 (sub-variant 4), a pair agx_fwinit_select_row has a row for (g17s, a010) */
TEST(meas_chip_info_0_decodes_to_g17s_b1_and_selects_the_g17s_row) {
    uint32_t chip = 0, sub = 0;
    const agx_fw_row *row = NULL;

    CHECK_EQ(agx_chip_decode(MEAS_CHIP_INFO_0, &chip, &sub), AGX_OK);
    CHECK_EQ(chip, AGX_FW_CHIP_G17S);
    CHECK_EQ(sub, AGX_FW_SUB_B1);
    CHECK_EQ(agx_fwinit_select_row(chip, sub, &row), AGX_OK);
    CHECK(row != NULL);
    if (row) {
        CHECK_STR(row->name, "g17s");
        CHECK_STR(row->image_tag, "a010");
        CHECK_EQ(row->chip_id, AGX_FW_CHIP_G17S);
        CHECK_EQ(row->subvariant, AGX_FW_SUB_B1);
    }
}

/* ---- the step-1 probe (agx_probe_reads[], the gfx_on gate) ---------------------------------------------------------- */

/* with GFX as iBoot left it (0x0f040300, bits 7:4 = 0) the probe reads the PS word only, writes nothing and logs "gfx off" */
TEST(meas_probe_with_gfx_as_iboot_left_it_reads_one_word) {
    struct agx_probe_result r;

    setup();
    load_rows();
    load_before(); /* overrides row 0 with the 'before' word */
    CHECK_EQ(agx_probe_run(&dev, &r), AGX_OK);
    CHECK_EQ(nreads, 1);
    CHECK_EQ(f.nwrites, 0);
    CHECK(!r.gfx_on);
    CHECK_EQ(r.value[0], MEAS_BEFORE_PS_GFX);
    CHECK_EQ(r.skipped, ((1u << AGX_PROBE_NREADS) - 1u) & ~1u);
    agx_probe_log(&dev, &r);
    CHECK_STR(f.last_log, "agx: probe done armed=0 ps=0xf040300 gfx off, GPU window reads skipped\n");
}

/* with GFX on (the run's state after the power step) the probe reads the 18 rows, gets the measured words and logs them */
TEST(meas_probe_after_the_power_step_reads_the_measured_rows) {
    struct agx_probe_result r;

    setup();
    load_rows();
    CHECK_EQ(agx_probe_run(&dev, &r), AGX_OK);
    CHECK_EQ(f.nwrites, 0);
    CHECK(r.gfx_on);
    CHECK_EQ(r.skipped, 0);
    CHECK_EQ(nreads, AGX_PROBE_NREADS);
    for (unsigned i = 0; i < AGX_PROBE_NREADS; i++) {
        CHECK_STR(agx_probe_reads[i].name, meas_rows[i].name);
        CHECK_EQ(agx_probe_reads[i].gpu_off, meas_rows[i].gpu_off);
        CHECK_EQ(agx_probe_reads[i].width, meas_rows[i].width);
        CHECK_EQ(r.value[i], meas_rows[i].value);
    }
    agx_probe_log(&dev, &r);
    CHECK_STR(f.last_log, "agx: probe done armed=0 ps=0xf0403ff chip=0xb031100 uat=0x1/0x3ff asc=0x0/0x6a rvbar=0x10001028001\n");
}

/* ---- the PMGR power-up of AU2-4 (agx_power_domains_on, agx_power_on) ---------------------------------------------- */

/* AFR, GPX, GFX against the replay: AFR and GFX are written once each with the measured word (0x0f040300 -> 0x0f04000f) in that order, each read
 * on at its second poll (one 10 us delay); GPX (0x1f0003ff: target and actual 0xf, busy clear, bit 28 set) is already on and not written */
TEST(meas_power_domains_on_replays_the_measured_writes_and_leaves_gpx) {
    size_t n;
    const struct fake_os_write *w;

    setup();
    load_before();
    CHECK_EQ(agx_power_domains_on(&dev), AGX_OK);
    w = fake_os_writes(&f, &n);
    CHECK_EQ(n, 2);
    if (n == 2) {
        CHECK_EQ(w[0].addr, MEAS_PA_PS_AFR);
        CHECK_EQ(w[0].value, MEAS_WRITE_AFR);
        CHECK_EQ(w[0].width, 32);
        CHECK_EQ(w[1].addr, MEAS_PA_PS_GFX);
        CHECK_EQ(w[1].value, MEAS_WRITE_GFX);
        CHECK_EQ(w[1].width, 32);
    }
    CHECK_EQ(gpx_writes, 0);
    CHECK_EQ(f.udelays, 2);
    CHECK_EQ(f.udelay_us, 2 * MEAS_ON_AFTER_US);
    /* the words the run read after the step */
    CHECK_EQ(fake_os_get32(&f, MEAS_PA_PS_AFR), MEAS_AFTER_PS_AFR);
    CHECK_EQ(fake_os_get32(&f, MEAS_PA_PS_GPX), MEAS_AFTER_PS_GPX);
    CHECK_EQ(fake_os_get32(&f, MEAS_PA_PS_GFX), MEAS_AFTER_PS_GFX);
    CHECK_EQ(fake_os_get32(&f, MEAS_PA_PS_CS), MEAS_AFTER_PS_CS);
    CHECK(agx_power_gfx_is_on(&dev));
}

/* the whole power-on: the same two PS writes, the sgx step finds GFX on (no write, one 10 us delay), then the one write a-pwr-1 did not
 * measure: the FENDER_DYN_GATE read-modify-write at 0xd06030 (its value here is a placeholder, NOT_MEASURED_DYN_GATE) */
TEST(meas_power_on_adds_only_the_dyn_gate_write_whose_word_was_not_measured) {
    size_t n;
    const struct fake_os_write *w;

    setup();
    load_before();
    fake_os_set32(&f, GFX + AGX_GFX_FENDER_DYN_GATE, NOT_MEASURED_DYN_GATE);
    CHECK_EQ(agx_power_on(&dev), AGX_OK);
    w = fake_os_writes(&f, &n);
    CHECK_EQ(n, 3);
    if (n == 3) {
        CHECK_EQ(w[0].addr, MEAS_PA_PS_AFR);
        CHECK_EQ(w[1].addr, MEAS_PA_PS_GFX);
        CHECK_EQ(w[2].addr, GFX + AGX_GFX_FENDER_DYN_GATE);
    }
    CHECK_EQ(gpx_writes, 0);
    CHECK_EQ(f.udelays, 3);
    CHECK_EQ(f.udelay_us, 3 * 10u);
}

/* ---- the 'iBoot owns the MMU' check (agx_uat_program -> agx_uat_attach) -------------------------------------------- */

static struct agx_uat uat;
/* iBoot's GPTBAT page as map_phys hands it out. Its contents were NOT measured (a-pwr-1 read no DRAM): the tests try both cases the
 * driver distinguishes, a zero ctx-0 record and a nonzero one. */
static uint64_t gptbat_page[AGX_UAT_PAGE / 8] __attribute__((aligned(0x4000)));
static uint64_t mapped_pa;
static unsigned maps, unmaps;
static void *meas_map_phys(agx_os *os, uint64_t pa, size_t bytes)
{
    maps++;
    mapped_pa = pa;
    return pa == MEAS_ADT_GPU_REGION_BASE && bytes == AGX_UAT_PAGE ? gptbat_page : NULL;
}
static void meas_unmap_phys(agx_os *os, void *va, size_t bytes) { unmaps++; }

static void setup_uat(void)
{
    setup();
    load_rows();
    memset(&uat, 0, sizeof uat);
    CHECK_EQ(agx_uat_init(&uat, &f.os), AGX_OK);
    uat.map_phys = meas_map_phys;
    uat.unmap_phys = meas_unmap_phys;
    dev.uat = &uat;
    memset(gptbat_page, 0, sizeof gptbat_page);
    mapped_pa = 0;
    maps = unmaps = 0;
}

/* uat_enable 1: the driver takes the iBoot-owned path. It writes no config word and not 0xd0802c, maps the page at
 * (0x042fffea & 0x0fffffff) << 14 = 0x10bfffa8000, which is the ADT's gpu-region-base (and 0x042fffea is the ADT's ttbat-phys-addr-base),
 * and with a zero ctx-0 record installs ctx 0 there and writes 0xd08030 = 0 (its only register write) */
TEST(meas_uat_program_takes_the_iboot_owned_path_at_the_adt_gpu_region) {
    size_t n;
    const struct fake_os_write *w;

    setup_uat();
    CHECK_EQ(agx_uat_program(&dev), AGX_OK);
    CHECK_EQ(maps, 1);
    CHECK_EQ(unmaps, 1);
    CHECK_EQ(mapped_pa, MEAS_ADT_GPU_REGION_BASE);
    CHECK_EQ(gptbat_page[0], agx_uat_ttb(&uat, AGX_UAT_CTX_FW));
    CHECK_EQ(gptbat_page[1], agx_uat_ttb1(&uat, AGX_UAT_CTX_FW));
    w = fake_os_writes(&f, &n);
    CHECK_EQ(n, 1);
    if (n == 1) {
        CHECK_EQ(w[0].addr, GFX + AGX_MMU_UAT_TLB_INVAL);
        CHECK_EQ(w[0].value, 0);
    }
    CHECK_EQ(fake_os_get32(&f, GFX + AGX_MMU_UAT_TTBA_ROOT), MEAS_UAT_TTBA);
    CHECK_EQ(fake_os_get32(&f, GFX + AGX_MMU_UAT_CFG_A), MEAS_UAT_CFG_A);
    CHECK_EQ(fake_os_get32(&f, GFX + AGX_MMU_UAT_CFG_B), MEAS_UAT_CFG_B);
    CHECK_EQ(fake_os_get32(&f, GFX + AGX_MMU_UAT_MMU_ENABLE), MEAS_UAT_ENABLE);
}

/* the same path refuses (AGX_EUNRESOLVED, nothing written, page released) if iBoot's page already holds a ctx-0 record: which of the two
 * holds on the M5 is UNRESOLVED (the page was never read) */
TEST(meas_uat_attach_refuses_a_nonzero_ctx0_record_in_the_unmeasured_page) {
    setup_uat();
    gptbat_page[1] = 1;
    CHECK_EQ(agx_uat_program(&dev), AGX_EUNRESOLVED);
    CHECK_EQ(f.nwrites, 0);
    CHECK_EQ(maps, 1);
    CHECK_EQ(unmaps, 1);
    CHECK_EQ(gptbat_page[0], 0);
    CHECK_EQ(gptbat_page[1], 1);
}

/* the reset-value assumptions of agx_regs.h against the measured words: iBoot's 0x3680d8 in both bank-config words (not the kext's 0x80d8),
 * 0xd08004 = 0x3ff and 0xd08008 = 1 as the kext writes them, the table base inside its 28-bit field, and the page it names below the UAT's
 * 42-bit PA field */
TEST(meas_uat_words_match_the_reset_values_the_driver_names) {
    CHECK_EQ(MEAS_UAT_CFG_A, AGX_MMU_UAT_CFG_AB_VALUE_IBOOT);
    CHECK_EQ(MEAS_UAT_CFG_B, AGX_MMU_UAT_CFG_AB_VALUE_IBOOT);
    CHECK(MEAS_UAT_CFG_A != AGX_MMU_UAT_CFG_AB_VALUE);
    CHECK_EQ(MEAS_UAT_CFG_J, AGX_MMU_UAT_CFG_J_VALUE);
    CHECK_EQ(MEAS_UAT_CFG_I, AGX_MMU_UAT_CFG_I_VALUE);
    CHECK_EQ(MEAS_UAT_ENABLE & AGX_MMU_UAT_MMU_ENABLE_VALUE, 1);
    CHECK_EQ(MEAS_UAT_TTBA & ~AGX_MMU_UAT_TTBA_ROOT_MASK, 0);
    CHECK_EQ(MEAS_UAT_TTBA, MEAS_ADT_TTBAT_PHYS_ADDR_BASE);
    CHECK_EQ((uint64_t)(MEAS_UAT_TTBA & AGX_MMU_UAT_TTBA_ROOT_MASK) << AGX_MMU_UAT_TTBA_ROOT_SHIFT, MEAS_ADT_GPU_REGION_BASE);
    CHECK_EQ(MEAS_ADT_GPU_REGION_BASE & ~AGX_UAT_PA_MASK, 0);
    CHECK_EQ(MEAS_ADT_GPU_REGION_SIZE, AGX_UAT_PAGE);
}

/* ---- the ASC words and agx_asc_start's precondition ---------------------------------------------------------------- */

/* agx_asc_state_read returns the measured words; no message is pending (OUTBOX0_CTRL bits 23:20 zero, bit 17 EMPTY set); IDLE_STATUS
 * bits 1:0 = 2, which the driver's mask calls idle (meaning INFERRED); CPU_CONTROL RUN (bit 4) is clear */
TEST(meas_asc_state_read_and_the_mailbox_status_decoders) {
    struct agx_asc_state s;

    setup();
    load_rows();
    CHECK_EQ(agx_asc_state_read(&dev, &s), AGX_OK);
    CHECK_EQ(f.nwrites, 0);
    CHECK_EQ(s.cpu_control, MEAS_ASC_CPU_CONTROL);
    CHECK_EQ(s.idle_status, MEAS_ASC_IDLE);
    CHECK_EQ(s.outbox_ctrl, MEAS_ASC_OUTBOX_CTRL);
    CHECK_EQ(s.rvbar, MEAS_RVBAR);
    CHECK(!agx_mbox_rx_ready(&dev));
    CHECK_EQ(s.outbox_ctrl & AGX_ASC_OUTBOX0_CTRL_PENDING, 0);
    CHECK(s.outbox_ctrl & AGX_ASC_OUTBOX0_CTRL_EMPTY);
    CHECK(s.outbox_ctrl & AGX_ASC_OUTBOX0_CTRL_ENABLE); /* iBoot left the outbox line enabled */
    CHECK_EQ(s.idle_status & AGX_ASC_IDLE_STATUS_IDLE_MASK, 2);
    CHECK_EQ(s.cpu_control & AGX_ASC_CPU_CONTROL_RUN, 0);
    CHECK_EQ(s.rvbar & AGX_ASC_RVBAR_LOADED, 1);
}

/* agx_asc_start's precondition (RVBAR bit 0, design 8.6) does NOT refuse on the measured RVBAR 0x0000010001028001: the start runs and writes
 * OUTBOX0_CTRL (bit 0 put back as read: 0x00020001, macOS order) and then CPU_CONTROL = RUN (0x10), since RUN reads clear. In the ladder this
 * call is not reached today (see the ladder tests below). */
TEST(meas_asc_start_precondition_passes_on_the_measured_rvbar) {
    size_t n;
    const struct fake_os_write *w;

    setup();
    load_rows();
    CHECK_EQ(agx_asc_start(&dev), AGX_OK);
    CHECK(dev.asc_started);
    w = fake_os_writes(&f, &n);
    CHECK_EQ(n, 2);
    if (n == 2) {
        CHECK_EQ(w[0].addr, ASC + AGX_ASC_OUTBOX0_CTRL);
        CHECK_EQ(w[0].value, MEAS_ASC_OUTBOX_CTRL);
        CHECK_EQ(w[1].addr, ASC + AGX_ASC_CPU_CONTROL);
        CHECK_EQ(w[1].value, AGX_ASC_CPU_CONTROL_RUN);
    }
}

/* the same with asc_outbox_late: bit 0 of the measured 0x00020001 is cleared (0x00020000) and RUN is set */
TEST(meas_asc_start_with_the_late_outbox_clears_the_enable_bit_iboot_left_set) {
    size_t n;
    const struct fake_os_write *w;

    setup();
    load_rows();
    dev.asc_outbox_late = 1;
    CHECK_EQ(agx_asc_start(&dev), AGX_OK);
    w = fake_os_writes(&f, &n);
    CHECK_EQ(n, 2);
    if (n == 2) {
        CHECK_EQ(w[0].value, MEAS_ASC_OUTBOX_CTRL & ~AGX_ASC_OUTBOX0_CTRL_ENABLE);
        CHECK_EQ(w[1].value, AGX_ASC_CPU_CONTROL_RUN);
    }
}

/* ---- the ladder as the glue runs it today (agx_bringup_run) -------------------------------------------------------- */

static struct agx_fwinit fw;
static struct agx_rtkit rtkit;
static struct agx_chans chans;
static struct agx_handoff handoff;
static struct agx_bringup b;
static uint64_t shl2_page[AGX_UAT_SHL2_ENTRIES] __attribute__((aligned(0x4000)));

#define MEAS_ADT_HANDOFF_BASE 0x10bff20000ULL /* "gfx-handoff-base", the H1B-MEM2 probe-1.txt label [PROVEN capture] */
static uint64_t handoff_page[AGX_HANDOFF_PAGE / 8] __attribute__((aligned(0x4000)));

static void *ladder_map_phys(agx_os *os, uint64_t pa, size_t bytes)
{
    maps++;
    if (pa - MEAS_ADT_HANDOFF_BASE < AGX_HANDOFF_PAGE && bytes <= AGX_HANDOFF_PAGE - (pa - MEAS_ADT_HANDOFF_BASE)) /* S1-B2 */
        return (char *)handoff_page + (pa - MEAS_ADT_HANDOFF_BASE);
    if (bytes != AGX_UAT_PAGE)
        return NULL;
    return pa == MEAS_ADT_SHARED_L2_BASE ? (void *)shl2_page : pa == MEAS_ADT_GPU_REGION_BASE ? (void *)gptbat_page : NULL;
}

/* the M5 as a-pwr-1 found it before the step: the power words as iBoot left them (GFX off), the GPU-window words as the run read them once GFX
 * was on (they sit behind the gate either way), and what the glue supplies today: no region 17, no shared-L2 row, no maintainer switch */
static void setup_ladder(int armed)
{
    setup();
    f.low_pa = 2; /* coherent blocks get PAs the UAT and the shared L2 accept (as in test_bringup.c) */
    load_rows();
    load_before();
    fake_os_set32(&f, GFX + AGX_GFX_FENDER_DYN_GATE, NOT_MEASURED_DYN_GATE);
    memset(&uat, 0, sizeof uat);
    memset(&fw, 0, sizeof fw);
    memset(&rtkit, 0, sizeof rtkit);
    memset(&chans, 0, sizeof chans);
    memset(gptbat_page, 0, sizeof gptbat_page);
    memset(shl2_page, 0, sizeof shl2_page);
    memset(handoff_page, 0, sizeof handoff_page);
    handoff = (struct agx_handoff){.pa = MEAS_ADT_HANDOFF_BASE, .size = AGX_HANDOFF_PAGE}; /* S1-B2: the platform describes the region */
    maps = unmaps = 0;
    b = (struct agx_bringup){.dev = &dev, .uat = &uat, .rtkit = &rtkit, .fw = &fw, .chans = &chans, .handoff = &handoff, .armed = armed,
                             .map_phys = ladder_map_phys, .unmap_phys = meas_unmap_phys};
}

/* one of the first 64 log messages contains s */
static int logged(const char *s)
{
    for (unsigned i = 0; i < f.nlog && i < 64; i++)
        if (strstr(f.log_hist[i], s))
            return 1;
    return 0;
}

/* AgxArmed 0 (the default): the probe reads ps_gfx 0x0f040300 (GFX off after iBoot), skips the window and the ladder stops at armed=0;
 * nothing written, nothing delayed */
TEST(meas_ladder_unarmed_today_reads_ps_gfx_only_and_stops_at_armed_0) {
    setup_ladder(0);
    CHECK_EQ(agx_bringup_run(&b), AGX_EPOLICY);
    CHECK(b.stop != NULL);
    if (b.stop)
        CHECK_STR(b.stop, "armed=0");
    CHECK_EQ(b.reached, AGX_BS_PROBE);
    CHECK(!b.probe.gfx_on);
    CHECK_EQ(b.probe.value[0], MEAS_BEFORE_PS_GFX);
    CHECK_EQ(nreads, 1);
    CHECK_EQ(f.nwrites, 0);
    CHECK_EQ(f.udelays, 0);
    CHECK_EQ(maps, 0);
}

/* AgxArmed 1 with what the glue supplies today: the same one read, then the fw-regwin pre-check refuses (no region 17, U-13) before any write:
 * no PMGR write, no UAT access, no delay, no allocation. The measured words are not what stops it. */
TEST(meas_ladder_armed_today_stops_at_the_fw_regwin_precheck_and_writes_nothing) {
    setup_ladder(1);
    CHECK_EQ(agx_bringup_run(&b), AGX_EUNRESOLVED);
    CHECK(b.stop != NULL);
    if (b.stop)
        CHECK_STR(b.stop, "fw-regwin");
    CHECK_EQ(b.stop_st, AGX_EUNRESOLVED);
    CHECK_EQ(b.reached, AGX_BS_PROBE);
    CHECK_EQ(nreads, 1);
    CHECK_EQ(f.nwrites, 0);
    CHECK_EQ(f.udelays, 0);
    CHECK_EQ(f.live_allocs, 0);
    CHECK_EQ(maps, 0);
    CHECK(logged(AGX_FWINIT_REGWIN_UNRESOLVED_LOG));
    CHECK(logged("bring-up stopped at fw-regwin"));
}

/* With region 17 supplied but no shared-L2 row (today's glue never fills region 17): the shared-l2 pre-check is the next refusal, again
 * before any write */
TEST(meas_ladder_armed_with_only_region_17_stops_at_the_shared_l2_precheck) {
    setup_ladder(1);
    fw.params.regions[AGX_FWINIT_BLK0_REGWIN] = (agx_fwinit_region){
        .present = 1, .flags = 2, .count = 1, .length = 0x21500, .base = 0x2300000000ULL, .fwva = 0xf80000000ULL, .aux = 0,
    };
    CHECK_EQ(agx_bringup_run(&b), AGX_EUNRESOLVED);
    CHECK(b.stop != NULL);
    if (b.stop)
        CHECK_STR(b.stop, "shared-l2");
    CHECK_EQ(b.reached, AGX_BS_PROBE);
    CHECK_EQ(f.nwrites, 0);
    CHECK_EQ(f.udelays, 0);
}

/* Not today's path: both pre-checks lifted by test fixtures (region 17 as in test_bringup.c; the shared L2 at the ADT's gfx-shared-l2-region-base
 * with shl2_write_ok, which stands for the maintainer's switch AgxHwqA25Shl2Write, absent by default) and iBoot's GPTBAT page zero (UNRESOLVED on the
 * M5). On the measured words the ladder then passes every precondition that reads one of them: power-on writes AFR and GFX as measured (GPX
 * not), CHIP_INFO_0 is read after power-on (the probe saw GFX off) and decodes to G17S B1 with the g17s row, the MMU is iBoot's (ctx 0 goes into
 * the gpu-region page), and agx_asc_start's RVBAR precondition passes, so CPU_CONTROL gets RUN. The first stop is agx_rtkit_boot, because no
 * firmware answers in the host (no fake_fw here). This pins that no measured word makes the driver refuse; whether the ASC may be started on
 * this RVBAR reading is AU5's decision, not this test's. */
TEST(meas_ladder_with_both_prechecks_lifted_passes_every_measured_precondition) {
    size_t n;
    const struct fake_os_write *w;
    int afr = 0, gfx = 0, run = 0;

    setup_ladder(1);
    fw.params.regions[AGX_FWINIT_BLK0_REGWIN] = (agx_fwinit_region){
        .present = 1, .flags = 2, .count = 1, .length = 0x21500, .base = 0x2300000000ULL, .fwva = 0xf80000000ULL, .aux = 0,
    };
    fw.params.shl2_pa = MEAS_ADT_SHARED_L2_BASE;
    fw.params.shl2_size = AGX_UAT_PAGE;
    fw.params.shl2_write_ok = 1;
    agx_bringup_run(&b);
    CHECK(b.stop != NULL);
    if (b.stop)
        CHECK_STR(b.stop, "agx_rtkit_boot");
    CHECK_EQ(b.stop_st, AGX_ETIMEDOUT);
    CHECK_EQ(b.reached, AGX_BS_LIVE);
    CHECK(!b.probe.gfx_on);
    CHECK_EQ(dev.chip_id, AGX_FW_CHIP_G17S);
    CHECK_EQ(dev.chip_subvariant, AGX_FW_SUB_B1);
    CHECK(b.row != NULL);
    if (b.row)
        CHECK_STR(b.row->name, "g17s");
    CHECK_EQ(gptbat_page[0], agx_uat_ttb(&uat, AGX_UAT_CTX_FW));
    CHECK(dev.asc_started);
    CHECK_EQ(gpx_writes, 0);
    w = fake_os_writes(&f, &n);
    for (size_t i = 0; i < n; i++) {
        if (w[i].addr == MEAS_PA_PS_AFR) {
            afr++;
            CHECK_EQ(w[i].value, MEAS_WRITE_AFR);
        }
        if (w[i].addr == MEAS_PA_PS_GFX) {
            gfx++;
            CHECK_EQ(w[i].value, MEAS_WRITE_GFX);
        }
        if (w[i].addr == ASC + AGX_ASC_CPU_CONTROL) {
            run++;
            CHECK_EQ(w[i].value, AGX_ASC_CPU_CONTROL_RUN);
        }
        CHECK(w[i].addr != GFX + AGX_MMU_UAT_MMU_ENABLE && w[i].addr != GFX + AGX_MMU_UAT_TTBA_ROOT);
        CHECK(w[i].addr != GFX + AGX_MMU_UAT_CFG_A && w[i].addr != GFX + AGX_MMU_UAT_CFG_B);
    }
    CHECK_EQ(afr, 1);
    CHECK_EQ(gfx, 1);
    CHECK_EQ(run, 1);
    uat.fw_live = 0; /* a host run: nothing is really live, so teardown may free what the ladder allocated */
    agx_bringup_teardown(&b);
}
