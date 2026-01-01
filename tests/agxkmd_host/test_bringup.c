// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The host bring-up path end to end, against the fake: agx_bringup_run (core/agx_bringup.c), the ladder the glue calls, up to the point where
 * the core has no peer left to answer, or, with fake_fw attached and RVBAR bit 0 set, up to READY and the devctl round trip. Without a
 * scripted firmware a run stops where its test says (for example agx_asc_start when RVBAR bit 0 is clear). The chip comes from the
 * CHIP_INFO_0 register the fixture sets. Each test pins the step bring-up stops at today and why; a stop that closes is meant to turn its
 * test red. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "agx_test.h"
#include "fake_fw.h"
#include "fake_os.h"
#include "fake_uat_walk.h"
#include "agx_bringup.h"
#include "agx_chan.h"
#include "agx_fwinit.h"
#include "agx_fwring.h"
#include "agx_handoff.h"
#include "agx_logbuf.h"
#include "agx_mm.h"
#include "agx_power.h"
#include "agx_regs.h"
#include "agx_rtkit.h"
#include "agx_submit.h"
#include "agx_uat.h"

#define GFX 0x100000000ULL
#define ASC (GFX + AGX_OFF_ASC_GFX)

/* CHIP_INFO_0 fixtures, decoded by agx_chip_decode (family byte 0x0b, variant byte, revision nibbles, D:581-586 [PROVEN]). They are test
 * inputs, not M5 facts: the M5 Pro's CHIP_INFO_0 is in no observation line (HWQ-A1/A2). G17S A0 (chip 0x18, sub-variant 1) is a pair
 * agx_fwinit_select_row accepts; G17G A0 (chip 0x17) is one it has no row for. */
#define CHIP_INFO_G17S_A0 0x0b030000u
#define CHIP_INFO_G17G_A0 0x0b020000u

static fake_os f;
static agx_dev dev;
static struct agx_uat uat;
static struct agx_fwinit fw;
static struct agx_rtkit rtkit;
static struct agx_chans chans;
static struct agx_handoff handoff;
static struct agx_bringup b;

static void supply_handoff(void); /* the fixture line below, next to supply_shl2 */

/* every log message since the last log_clear (the fake keeps only the newest), and the newest in f.last_log as the fake does */
static char logbuf[16384];
static size_t loglen;
static void log_clear(void) { loglen = 0; logbuf[0] = 0; }
static void log_capture(agx_os *os, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    vsnprintf(((fake_os *)os)->last_log, sizeof ((fake_os *)os)->last_log, fmt, ap);
    va_end(ap);
    n = snprintf(logbuf + loglen, sizeof logbuf - loglen, "%s", ((fake_os *)os)->last_log);
    if (n > 0)
        loglen += (size_t)n < sizeof logbuf - loglen ? (size_t)n : sizeof logbuf - loglen - 1;
}

/* iBoot's handoff as the kext expects it (0x4000f written): GPX, AFR and GFX read on */
static void iboot_left_domains_on(void)
{
    fake_os_set32(&f, GFX + AGX_PMGR_PS_OFF_GPX, 0xff);
    fake_os_set32(&f, GFX + AGX_PMGR_PS_OFF_AFR, 0x000400ff);
    fake_os_set32(&f, GFX + AGX_PMGR_PS_OFF_GFX, 0x000400ff);
}

static void setup_chip(uint32_t chip_info_0)
{
    fake_os_init(&f);
    f.os.log = log_capture;
    log_clear();
    f.low_pa = 2; /* coherent blocks get a PA the UAT accepts, and L3 pages one the shared L2 accepts (below 2^41, AU4-4) */
    dev = (agx_dev){.os = &f.os, .gfx_base = GFX, .gfx_len = AGX_GFX_WIN_LEN, .asc_base = ASC};
    memset(&uat, 0, sizeof uat);
    memset(&fw, 0, sizeof fw);
    memset(&rtkit, 0, sizeof rtkit);
    memset(&chans, 0, sizeof chans);
    handoff = (struct agx_handoff){0};
    b = (struct agx_bringup){.dev = &dev, .uat = &uat, .rtkit = &rtkit, .fw = &fw, .chans = &chans, .handoff = &handoff, .armed = 1};
    iboot_left_domains_on();
    fake_os_set32(&f, GFX + AGX_GFX_FENDER_DYN_GATE, 0x6);
    fake_os_set32(&f, GFX + AGX_GFX_CHIP_INFO_0, chip_info_0);
    supply_handoff(); /* S1-B2: the platform describes the region (RTB-FW:811) and it starts all zero (H1B-MEM2) */
}

static void setup(void) { setup_chip(CHIP_INFO_G17S_A0); }

/* free what a run left, live or not (a host test only: the firmware is not really running) */
static void tear_down(void)
{
    uat.fw_live = 0;
    agx_bringup_teardown(&b);
}

static bool wrote_to(uint64_t addr)
{
    size_t n;
    const struct fake_os_write *w = fake_os_writes(&f, &n);

    for (size_t i = 0; i < n; i++)
        if (w[i].addr == addr)
            return true;
    return false;
}

static uint64_t qw(const uint8_t *p, size_t off)
{
    uint64_t v;

    memcpy(&v, p + off, 8);
    return v;
}

static const uint8_t *state_block(void)
{
    return (const uint8_t *)fw.res[AGX_FWRES_T1].va + fw.t1_off[AGX_FWINIT_T1_STATE_ROLE0];
}

/* Plan AU1-3 fixture line: a test that has to get past the fw-regwin gate supplies region 17 of the 0x2850 block (the firmware register
 * window, U-13). The descriptor is the M5 one (design round 2 A.1 [PROVEN]: flags 2, count 1, length 0x21500, base = the GPU window,
 * aux 0); the fwva is a test VA, nothing maps it (the glue supplies no region yet, so on hardware the ladder stops at fw-regwin). */
static void supply_region17(void)
{
    fw.params.regions[AGX_FWINIT_BLK0_REGWIN] = (agx_fwinit_region){
        .present = 1, .flags = 2, .count = 1, .length = 0x21500, .base = 0x2300000000ULL, .fwva = 0xf80000000ULL, .aux = 0,
    };
}

/* Plan AU4-4 fixture line: a test that has to get past the "shared-l2" pre-check supplies the shared L2 (gfx-shared-l2-region-base, the M5
 * ADT value 0x10bfff24000 [PROVEN ioreg 12271], a label for map_phys here) and sets shl2_write_ok, which stands for the maintainer's decision after
 * HWQ-A25 (2): the driver sets it only from the registry value AgxHwqA25Shl2Write (A8-SWITCH, absent by default). map_phys hands out a fake shared-L2 page for that PA only (unless a test installed its own hook). */
#define SHL2_PA 0x10bfff24000ULL
static uint64_t shl2_page[AGX_UAT_SHL2_ENTRIES] __attribute__((aligned(0x4000)));
static unsigned shl2_maps, shl2_unmaps;
/* S1-B2 fixture line: the GFX handoff region (gfx-handoff-base, the M5 ADT value 0x10bfff20000, H1B-MEM2's gpu-s1-h1b-mem2/probe-1.txt
 * label): described by default — a non-Apple boot must describe it (RTB-FW:811) — and handed out by the same default map hook. */
#define HANDOFF_PA 0x10bff20000ULL
static uint64_t handoff_page[AGX_HANDOFF_PAGE / 8] __attribute__((aligned(0x4000)));
static unsigned handoff_maps, handoff_unmaps;

static void *default_map_phys(agx_os *os, uint64_t pa, size_t bytes)
{
    if (pa == SHL2_PA && bytes == AGX_UAT_PAGE) {
        shl2_maps++;
        return shl2_page;
    }
    if (pa - HANDOFF_PA < AGX_HANDOFF_PAGE && bytes <= AGX_HANDOFF_PAGE - (pa - HANDOFF_PA)) { /* the builders map the page or one qword at a time */
        handoff_maps++;
        return (char *)handoff_page + (pa - HANDOFF_PA);
    }
    return NULL;
}

static void default_unmap_phys(agx_os *os, void *va, size_t bytes)
{
    if (va == shl2_page)
        shl2_unmaps++;
    if (va == handoff_page)
        handoff_unmaps++;
}

static void *shl2_map_phys(agx_os *os, uint64_t pa, size_t bytes)
{
    shl2_maps++;
    return pa == SHL2_PA && bytes == AGX_UAT_PAGE ? shl2_page : NULL;
}
static void shl2_unmap_phys(agx_os *os, void *va, size_t bytes)
{
    if (va == shl2_page)
        shl2_unmaps++;
}

static void supply_shl2(void)
{
    memset(shl2_page, 0, sizeof shl2_page);
    shl2_maps = shl2_unmaps = 0;
    fw.params.shl2_pa = SHL2_PA;
    fw.params.shl2_size = AGX_UAT_PAGE; /* A8-SWITCH fixture line: the _DSM row size the pre-check now requires (0x4000) */
    fw.params.shl2_write_ok = 1;
    if (b.map_phys == NULL) {
        b.map_phys = default_map_phys;
        b.unmap_phys = default_unmap_phys;
    }
}

static void supply_handoff(void)
{
    memset(handoff_page, 0, sizeof handoff_page); /* the H1B-MEM2 zero fixture */
    handoff_maps = handoff_unmaps = 0;
    handoff.pa = HANDOFF_PA;
    handoff.size = AGX_HANDOFF_PAGE;
    if (b.map_phys == NULL) {
        b.map_phys = default_map_phys;
        b.unmap_phys = default_unmap_phys;
    }
}

static bool shl2_zero_except(unsigned a, unsigned c)
{
    for (unsigned i = 0; i < AGX_UAT_SHL2_ENTRIES; i++)
        if (i != a && i != c && shl2_page[i])
            return false;
    return true;
}

/* Stop 1 (K-14 / K-16): the power step is no longer a stop (K-24 closed); the first stop is the firmware row. G17G (variant
 * byte 2, decoded to 0x17) has no row. (An "unread" chip, AGX_FW_CHIP_UNKNOWN, cannot reach the row any more: the ladder always reads and
 * decodes CHIP_INFO_0, and an undecodable value stops at the decode, see the next test.) */
TEST(bring_up_stops_at_the_firmware_row_after_power_and_the_mmu) {
    agx_status st;

    setup_chip(CHIP_INFO_G17G_A0);
    supply_region17(); /* final-review-2 N-2 (a) fixture line: past the fw-regwin pre-check before agx_power_on */
    supply_shl2();     /* AU4-4 fixture line: past the shared-l2 pre-check */
    st = agx_bringup_run(&b);
    CHECK(b.stop != NULL);
    if (b.stop) {
        CHECK_STR(b.stop, "agx_fwinit_select_row");
        CHECK_EQ(b.stop_st, AGX_EUNRESOLVED);
    }
    CHECK_EQ(st, AGX_EUNRESOLVED);
    CHECK_EQ(b.reached, AGX_BS_UAT);
    CHECK_EQ(dev.chip_id, AGX_FW_CHIP_G17G);
    CHECK(b.row == NULL);
    CHECK_EQ(fw.res[AGX_FWRES_T1].pa, 0); /* nothing allocated past the stop */
    /* what ran before the stop: power-on left the domains alone (iBoot left them on) and delayed 10 us once; the only PMGR/GPU register write
     * of the power step is the dynamic-gating clear; the UAT was then programmed from scratch (0xd08000 read 0) */
    CHECK_EQ(f.udelays, 1);
    CHECK(!wrote_to(GFX + AGX_PMGR_PS_OFF_GPX) && !wrote_to(GFX + AGX_PMGR_PS_OFF_AFR) && !wrote_to(GFX + AGX_PMGR_PS_OFF_GFX));
    CHECK(!wrote_to(0x280600000ULL));
    CHECK_EQ(fake_os_get32(&f, GFX + AGX_GFX_FENDER_DYN_GATE), 0);
    CHECK_EQ(fake_os_get32(&f, GFX + 0xd08000), 1); /* MMU enabled by agx_uat_program */
    tear_down();
}

/* A CHIP_INFO_0 that is not a G17X chip (here 0: the register reads zero) stops at the decode with AGX_EIO, after power-on and before the
 * MMU: no UAT register is written and nothing is allocated. */
TEST(bring_up_stops_at_the_chip_decode_when_chip_info_0_is_not_g17x) {
    setup_chip(0);
    supply_region17(); /* final-review-2 N-2 (a) fixture line: past the fw-regwin pre-check before agx_power_on */
    supply_shl2();     /* AU4-4 fixture line: past the shared-l2 pre-check */
    CHECK_EQ(agx_bringup_run(&b), AGX_EIO);
    CHECK(b.stop != NULL);
    if (b.stop)
        CHECK_STR(b.stop, "agx_chip_decode");
    CHECK_EQ(b.reached, AGX_BS_POWER);
    CHECK(!wrote_to(GFX + 0xd08000));
    CHECK_EQ(f.live_allocs, 0);
    tear_down();
}

/* Stop 2: with a row (an accepted pair), every firmware step up to the first record runs and none of them writes a GPU register; the
 * handoff pair (S1-B2) writes exactly the two magic qwords into the described all-zero region and the verify passes; fw_live is set right
 * before agx_asc_start, which then refuses because the fixture's RVBAR bit 0 is clear (the firmware-not-loaded precondition, design 8.6):
 * no ASC register is written, CPU_CONTROL least of all. */
TEST(bring_up_with_a_row_writes_the_two_handoff_magics_and_stops_at_asc_start_without_rvbar) {
    size_t n;
    const struct fake_os_write *w;

    setup();
    supply_region17(); /* AU1-3 fixture line: past the fw-regwin gate */
    supply_shl2();     /* AU4-4 fixture line: past the shared-l2 pre-check */
    CHECK_EQ(agx_bringup_run(&b), AGX_EUNRESOLVED);
    CHECK(b.stop != NULL);
    if (b.stop) {
        CHECK_STR(b.stop, "agx_asc_start");
        CHECK_EQ(b.stop_st, AGX_EUNRESOLVED);
    }
    CHECK_EQ(b.reached, AGX_BS_LIVE);
    CHECK(b.row != NULL);
    CHECK_EQ(dev.chip_id, AGX_FW_CHIP_G17S);
    CHECK_EQ(dev.chip_subvariant, AGX_FW_SUB_A0);
    CHECK_EQ(uat.fw_live, 1);
    /* S1-B2: the KMD-owned handoff init wrote exactly the two proven magic qwords and nothing else in the page */
    CHECK_EQ(handoff_page[0], AGX_HANDOFF_MAGIC);
    CHECK_EQ(handoff_page[1], AGX_HANDOFF_MAGIC);
    for (unsigned i = 2; i < AGX_HANDOFF_PAGE / 8; i++)
        CHECK_EQ(handoff_page[i], 0);
    CHECK_EQ(b.fw_mapped, AGX_FWRES_COUNT);
    /* the firmware buffers all exist, are mapped and the init block and first record are built */
    for (int i = 0; i < AGX_FWRES_COUNT; i++) {
        uint64_t pa = 0;

        CHECK(fw.res[i].va != NULL);
        CHECK(fake_uat_walk(&uat, AGX_UAT_CTX_FW, fw.res[i].fwva, &pa, NULL));
        CHECK_EQ(pa, fw.res[i].pa);
    }
    /* AU4-4: every fw buffer sits in the firmware CPU's slot 2, in its kext gart range (was: fw.gpu_va_base == AGX_MM_FW_BASE, bank 0) */
    for (int i = 0; i < AGX_FWRES_COUNT; i++) {
        struct agx_fwres_kext k;

        CHECK(agx_fwcpu_va_ok(fw.res[i].fwva, fw.res[i].bytes));
        CHECK_EQ(agx_fwinit_res_kext((enum agx_fwinit_res)i, &k), AGX_OK);
        CHECK_EQ(fw.res[i].fwva >= AGX_MM_FW9_BASE, k.gart_range == 9);
    }
    CHECK_EQ(qw(fw.res[AGX_FWRES_RECORD].va, 0), 0); /* the first 0x18-byte record is zeroed */
    CHECK_EQ(fw.record_cursor, 0x18);
    CHECK(!wrote_to(ASC + AGX_ASC_CPU_CONTROL));
    CHECK(!chans.submission_enabled);
    CHECK(!rtkit.gfx_ready);
    /* the only register writes of the whole run are the power step's dynamic-gating clear and the UAT block's programming */
    w = fake_os_writes(&f, &n);
    CHECK(n > 1);
    for (size_t i = 0; i < n; i++)
        CHECK(w[i].addr == GFX + AGX_GFX_FENDER_DYN_GATE || (w[i].addr >= GFX + 0xd08000 && w[i].addr < GFX + 0xd08040));
    tear_down();
}

/* The firmware blocks it would boot with are incomplete: fields the observation names no source for stay zero (the UNRESOLVED list of
 * 2026-11-09-fold-bringup-stops.md): the 0x4c0 state block's accelerator-field inputs and the 0x1ca0 config block's inputs. (The ring
 * table at +0x1a0..+0x1c8 is no longer in this list: gap G-2 found its host writer, see armed_bring_up_writes_the_ring_table_...) */
TEST(the_firmware_blocks_reached_by_the_host_run_keep_their_unresolved_fields_zero) {
    const uint8_t *sb, *cfg;

    setup();
    supply_region17(); /* final-review-2 N-2 (a) fixture line: past the fw-regwin pre-check before agx_power_on */
    supply_shl2();     /* AU4-4 fixture line: past the shared-l2 pre-check */
    agx_bringup_run(&b);
    CHECK(fw.res[AGX_FWRES_T1].va != NULL);
    if (!fw.res[AGX_FWRES_T1].va)
        return;
    sb = state_block();
    cfg = fw.res[AGX_FWRES_CFG].va;
    CHECK(qw(sb, 0x200) != 0); /* the pointer fields that have values are there ... */
    CHECK(qw(sb, 0x000) != 0);
    CHECK_EQ(qw(sb, 0x2d0), 0); /* ... the accelerator-derived inputs are not */
    for (size_t o = 0x2d8; o <= 0x2f0; o += 8)
        CHECK_EQ(qw(sb, o), 0);
    CHECK_EQ(qw(cfg, 0x9a0), 0);
    CHECK_EQ(qw(cfg, 0x9a8), 0);
    CHECK_EQ(qw(cfg, 0x9b0), 0);
    tear_down();
}

/* Plan AU1-4 (bring_up_block0_constants_reach_the_state_pointer): the block state +0x000 points at (table 1 entry 0, the 0x2850 block)
 * carries the PROVEN constants after a full bring-up, not zeros (design round 1 A.4: +0x0000 = 0x6f00000000, VR S1 row 1.01). */
TEST(bring_up_block0_constants_reach_the_state_pointer) {
    const uint8_t *sb, *blk;

    setup();
    supply_region17(); /* final-review-2 N-2 (a) fixture line: past the fw-regwin pre-check before agx_power_on */
    supply_shl2();     /* AU4-4 fixture line: past the shared-l2 pre-check */
    agx_bringup_run(&b);
    CHECK(fw.res[AGX_FWRES_T1].va != NULL);
    if (!fw.res[AGX_FWRES_T1].va)
        return;
    sb = state_block();
    CHECK_EQ(qw(sb, 0x000), fw.res[AGX_FWRES_T1].fwva + fw.t1_off[0]); /* the pointer names table 1 entry 0 ... */
    blk = (const uint8_t *)fw.res[AGX_FWRES_T1].va + fw.t1_off[0];     /* ... whose host mapping is this one */
    CHECK_EQ(qw(blk, 0x0000), 0x6f00000000ULL);
    CHECK_EQ(qw(blk, 0x0008), 0xffc00000ULL);
    CHECK_EQ(qw(blk, 0x2818), 1);
    tear_down();
}

/* Step 1: AgxArmed 0 runs the read-only probe, logs it, and stops with AGX_EPOLICY: no register write, no allocation, no delay. */
TEST(unarmed_bring_up_runs_the_probe_only_and_writes_nothing) {
    setup();
    b.armed = 0;
    CHECK_EQ(agx_bringup_run(&b), AGX_EPOLICY);
    CHECK(b.stop != NULL);
    if (b.stop)
        CHECK_STR(b.stop, "armed=0");
    CHECK_EQ(b.stop_st, AGX_EPOLICY);
    CHECK_EQ(b.reached, AGX_BS_PROBE);
    CHECK_EQ(f.nwrites, 0);
    CHECK_EQ(f.live_allocs, 0);
    CHECK_EQ(f.udelays, 0);
    CHECK(b.probe.gfx_on);
    CHECK_EQ(b.probe.value[1], CHIP_INFO_G17S_A0);
    CHECK(strstr(logbuf, "agx: probe done armed=0 ps=0x400ff chip=0xb030000") != NULL); /* the step-1 pass line (design 3) */
    CHECK(strstr(logbuf, "bring-up stopped at armed=0") != NULL);
    CHECK(!uat.fw_live);
    CHECK(fw.res[AGX_FWRES_T1].va == NULL);
    tear_down();
    CHECK_EQ(f.nwrites, 0); /* teardown of a probe-only run touches nothing either */
}

/* dcache_clean spy: records every clean; when agx_fwinit_init_data cleans table 1 (before the rings are reset) it leaves stale indices in
 * both devctl ring headers (table 2), as a re-init over used tables would, so the reset is visible */
static void (*real_clean)(agx_os *os, const void *va, size_t bytes);
static struct { const void *va; size_t bytes; } cleans[4096];
static unsigned ncleans;
static struct agx_chan_ringtab expect_rt;
static bool sb_clean_saw_table, hdr_clean_saw_zero[2];
static void stale_headers_and_record_clean(agx_os *os, const void *va, size_t bytes)
{
    if (ncleans < sizeof cleans / sizeof cleans[0]) {
        cleans[ncleans].va = va;
        cleans[ncleans].bytes = bytes;
        ncleans++;
    }
    /* memory is checked at the moment of each clean: the cache clean publishes what is in memory right now */
    if (va && fw.res[AGX_FWRES_T1].va && va == state_block() && bytes == AGX_CHAN_STATE_BLOCK_BYTES) {
        const uint8_t *sbp = va;

        if (agx_chan_ringtab_from_fw(&fw, &expect_rt) != AGX_OK)
            memset(&expect_rt, 0xee, sizeof expect_rt);

        sb_clean_saw_table = qw(sbp, AGX_CHAN_RINGTAB_CONSUMER_PTR) == expect_rt.consumer_ptr &&
                             qw(sbp, AGX_CHAN_RINGTAB_CFI_PTR) == expect_rt.cfi_ptr &&
                             qw(sbp, AGX_CHAN_RINGTAB_TAIL_PTR) == expect_rt.tail_ptr &&
                             qw(sbp, AGX_CHAN_RINGTAB_CMD_BASE) == expect_rt.cmd_base &&
                             qw(sbp, AGX_CHAN_RINGTAB_EVENT_HDR) == expect_rt.event_hdr &&
                             qw(sbp, AGX_CHAN_RINGTAB_EVENT_BASE) == expect_rt.event_base;
    }
    for (unsigned role = 0; role < 2; role++) {
        const agx_chan_record *h = chans.ring[AGX_CHAN_RING_DEVCTL(role)].hdr;

        if (va && va == h && bytes == sizeof(agx_chan_record))
            hdr_clean_saw_zero[role] = h->read == 0 && h->cfi == 0 && h->write == 0;
    }
    if (va && va == fw.res[AGX_FWRES_T1].va && bytes == fw.res[AGX_FWRES_T1].bytes && fw.res[AGX_FWRES_T2].va) {
        static const unsigned hdr[2] = {AGX_CHAN_T2_DEVCTL_HDR_ROLE0, AGX_CHAN_T2_DEVCTL_HDR_ROLE1};

        for (unsigned i = 0; i < 2; i++) {
            agx_chan_record *r = (agx_chan_record *)((uint8_t *)fw.res[AGX_FWRES_T2].va + fw.t2_off[hdr[i]]);

            r->read = 5;
            r->cfi = 6;
            r->write = 7;
        }
    }
    real_clean(os, va, bytes);
}

static bool cleaned(const void *va, size_t bytes)
{
    for (unsigned i = 0; i < ncleans; i++)
        if (cleans[i].va == va && cleans[i].bytes == bytes)
            return true;
    return false;
}

/* G-2 [PROVEN]: the six ring-table slots of the role-0 state block are written before the ASC starts, with the values
 * agx_chan_ringtab_from_fw computes from the same fwinit tables; the devctl rings start empty (fresh boot: read = cfi = write = 0, even
 * over stale indices). */
TEST(armed_bring_up_writes_the_ring_table_into_the_state_block) {
    struct agx_chan_ringtab t;
    const uint8_t *sb;

    setup();
    supply_region17(); /* AU1-3 fixture line: past the fw-regwin gate */
    supply_shl2();     /* AU4-4 fixture line: past the shared-l2 pre-check */
    real_clean = f.os.dcache_clean;
    f.os.dcache_clean = stale_headers_and_record_clean;
    ncleans = 0;
    sb_clean_saw_table = hdr_clean_saw_zero[0] = hdr_clean_saw_zero[1] = false;
    agx_bringup_run(&b);
    f.os.dcache_clean = real_clean;
    CHECK(b.reached >= AGX_BS_FW_DATA);
    if (b.reached < AGX_BS_FW_DATA)
        return;
    CHECK_EQ(agx_chan_ringtab_from_fw(&fw, &t), AGX_OK);
    CHECK(sb_clean_saw_table);
    CHECK(hdr_clean_saw_zero[0]);
    CHECK(hdr_clean_saw_zero[1]);
    sb = state_block();
    CHECK_EQ(qw(sb, AGX_CHAN_RINGTAB_CONSUMER_PTR), t.consumer_ptr);
    CHECK_EQ(qw(sb, AGX_CHAN_RINGTAB_CFI_PTR), t.cfi_ptr);
    CHECK_EQ(qw(sb, AGX_CHAN_RINGTAB_TAIL_PTR), t.tail_ptr);
    CHECK_EQ(qw(sb, AGX_CHAN_RINGTAB_CMD_BASE), t.cmd_base);
    CHECK_EQ(qw(sb, AGX_CHAN_RINGTAB_EVENT_HDR), t.event_hdr);
    CHECK_EQ(qw(sb, AGX_CHAN_RINGTAB_EVENT_BASE), t.event_base);
    for (size_t o = AGX_CHAN_RINGTAB_CONSUMER_PTR; o <= AGX_CHAN_RINGTAB_EVENT_BASE; o += 8)
        CHECK(qw(sb, o) != 0);
    /* the rings are bound into the fwinit tables (not allocated) and reset */
    CHECK(dev.chans == &chans);
    for (unsigned role = 0; role < 2; role++) {
        const struct agx_chan_ring *r = &chans.ring[AGX_CHAN_RING_DEVCTL(role)];

        CHECK(r->hdr != NULL && !r->owned);
        if (r->hdr) {
            CHECK_EQ(r->hdr->read, 0);
            CHECK_EQ(r->hdr->cfi, 0);
            CHECK_EQ(r->hdr->write, 0);
        }
    }
    CHECK_EQ(chans.ring[AGX_CHAN_RING_DEVCTL(0)].hdr_gpu, t.consumer_ptr);
    /* what the ladder wrote after initFirmwareData's own cleans is cleaned too: the state block and both devctl headers */
    CHECK(cleaned(sb, AGX_CHAN_STATE_BLOCK_BYTES));
    CHECK(cleaned(chans.ring[AGX_CHAN_RING_DEVCTL(0)].hdr, sizeof(agx_chan_record)));
    CHECK(cleaned(chans.ring[AGX_CHAN_RING_DEVCTL(1)].hdr, sizeof(agx_chan_record)));
    tear_down();
}

/* U-12 / VR 2 T-2 [PROVEN]: the firmware dereferences all 12 DataMaster read and write pointers in its scheduler pre-loop, so the 48 qwords at
 * state +0x20..+0x19f must be in memory before the ASC starts, and the DataMaster headers are reset (read := cfi := write) on every init. The
 * spy checks both at each clean of the state block that happens before the first CPU_CONTROL write, and leaves stale DataMaster indices where
 * a re-init over used tables would. */
static bool dm_clean_ok, dm_clean_seen_after_cpu_control, aux_clean_ok;
static unsigned dm_sb_cleans;
static struct agx_chan_dm_desc expect_dm[AGX_CHAN_DM_DESC_COUNT];
static void dm_desc_spy(agx_os *os, const void *va, size_t bytes)
{
    if (va && fw.res[AGX_FWRES_T1].va && va == state_block() && bytes == AGX_CHAN_STATE_BLOCK_BYTES && !wrote_to(ASC + AGX_ASC_CPU_CONTROL)) {
        bool ok = chans.ring[AGX_CHAN_RING_DM(AGX_DM_TA, 0)].hdr_gpu != 0;
        const uint8_t *sbp = va;

        if (ok && agx_chan_dm_desc_from_chans(&chans, expect_dm) != AGX_OK)
            ok = false;
        for (unsigned i = 0; ok && i < AGX_CHAN_DM_DESC_COUNT; i++) {
            size_t o = AGX_CHAN_DM_DESC_BASE + AGX_CHAN_DM_DESC_STRIDE * i;

            ok = qw(sbp, o) != 0 && qw(sbp, o + 8) != 0 && qw(sbp, o + 16) != 0 && qw(sbp, o + 24) != 0 &&
                 qw(sbp, o) == expect_dm[i].read_ptr && qw(sbp, o + 8) == expect_dm[i].cfi_ptr &&
                 qw(sbp, o + 16) == expect_dm[i].write_ptr && qw(sbp, o + 24) == expect_dm[i].entries;
        }
        {
            struct agx_chan_auxtab ea;

            /* AU1-2 fix F-1: the six log/trace/statistics slots (+0x1d0..+0x1f8) are nonzero and equal to the fwinit GPU VAs at this clean */
            aux_clean_ok = agx_chan_auxtab_from_fw(&fw, &ea) == AGX_OK;
            for (unsigned i = 0; aux_clean_ok && i < AGX_CHAN_AUXTAB_QWORDS; i++)
                aux_clean_ok = qw(sbp, AGX_CHAN_AUXTAB_BASE + 8 * i) != 0 && qw(sbp, AGX_CHAN_AUXTAB_BASE + 8 * i) == ((const uint64_t *)&ea)[i];
        }
        dm_clean_ok = ok; /* the last state-block clean before the ASC start is the one the firmware's first look sees */
        dm_sb_cleans++;
    }
    if (va && fw.res[AGX_FWRES_T1].va && va == state_block() && bytes == AGX_CHAN_STATE_BLOCK_BYTES && wrote_to(ASC + AGX_ASC_CPU_CONTROL))
        dm_clean_seen_after_cpu_control = true;
    if (va && va == fw.res[AGX_FWRES_T1].va && bytes == fw.res[AGX_FWRES_T1].bytes && chans.ring[0].hdr == NULL && fw.res[AGX_FWRES_T2].va) {
        /* the first (init_data) clean: the rings are not bound yet; poison the DataMaster header words the reset must overwrite */
        for (unsigned r = 0; r < AGX_CHAN_DM_RINGS; r++) {
            static const unsigned objbase[3] = {0x3a8, 0x448, 0x4e8};
            unsigned obj = objbase[r / AGX_CHAN_DM_RINGS_PER_TYPE] + 0x28 * (r % AGX_CHAN_DM_RINGS_PER_TYPE);

            for (unsigned h = 0; h < AGX_FWINIT_T2_ENTRIES; h++)
                if (agx_fwinit_t2[h].cpu_slot == obj + 8) {
                    agx_chan_record *rec = (agx_chan_record *)((uint8_t *)fw.res[AGX_FWRES_T2].va + fw.t2_off[h]);

                    rec->write = 3 + 4 * r;
                    rec->read = 0x11;
                    rec->cfi = 0x22;
                }
        }
    }
    real_clean(os, va, bytes);
}

TEST(armed_bring_up_writes_the_dm_descriptors_before_the_asc_starts) {
    struct fake_fw ffw;
    struct agx_chan_dm_desc d[AGX_CHAN_DM_DESC_COUNT];
    const uint8_t *sb;

    setup();
    supply_region17(); /* AU1-3 fixture line: past the fw-regwin gate */
    supply_shl2();     /* AU4-4 fixture line: past the shared-l2 pre-check */
    fake_os_set64(&f, GFX + AGX_OFF_ASC_GFX_RVBAR, 1);
    fake_fw_attach(&ffw, &f, ASC);
    real_clean = f.os.dcache_clean;
    f.os.dcache_clean = dm_desc_spy;
    dm_clean_ok = dm_clean_seen_after_cpu_control = aux_clean_ok = false;
    dm_sb_cleans = 0;
    CHECK_EQ(agx_bringup_run(&b), AGX_OK); /* AU4-4: READY again, the init block is in slot 2 (AU4-1 had to expect the bank-0 refusal) */
    f.os.dcache_clean = real_clean;
    CHECK_EQ(b.reached, AGX_BS_READY);
    CHECK(wrote_to(ASC + AGX_ASC_CPU_CONTROL)); /* the ASC did start: the spy's "before" is a real cut */
    CHECK(dm_sb_cleans >= 1);
    CHECK(dm_clean_ok); /* at the last state-block clean before CPU_CONTROL: 48 qwords nonzero and equal to the bound rings' */
    CHECK(!dm_clean_seen_after_cpu_control);
    CHECK(aux_clean_ok); /* AU1-2 F-1(a): +0x1d0..+0x1f8 equal agx_chan_auxtab_from_fw and nonzero at the last clean before CPU_CONTROL */
    sb = state_block();
    for (size_t o = 0x1c0; o < 0x200; o += 8) /* F-1(b): the whole +0x1c0..+0x1ff run is nonzero after bring-up */
        CHECK(qw(sb, o) != 0);
    CHECK_EQ(agx_chan_dm_desc_from_chans(&chans, d), AGX_OK);
    for (unsigned i = 0; i < AGX_CHAN_DM_DESC_COUNT; i++) {
        size_t o = AGX_CHAN_DM_DESC_BASE + AGX_CHAN_DM_DESC_STRIDE * i;

        CHECK_EQ(qw(sb, o + 0x00), d[i].read_ptr);
        CHECK_EQ(qw(sb, o + 0x08), d[i].cfi_ptr);
        CHECK_EQ(qw(sb, o + 0x10), d[i].write_ptr);
        CHECK_EQ(qw(sb, o + 0x18), d[i].entries);
    }
    for (size_t o = AGX_CHAN_DM_DESC_BASE; o < AGX_CHAN_RINGTAB_CONSUMER_PTR; o += 8)
        CHECK(qw(sb, o) != 0);
    /* the DataMaster headers started stale (write 3 + 4r, read 0x11, cfi 0x22) and ended read = cfi = write, all twelve */
    for (unsigned r = 0; r < AGX_CHAN_DM_RINGS; r++) {
        const agx_chan_record *h = chans.ring[r].hdr;

        CHECK(h != NULL);
        if (h) {
            CHECK_EQ(h->write, 3 + 4 * r);
            CHECK_EQ(h->read, 3 + 4 * r);
            CHECK_EQ(h->cfi, 3 + 4 * r);
        }
    }
    fake_fw_detach(&ffw);
    tear_down();
}

/* final-review-2 N-2 option (a): the region-17 rule is evaluated on the params before agx_power_on, so an armed run that cannot start the
 * firmware writes nothing at all. The fixture is the worst case for writes: iBoot left AFR, GPX and GFX off (agx_power_on would write all
 * three PS words and delay) and iBoot owns the MMU (0xd08000 != 0, so agx_uat_attach would map iBoot's context page through map_phys,
 * write the ctx-0 record there and write 0xd08030). Without region 17 the run stops at "fw-regwin" right after the read-only probe: the
 * fake's write log is empty, no coherent block is allocated, no delay is taken, map_phys is never called, and teardown adds nothing. */
static void actual_follows_target_and_count_chip_reads(fake_os *fo, uint64_t addr); /* below, with the GFX-off tests */
static uint64_t ctx_page[AGX_UAT_PAGE / 8]; /* iBoot's context page as map_phys hands it out */
static unsigned map_phys_calls;
static void *spy_map_phys(agx_os *os, uint64_t pa, size_t bytes)
{
    map_phys_calls++;
    if (pa == SHL2_PA)
        return (void *)shl2_page; /* AU4-4: the shared-L2 view */
    if (pa - HANDOFF_PA < AGX_HANDOFF_PAGE && bytes <= AGX_HANDOFF_PAGE - (pa - HANDOFF_PA))
        return (char *)handoff_page + (pa - HANDOFF_PA); /* S1-B2: the handoff region */
    return (void *)ctx_page; /* iBoot's GPTBAT page (the test PA 0x900000000 in 0xd0802c) */
}
static void spy_unmap_phys(agx_os *os, void *va, size_t bytes) {}

static void domains_off_and_iboot_owns_the_mmu(void)
{
    fake_os_set32(&f, GFX + AGX_PMGR_PS_OFF_GPX, 0);
    fake_os_set32(&f, GFX + AGX_PMGR_PS_OFF_AFR, 0);
    fake_os_set32(&f, GFX + AGX_PMGR_PS_OFF_GFX, 0);
    fake_os_set32(&f, GFX + 0xd08000, 1);                            /* MMU enabled by iBoot */
    fake_os_set32(&f, GFX + 0xd0802c, (uint32_t)(0x900000000ULL >> 14)); /* iBoot's table base (test PA) */
    memset(ctx_page, 0, sizeof ctx_page);
    map_phys_calls = 0;
    b.map_phys = spy_map_phys;
    b.unmap_phys = spy_unmap_phys;
}

TEST(armed_bring_up_without_region_17_writes_nothing_at_all) {
    unsigned logs;

    setup();
    domains_off_and_iboot_owns_the_mmu();
    CHECK_EQ(agx_bringup_run(&b), AGX_EUNRESOLVED);
    CHECK(b.stop != NULL);
    if (b.stop)
        CHECK_STR(b.stop, "fw-regwin");
    CHECK_EQ(b.stop_st, AGX_EUNRESOLVED);
    CHECK_EQ(b.reached, AGX_BS_PROBE); /* only the read-only probe ran */
    CHECK_EQ(f.nwrites, 0);             /* no PMGR write, no 0xd08030, no Fender write: no register at all */
    CHECK(!wrote_to(GFX + AGX_PMGR_PS_OFF_GFX) && !wrote_to(GFX + 0xd08030));
    CHECK_EQ(map_phys_calls, 0);        /* iBoot's context page was never mapped ... */
    for (size_t i = 0; i < sizeof ctx_page / sizeof ctx_page[0]; i++)
        CHECK_EQ(ctx_page[i], 0);       /* ... so no ctx-0 record exists */
    CHECK_EQ(f.live_allocs, 0);         /* no UAT table, no fw buffer */
    CHECK_EQ(f.udelays, 0);             /* not even the sgx toggle's 10 us */
    CHECK(fw.res[AGX_FWRES_T1].va == NULL);
    CHECK_EQ(uat.fw_live, 0);
    CHECK(dev.rtkit == NULL);
    CHECK(strstr(logbuf, "agx_fwinit: firmware register window, 0x2850 +0x8f0 = region 17, UNRESOLVED (U-13)\n"
                         "bring-up stopped at fw-regwin: 5 (AGX_EUNRESOLVED: observation fact missing, expected)\n") != NULL);
    CHECK(strstr(logbuf, "gfx ready") == NULL);
    logs = f.nlog;
    agx_bringup_teardown(&b);
    CHECK_EQ(f.nwrites, 0); /* teardown of the stopped run touches nothing either */
    CHECK_EQ(f.live_allocs, 0);
    CHECK_EQ(map_phys_calls, 0);
    CHECK_EQ(f.nlog, logs);
}

/* Control for the test above: the same fixture with region 17 supplied does write the PMGR PS words, maps iBoot's page, writes the ctx-0
 * record and 0xd08030, and allocates. So the empty write log above comes from the pre-check, not from a fixture that writes nothing. */
TEST(the_worst_case_fixture_writes_pmgr_and_the_ctx0_record_when_region_17_is_supplied) {
    setup();
    domains_off_and_iboot_owns_the_mmu();
    supply_region17();
    supply_shl2();     /* AU4-4 fixture line: past the shared-l2 pre-check */
    f.on_read = actual_follows_target_and_count_chip_reads;
    agx_bringup_run(&b); /* stops at agx_asc_start (RVBAR bit 0 clear) after fw_live */
    CHECK(b.reached >= AGX_BS_UAT);
    CHECK(wrote_to(GFX + AGX_PMGR_PS_OFF_AFR) && wrote_to(GFX + AGX_PMGR_PS_OFF_GPX) && wrote_to(GFX + AGX_PMGR_PS_OFF_GFX));
    CHECK(wrote_to(GFX + 0xd08030));
    CHECK(map_phys_calls >= 1);
    CHECK(ctx_page[0] != 0 || ctx_page[1] != 0);
    CHECK(f.live_allocs > 0);
    f.on_read = NULL;
    tear_down();
}

/* Plan AU1-3, final-review M-1, kept as the second line after final-review-2 N-2 (a): the late fail-closed check before agx_rtkit_init
 * still stops the ladder if region 17 is gone by then (here a hook clears it at the MMU-enable write, after the pre-check let the run
 * through). Without region 17 (0x2850 +0x8f0, the firmware register window the g17s firmware writes through in its first scheduler pass,
 * VR 3 V-1 [PROVEN]; U-13) the armed ladder stops at fw-regwin with AGX_EUNRESOLVED before agx_rtkit_init and fw_live. The scripted
 * firmware and RVBAR bit 0 are there, so without the gate the run would reach READY: the stop is the only thing that keeps the ASC from
 * starting. No ASC register (CPU_CONTROL, the mailbox) is written, fw_live stays 0, and teardown frees every fw buffer. */
static void drop_region17_at_mmu_enable(fake_os *fo, uint64_t addr)
{
    if (addr == GFX + 0xd08000)
        fw.params.regions[AGX_FWINIT_BLK0_REGWIN] = (agx_fwinit_region){0};
}

TEST(armed_bring_up_losing_region_17_after_the_precheck_stops_at_the_second_fw_regwin_before_fw_live) {
    struct fake_fw ffw;
    size_t n;
    unsigned live;
    const struct fake_os_write *w;

    setup();
    supply_region17(); /* the pre-check passes ... */
    supply_shl2();     /* AU4-4 fixture line: past the shared-l2 pre-check */
    f.on_write = drop_region17_at_mmu_enable; /* ... and the region is gone before the late check */
    fake_os_set64(&f, GFX + AGX_OFF_ASC_GFX_RVBAR, 1);
    fake_fw_attach(&ffw, &f, ASC);
    CHECK_EQ(agx_bringup_run(&b), AGX_EUNRESOLVED);
    f.on_write = NULL;
    CHECK(wrote_to(GFX + 0xd08000)); /* the hook point was reached: the run got past the pre-check */
    CHECK(b.stop != NULL);
    if (b.stop)
        CHECK_STR(b.stop, "fw-regwin");
    CHECK_EQ(b.stop_st, AGX_EUNRESOLVED);
    CHECK_EQ(b.reached, AGX_BS_HANDOFF); /* everything up to the handoff init + verify ran (S1-B2: both passed on the zero fixture) */
    CHECK_EQ(uat.fw_live, 0);
    CHECK(dev.rtkit == NULL); /* agx_rtkit_init did not run */
    CHECK(!dev.asc_started);
    CHECK(!wrote_to(ASC + AGX_ASC_CPU_CONTROL));
    CHECK(!wrote_to(ASC + AGX_ASC_INBOX0_DATA0));
    CHECK(!wrote_to(ASC + AGX_ASC_INBOX0_DATA1));
    w = fake_os_writes(&f, &n);
    for (size_t i = 0; i < n; i++)
        CHECK(w[i].addr < ASC || w[i].addr >= ASC + AGX_ASC_GFX_LEN); /* no ASC register at all */
    CHECK_EQ(ffw.stage, 0);
    CHECK_EQ(ffw.nsent, 0);
    CHECK(!chans.submission_enabled);
    CHECK(strstr(logbuf, "agx_fwinit: firmware register window, 0x2850 +0x8f0 = region 17, UNRESOLVED (U-13)") != NULL);
    CHECK(strstr(logbuf, "bring-up stopped at fw-regwin") != NULL);
    CHECK(strstr(logbuf, "gfx ready") == NULL);
    if (fw.res[AGX_FWRES_T1].va)
        CHECK_EQ(qw(fw.res[AGX_FWRES_T1].va, fw.t1_off[0] + 0x8f0), 0); /* the block the firmware would have read: window base 0 */
    /* not live: teardown unmaps and frees the six fw buffers and writes no ASC register */
    live = f.live_allocs;
    log_clear();
    agx_bringup_teardown(&b);
    CHECK_EQ(f.live_allocs, live - AGX_FWRES_COUNT);
    CHECK(strstr(logbuf, "buffers kept") == NULL);
    CHECK(!wrote_to(ASC + AGX_ASC_CPU_CONTROL));
    CHECK(!wrote_to(ASC + AGX_ASC_OUTBOX0_CTRL));
    fake_fw_detach(&ffw);
}

/* Ruling D-11: once fw_live is set the firmware may read any buffer it was given, so teardown frees and unmaps nothing: the coherent
 * blocks stay allocated and the init block is still reachable through the UAT. Never agx_power_off (Ruling D-6): no PMGR write. */
TEST(teardown_after_live_frees_and_unmaps_nothing) {
    unsigned live;
    size_t writes;
    uint64_t pa = 0;

    setup();
    supply_region17(); /* AU1-3 fixture line: past the fw-regwin gate */
    supply_shl2();     /* AU4-4 fixture line: past the shared-l2 pre-check */
    agx_bringup_run(&b);
    CHECK_EQ(uat.fw_live, 1);
    live = f.live_allocs;
    writes = f.nwrites;
    log_clear();
    agx_bringup_teardown(&b);
    CHECK(strstr(logbuf, "power") == NULL); /* Ruling D-6: teardown never calls agx_power_off (its refusal would log) */
    CHECK_EQ(f.live_allocs, live);
    CHECK_EQ(f.nwrites, writes); /* no PMGR off-write, no ASC write (the ASC never started) */
    CHECK(strstr(f.last_log, "firmware live, buffers kept (Ruling D-11)") != NULL);
    for (int i = 0; i < AGX_FWRES_COUNT; i++)
        CHECK(fw.res[i].va != NULL);
    CHECK(fake_uat_walk(&uat, AGX_UAT_CTX_FW, agx_fwinit_block_gpu_va(&fw), &pa, NULL));
    CHECK_EQ(pa, fw.res[AGX_FWRES_BLOCK].pa);
    CHECK(dev.chans == NULL); /* the channels are closed (agx_chan_fini), their memory is the tables' */
    tear_down();
}

/* A map failure part way through the fw buffers (before fw_live): teardown unmaps the buffers that were mapped and frees all six fw
 * buffers. The failure is injected by giving the third fw allocation (the config single) a PA the UAT refuses (tag bit 63). */
static unsigned taint_countdown;
static void *(*real_alloc)(agx_os *os, size_t bytes, size_t align, uint64_t *out_pa);
static void *tainting_alloc(agx_os *os, size_t bytes, size_t align, uint64_t *out_pa)
{
    void *va = real_alloc(os, bytes, align, out_pa);

    if (va && taint_countdown && --taint_countdown == 0)
        *out_pa |= FAKE_OS_PA_TAG;
    return va;
}
/* the MMU-enable write is the last register write of agx_uat_program; the fw buffers are the next allocations */
static void arm_taint_at_mmu_enable(fake_os *fo, uint64_t addr)
{
    if (addr == GFX + 0xd08000)
        taint_countdown = 3;
}

TEST(teardown_before_live_frees_everything) {
    unsigned live;
    uint64_t t1_va, t2_va;

    setup();
    supply_region17(); /* final-review-2 N-2 (a) fixture line: past the fw-regwin pre-check before agx_power_on */
    supply_shl2();     /* AU4-4 fixture line: past the shared-l2 pre-check */
    real_alloc = f.os.alloc_coherent;
    f.os.alloc_coherent = tainting_alloc;
    taint_countdown = 0;
    f.on_write = arm_taint_at_mmu_enable;
    CHECK_EQ(agx_bringup_run(&b), AGX_EINVAL);
    CHECK(b.stop != NULL);
    if (b.stop)
        CHECK_STR(b.stop, "map fw buffers");
    CHECK_EQ(b.reached, AGX_BS_FW_ALLOC);
    CHECK_EQ(b.fw_mapped, 2);
    CHECK(!uat.fw_live);
    t1_va = fw.res[AGX_FWRES_T1].fwva;
    t2_va = fw.res[AGX_FWRES_T2].fwva;
    CHECK(fake_uat_walk(&uat, AGX_UAT_CTX_FW, t1_va, NULL, NULL));
    live = f.live_allocs;
    log_clear();
    agx_bringup_teardown(&b);
    CHECK(strstr(logbuf, "power") == NULL); /* Ruling D-6 */
    CHECK_EQ(f.live_allocs, live - AGX_FWRES_COUNT); /* exactly the six fw buffers; the UAT's own tables stay with the glue */
    for (int i = 0; i < AGX_FWRES_COUNT; i++)
        CHECK(fw.res[i].va == NULL);
    CHECK(!fake_uat_walk(&uat, AGX_UAT_CTX_FW, t1_va, NULL, NULL));
    CHECK(!fake_uat_walk(&uat, AGX_UAT_CTX_FW, t2_va, NULL, NULL));
    CHECK_EQ(b.fw_mapped, 0);
    CHECK_EQ(b.reached, AGX_BS_NONE);
    f.os.alloc_coherent = real_alloc;
    f.on_write = NULL;
}

/* GFX off at the probe (PS bits 7:4 != 0xf): the probe makes its one read, power-on brings the domains up, and CHIP_INFO_0 is then read
 * exactly once, after the GFX PS write. */
static unsigned chip_reads, chip_reads_before_gfx_write;
static void actual_follows_target_and_count_chip_reads(fake_os *fo, uint64_t addr)
{
    if (addr == GFX + AGX_PMGR_PS_OFF_GPX || addr == GFX + AGX_PMGR_PS_OFF_AFR || addr == GFX + AGX_PMGR_PS_OFF_GFX) {
        uint32_t v = fake_os_get32(fo, addr);

        fake_os_set32(fo, addr, (v & ~AGX_PMGR_PS_ACTUAL_MASK) | (v & AGX_PMGR_PS_TARGET_MASK) << AGX_PMGR_PS_ACTUAL_SHIFT);
    }
    if (addr == GFX + AGX_GFX_CHIP_INFO_0) {
        chip_reads++;
        if (!wrote_to(GFX + AGX_PMGR_PS_OFF_GFX))
            chip_reads_before_gfx_write++;
    }
}

/* GFX on at the probe: the chip comes from the probe's CHIP_INFO_0 read; the ladder does not read the register a second time. */
TEST(armed_bring_up_with_gfx_on_takes_the_chip_from_the_probe_read) {
    setup();
    supply_region17(); /* AU1-3 fixture line: past the fw-regwin gate */
    supply_shl2();     /* AU4-4 fixture line: past the shared-l2 pre-check */
    chip_reads = chip_reads_before_gfx_write = 0;
    f.on_read = actual_follows_target_and_count_chip_reads;
    agx_bringup_run(&b);
    CHECK(b.probe.gfx_on);
    CHECK_EQ(chip_reads, 1);
    CHECK_EQ(dev.chip_id, AGX_FW_CHIP_G17S);
    CHECK(b.reached >= AGX_BS_CHIP);
    f.on_read = NULL;
    tear_down();
}

TEST(armed_bring_up_with_gfx_off_reads_chip_info_once_after_power_on) {
    setup();
    supply_region17(); /* AU1-3 fixture line: past the fw-regwin gate */
    supply_shl2();     /* AU4-4 fixture line: past the shared-l2 pre-check */
    fake_os_set32(&f, GFX + AGX_PMGR_PS_OFF_GPX, 0);
    fake_os_set32(&f, GFX + AGX_PMGR_PS_OFF_AFR, 0);
    fake_os_set32(&f, GFX + AGX_PMGR_PS_OFF_GFX, 0);
    chip_reads = chip_reads_before_gfx_write = 0;
    f.on_read = actual_follows_target_and_count_chip_reads;
    agx_bringup_run(&b);
    CHECK(!b.probe.gfx_on);
    CHECK_EQ(b.probe.skipped, 0x3fffe);
    CHECK(wrote_to(GFX + AGX_PMGR_PS_OFF_GFX));
    CHECK_EQ(chip_reads, 1);
    CHECK_EQ(chip_reads_before_gfx_write, 0);
    CHECK_EQ(dev.chip_id, AGX_FW_CHIP_G17S);
    CHECK(b.reached >= AGX_BS_CHIP);
    f.on_read = NULL;
    tear_down();
}

/* D-11: a ladder that went live is not run again on the same structs (agx_uat_init would clear fw_live and re-root the translation
 * tables under a firmware that may be running): refused before any access. */
TEST(rerun_after_live_teardown_is_refused_without_any_access) {
    unsigned live;
    size_t writes;
    uint64_t root0;
    int reached;

    setup();
    supply_region17(); /* AU1-3 fixture line: past the fw-regwin gate */
    supply_shl2();     /* AU4-4 fixture line: past the shared-l2 pre-check */
    agx_bringup_run(&b);
    agx_bringup_teardown(&b);
    CHECK_EQ(uat.fw_live, 1);
    writes = f.nwrites;
    live = f.live_allocs;
    root0 = uat.root_pa[0];
    reached = b.reached;
    CHECK_EQ(agx_bringup_run(&b), AGX_EPOLICY);
    CHECK(b.stop != NULL);
    if (b.stop)
        CHECK_STR(b.stop, "fw_live");
    CHECK_EQ(b.stop_st, AGX_EPOLICY);
    CHECK_EQ(uat.fw_live, 1);
    CHECK_EQ(f.nwrites, writes);
    CHECK_EQ(f.live_allocs, live);
    CHECK_EQ(uat.root_pa[0], root0);
    CHECK_EQ(b.reached, reached);
    tear_down();
}

/* Invalid inputs: nothing is touched. */
TEST(bring_up_refuses_missing_inputs_without_any_access) {
    setup();
    CHECK_EQ(agx_bringup_run(NULL), AGX_EINVAL);
    b.chans = NULL;
    CHECK_EQ(agx_bringup_run(&b), AGX_EINVAL);
    if (b.stop)
        CHECK_STR(b.stop, "agx_bringup_run");
    CHECK_EQ(b.reached, AGX_BS_NONE);
    CHECK_EQ(f.nwrites, 0);
    CHECK_EQ(f.live_allocs, 0);
    agx_bringup_teardown(NULL);
}

/* the whole armed ladder to the ready word against a scripted gfx-asc (fake_fw.c). The fixture leaves GFX on (iboot_left_domains_on),
 * so the PMGR words stay untouched; RVBAR bit 0 is set (the image-loaded precondition of agx_asc_start); the chip is the G17S A0 test input
 * of , not an M5 fact. AU4-4 restores the 434c3e1 body (AU4-1 had to stop it at the refused bank-0 init block): the init block is a
 * slot-2 VA, the init word carries its low 44 bits and the firmware reads it at 0xfffff00000000000 | A (armfw 0x214b8 [PROVEN]). */
TEST(armed_bring_up_reaches_ready_with_a_scripted_firmware) {
    struct fake_fw ffw;
    size_t n;
    const struct fake_os_write *w;
    unsigned acks21 = 0, inits20 = 0, start_eps = 0;

    setup();
    supply_region17(); /* AU1-3 fixture line: past the fw-regwin gate */
    supply_shl2();     /* AU4-4 fixture line: past the shared-l2 pre-check */
    fake_os_set64(&f, GFX + AGX_OFF_ASC_GFX_RVBAR, 1);
    fake_fw_attach(&ffw, &f, ASC);
    CHECK_EQ(agx_bringup_run(&b), AGX_OK);
    CHECK(b.stop == NULL);
    CHECK_EQ(b.stop_st, AGX_OK);
    CHECK_EQ(b.reached, AGX_BS_READY);
    CHECK(rtkit.gfx_ready);
    CHECK_EQ(rtkit.state, AGX_RTKIT_ROLLCALL_DONE);
    CHECK_EQ(rtkit.rx_owner, AGX_RX_DPC); /* the ready word handed the outbox to the DPC */
    CHECK(chans.submission_enabled);
    CHECK_EQ(uat.fw_live, 1);
    CHECK(dev.asc_started);
    CHECK_EQ(ffw.stage, 3);
    CHECK_EQ(ffw.protocol_errors, 0);
    CHECK(agx_fwcpu_va_ok(agx_fwinit_block_gpu_va(&fw), AGX_UAT_PAGE)); /* AU4-4: the block is in slot 2 */
    CHECK_EQ(ffw.init_va, agx_fwinit_block_gpu_va(&fw) & AGX_RTKIT_GFX_INIT_ADDR_MASK);
    CHECK_EQ(agx_fwcpu_init_va(ffw.init_va), agx_fwinit_block_gpu_va(&fw)); /* where the firmware reads it */
    CHECK_EQ(ffw.init_words, 1);
    CHECK_EQ(ffw.started_eps, 3);
    CHECK_EQ(ffw.acks, 1);
    CHECK(strstr(logbuf, "agx: gfx ready role 0 ack sent") != NULL);
    /* every host word, in order: HELLO_ACK, rollcall reply, START_EP 0x20, START_EP 0x21, AP_PWR_STATE, init word, 0x89 ack */
    CHECK_EQ(ffw.nsent, 7);
    for (unsigned i = 0; i < ffw.nsent && i < 7; i++) {
        uint32_t ep = (uint32_t)ffw.sent[i][1];

        acks21 += ep == AGX_RTKIT_EP_GFX_NOTES && ffw.sent[i][0] == AGX_RTKIT_GFX_ACK_WORD;
        inits20 += ep == AGX_RTKIT_EP_GFX_CMD && (ffw.sent[i][0] >> 48) == 0x81;
        start_eps += ep == AGX_RTKIT_EP_MGMT && agx_rtkit_msg_type(ffw.sent[i][0]) == AGX_RTKIT_MGMT_START_EP;
    }
    CHECK_EQ(acks21, 1); /* the 0x89 ack went out on ep 0x21 exactly once */
    CHECK_EQ(inits20, 1);
    CHECK_EQ(start_eps, 2);
    CHECK_EQ(ffw.sent[0][0], AGX_RTKIT_HELLO_ACK_WORD);
    CHECK_EQ(ffw.sent[6][0], AGX_RTKIT_GFX_ACK_WORD);
    CHECK_EQ(ffw.sent[6][1], AGX_RTKIT_EP_GFX_NOTES);
    CHECK_EQ(ffw.sent[5][1], AGX_RTKIT_EP_GFX_CMD);
    CHECK_EQ(ffw.sent[1][0], 0x0088000100000000ULL);
    CHECK_EQ(ffw.sent[2][0], 0x0050002000000002ULL);
    CHECK_EQ(ffw.sent[3][0], 0x0050002100000002ULL);
    CHECK_EQ(ffw.sent[4][0], 0x00b0000000000020ULL);
    CHECK_EQ(ffw.sent[5][0], AGX_RTKIT_GFX_INIT_WORD | (agx_fwinit_block_gpu_va(&fw) & AGX_RTKIT_GFX_INIT_ADDR_MASK));
    CHECK_EQ(ffw.sent[5][0], 0x00810c2000180000ULL); /* block = FW8 base + T2 0x178000 + CFG 0x4000 + RECORD 0x4000 */
    /* no write outside the GPU window; PMGR words untouched (GFX was left on); CPU_CONTROL got RUN exactly once */
    w = fake_os_writes(&f, &n);
    CHECK(n > 0);
    unsigned runs = 0;
    for (size_t i = 0; i < n; i++) {
        CHECK(w[i].addr >= GFX && w[i].addr < GFX + AGX_GFX_WIN_LEN);
        runs += w[i].addr == ASC + AGX_ASC_CPU_CONTROL;
    }
    CHECK_EQ(runs, 1);
    CHECK(!wrote_to(GFX + AGX_PMGR_PS_OFF_GPX) && !wrote_to(GFX + AGX_PMGR_PS_OFF_AFR) && !wrote_to(GFX + AGX_PMGR_PS_OFF_GFX));
    tear_down();
    fake_fw_detach(&ffw);
}

/* T8 review M1: no ready word (a firmware that hangs after the init word) stops the ladder at agx_rtkit_gfx_init with submission still off
 * and no 0x89 ack; the firmware stays live (grow-only). Kills "submission_enabled = 1 before agx_rtkit_gfx_init". */
TEST(armed_bring_up_without_a_ready_word_stops_at_gfx_init_with_submission_off) {
    struct fake_fw ffw;

    setup();
    supply_region17(); /* AU1-3 fixture line: past the fw-regwin gate */
    supply_shl2();     /* AU4-4 fixture line: past the shared-l2 pre-check */
    fake_os_set64(&f, GFX + AGX_OFF_ASC_GFX_RVBAR, 1);
    fake_fw_attach(&ffw, &f, ASC);
    ffw.no_ready = 1;
    CHECK(agx_bringup_run(&b) != AGX_OK);
    /* AU4-4: the 434c3e1 expectations again (the init word is sent, no ready word comes back) */
    CHECK(b.stop != NULL);
    if (b.stop)
        CHECK_STR(b.stop, "agx_rtkit_gfx_init");
    CHECK_EQ(b.reached, AGX_BS_RTKIT);
    CHECK_EQ(chans.submission_enabled, 0);
    CHECK_EQ(ffw.init_words, 1);
    CHECK_EQ(ffw.acks, 0);
    CHECK(!rtkit.gfx_ready);
    CHECK_EQ(uat.fw_live, 1);
    tear_down();
    fake_fw_detach(&ffw);
}

/* T8 review M1: teardown after READY with the firmware live disarms the ISR/DPC (OUTBOX0 gate off, owner back to bring-up) and keeps every
 * buffer mapped and allocated. Kills "agx_rtkit_rx_disarm removed from teardown". The fake overwrites OUTBOX0_CTRL on reads, so the gate is
 * checked in the write log. AU4-4 restores the 434c3e1 body (the DPC owns the outbox after READY again); the shared-L2 links stay too. */
TEST(teardown_after_ready_disarms_and_keeps_every_buffer) {
    struct fake_fw ffw;
    size_t n, from;
    unsigned live;
    bool gate_off = false;
    const struct fake_os_write *w;
    uint64_t links[AGX_UAT_SHL2_ENTRIES];

    setup();
    supply_region17(); /* AU1-3 fixture line: past the fw-regwin gate */
    supply_shl2();     /* AU4-4 fixture line: past the shared-l2 pre-check */
    fake_os_set64(&f, GFX + AGX_OFF_ASC_GFX_RVBAR, 1);
    fake_fw_attach(&ffw, &f, ASC);
    CHECK_EQ(agx_bringup_run(&b), AGX_OK);
    CHECK_EQ(rtkit.rx_owner, AGX_RX_DPC);
    live = f.live_allocs;
    from = f.nwrites;
    memcpy(links, shl2_page, sizeof links);
    log_clear();
    agx_bringup_teardown(&b);
    CHECK_EQ(rtkit.rx_owner, AGX_RX_BRINGUP);
    w = fake_os_writes(&f, &n);
    for (size_t i = from; i < n; i++)
        if (w[i].addr == ASC + AGX_ASC_OUTBOX0_CTRL && !(w[i].value & AGX_ASC_OUTBOX0_CTRL_ENABLE))
            gate_off = true;
    CHECK(gate_off);
    CHECK_EQ(f.live_allocs, live);
    CHECK(fake_uat_walk(&uat, AGX_UAT_CTX_FW, agx_fwinit_block_gpu_va(&fw), NULL, NULL));
    CHECK(memcmp(links, shl2_page, sizeof links) == 0); /* AU4-4: no shared-L2 entry is unlinked while the firmware is live */
    CHECK_EQ(shl2_unmaps, 0);
    CHECK(strstr(logbuf, "firmware live, buffers kept") != NULL);
    tear_down(); /* host-only cleanup */
    fake_fw_detach(&ffw);
}

/* the scripted firmware follows the state-block ring slots. After the ready word it answers the devctl kick (0x84000000000011 on
 * ep 0x21) the way vendor function / vendor function do (G-2 3.5 [PROVEN] order): it reads the slots +0x1a0/+0x1a8/+0x1b0 of the
 * state block, translates them through the host's own UAT tables, stores cfi := tail, then read := tail, and posts one type-1 event entry
 * with a zero bitmap through the slots +0x1c0/+0x1c8. The host side is the real core: agx_submit_devctl, agx_submit_wait, agx_fwring_drain. */
TEST(armed_bring_up_devctl_0x1b_round_trip_through_the_state_block_slots) {
    struct fake_fw ffw;
    struct agx_submit sub = {0};
    struct agx_fwring_set set;
    uint32_t stamps[4] = {0xdeadbeef, 0xdeadbeef, 0xdeadbeef, 0xdeadbeef};
    uint64_t fence = 0;
    const agx_chan_record *h;

    setup();
    supply_region17(); /* AU1-3 fixture line: past the fw-regwin gate */
    supply_shl2();     /* AU4-4 fixture line: past the shared-l2 pre-check */
    fake_os_set64(&f, GFX + AGX_OFF_ASC_GFX_RVBAR, 1);
    fake_fw_attach(&ffw, &f, ASC);
    ffw.uat = &uat; /* the firmware CPU's view: slot 2 through the shared L2 page (AU4-4) */
    CHECK_EQ(agx_bringup_run(&b), AGX_OK); /* AU4-4: the 434c3e1 round trip again, now through slot-2 VAs */
    CHECK_EQ(b.reached, AGX_BS_READY);
    CHECK_EQ(agx_fwring_bind(&set, &fw), AGX_OK);
    h = chans.ring[AGX_CHAN_RING_DEVCTL(0)].hdr;
    CHECK_EQ(h->read, 0);
    CHECK_EQ(h->write, 0);

    CHECK_EQ(agx_submit_devctl(&dev, &sub, AGX_DC_QUERY_SFE_THM_COUNT, NULL, &fence), AGX_OK);
    CHECK_EQ(fence, 1);
    CHECK_EQ(h->write, 1);
    CHECK_EQ(agx_submit_fence(&sub), 0); /* not complete before the firmware has run */
    CHECK_EQ(agx_submit_wait(&dev, &sub, AGX_SUBMIT_DEVCTL_TIMEOUT_US), AGX_OK);
    CHECK_EQ(agx_submit_fence(&sub), 1);
    CHECK(!sub.pending);
    CHECK_EQ(sub.timeouts, 0);
    /* the firmware's stores, in the host's own ring header: cfi := tail, read := tail */
    CHECK_EQ(h->read, 1);
    CHECK_EQ(h->cfi, 1);
    CHECK_EQ(h->write, 1);
    CHECK_EQ(ffw.devctl_kicks, 1);
    CHECK_EQ(ffw.devctl_entries, 1);
    CHECK_EQ(ffw.last_opcode, AGX_DC_QUERY_SFE_THM_COUNT);
    CHECK_EQ(ffw.events_posted, 1);
    CHECK_EQ(ffw.ring_errors, 0);
    CHECK_EQ(ffw.protocol_errors, 0);

    /* the event entry arrives through the drain: one entry, no stamp, no protocol error on any ring */
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 1);
    agx_fwring_take_stamps(&set, stamps);
    CHECK_EQ(stamps[0] | stamps[1] | stamps[2] | stamps[3], 0);
    for (unsigned i = 0; i < AGX_FWR_COUNT; i++) {
        CHECK_EQ(set.ring[i].proto_err, 0);
        CHECK(!set.ring[i].stopped);
    }
    CHECK_EQ(set.ring[AGX_FWR_EVENT].consumed, 1);
    CHECK_EQ(set.faults, 0);
    CHECK_EQ(set.chan_errors, 0);
    CHECK_EQ(set.other, 0);
    CHECK(agx_fwring_ready(&set));
    CHECK_EQ(agx_fwring_drain(&set, &f.os), 0); /* nothing more */
    tear_down();
    fake_fw_detach(&ffw);
}

/* T9 F6: the firmware keeps the host's OUTBOX0_CTRL gate bit when it rewrites the pending count, and fake_fw_detach removes every hook:
 * after it a read of the outbox no longer changes the register. Reads go through agx_rd32 so the hook runs; fails with the `& 1u` dropped (checked by mutation). */
TEST(fake_fw_keeps_the_outbox_gate_bit_and_detach_removes_the_hooks) {
    struct fake_fw ffw;

    setup();
    fake_fw_attach(&ffw, &f, ASC);
    fake_os_set32(&f, ASC + AGX_ASC_OUTBOX0_CTRL, AGX_ASC_OUTBOX0_CTRL_ENABLE);
    (void)agx_rd32(&f.os, ASC + AGX_ASC_OUTBOX0_CTRL); /* through the OS accessor so fw_hook runs (fake_os_get32 is a backdoor) */
    CHECK_EQ(fake_os_get32(&f, ASC + AGX_ASC_OUTBOX0_CTRL) & AGX_ASC_OUTBOX0_CTRL_ENABLE, AGX_ASC_OUTBOX0_CTRL_ENABLE);
    CHECK_EQ(fake_os_get32(&f, ASC + AGX_ASC_OUTBOX0_CTRL), AGX_ASC_OUTBOX0_CTRL_ENABLE); /* nothing queued: gate bit only */
    /* pending branch: one queued word, gate bit and the pending count both read back */
    ffw.q[0][0] = 0;
    ffw.q[0][1] = 0;
    ffw.qn = 1;
    (void)agx_rd32(&f.os, ASC + AGX_ASC_OUTBOX0_CTRL);
    CHECK_EQ(fake_os_get32(&f, ASC + AGX_ASC_OUTBOX0_CTRL) & AGX_ASC_OUTBOX0_CTRL_ENABLE, AGX_ASC_OUTBOX0_CTRL_ENABLE);
    CHECK(fake_os_get32(&f, ASC + AGX_ASC_OUTBOX0_CTRL) > AGX_ASC_OUTBOX0_CTRL_ENABLE);
    ffw.qn = 0;
    fake_fw_detach(&ffw);
    CHECK(f.on_read == NULL);
    CHECK(f.on_udelay == NULL);
    fake_os_set32(&f, ASC + AGX_ASC_OUTBOX0_CTRL, 0x1234);
    (void)agx_rd32(&f.os, ASC + AGX_ASC_OUTBOX0_CTRL);
    CHECK_EQ(fake_os_get32(&f, ASC + AGX_ASC_OUTBOX0_CTRL), 0x1234);
    tear_down();
}

/* ---- FR2-R1 (T14 review M-1): bring-up records the fw buffers it maps in agx_mm (band FW) before it maps them, when the glue set dev.mm,
 * so a later agx_mm_map in the band goes around them. */
static struct agx_mm mm;

static void setup_mm(void)
{
    setup();
    supply_region17();
    supply_shl2();     /* AU4-4 fixture line: past the shared-l2 pre-check */
    CHECK_EQ(agx_mm_init(&mm, &f.os, &uat), AGX_OK);
    dev.mm = &mm;
}

static unsigned bringup_extents(void)
{
    unsigned n = 0;

    for (unsigned i = 0; i < mm.n; i++)
        n += mm.ext[i].owner == AGX_MM_OWNER_BRINGUP;
    return n;
}

TEST(armed_bring_up_records_every_fw_buffer_in_agx_mm_and_a_later_agx_mm_map_goes_around_them) {
    struct fake_fw ffw;
    uint64_t va, end;

    setup_mm();
    fake_os_set64(&f, GFX + AGX_OFF_ASC_GFX_RVBAR, 1);
    fake_fw_attach(&ffw, &f, ASC);
    CHECK_EQ(agx_bringup_run(&b), AGX_OK); /* AU4-4: READY again (AU4-1 had to expect the bank-0 refusal) */
    CHECK_EQ(b.reached, AGX_BS_READY);
    CHECK_EQ(bringup_extents(), AGX_FWRES_COUNT);
    for (int i = 0; i < AGX_FWRES_COUNT; i++) {
        bool found = false;

        for (unsigned k = 0; k < mm.n; k++) {
            const struct agx_mm_ext *x = &mm.ext[k];

            if (x->owner == AGX_MM_OWNER_BRINGUP && x->va == fw.res[i].fwva) {
                found = true;
                CHECK_EQ(x->pa, fw.res[i].pa);
                CHECK_EQ(x->len, fw.res[i].bytes);
                struct agx_fwres_kext k;

                CHECK_EQ(agx_fwinit_res_kext((enum agx_fwinit_res)i, &k), AGX_OK);
                CHECK_EQ(x->band, k.gart_range == 8 ? AGX_MM_BAND_FW8 : AGX_MM_BAND_FW9); /* AU4-4: was AGX_MM_BAND_FW */
                CHECK_EQ((int)x->cls, (int)k.cls); /* AU4-3: was AGX_UAT_CLASS_FW */
            }
        }
        CHECK(found);
    }
    /* AU4-4: the range-8 buffers start at the FW8 band base and end with the init block, the range-9 ones at the FW9 base */
    end = fw.res[AGX_FWRES_BLOCK].fwva + fw.res[AGX_FWRES_BLOCK].bytes;
    CHECK_EQ(fw.res[AGX_FWRES_T2].fwva, AGX_MM_FW8_BASE);
    CHECK_EQ(fw.res[AGX_FWRES_T1].fwva, AGX_MM_FW9_BASE);
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_FW8, 0x800004000ULL, AGX_UAT_PAGE, AGX_UAT_CLASS_FWBUF_RO, 5, &va), AGX_OK);
    /* A8-MM: not at `end` (the VA a later fwinit bump would take) but in the part of FW8 no bump allocator reaches */
    CHECK_EQ(va, AGX_MM_FW8_MAP_BASE);
    CHECK(va > end);
    CHECK_EQ(agx_mm_map(&mm, AGX_MM_BAND_FW9, 0x800008000ULL, AGX_UAT_PAGE, AGX_UAT_CLASS_SHARED_RW, 5, &va), AGX_OK);
    CHECK_EQ(va, AGX_MM_FW9_MAP_BASE); /* A8-MM: likewise, not right after E4 */
    CHECK(va > fw.res[AGX_FWRES_E4].fwva + fw.res[AGX_FWRES_E4].bytes && va + AGX_UAT_PAGE <= AGX_MM_FW9_RTKIT_BASE);
    tear_down();
    fake_fw_detach(&ffw);
}

/* AU4-3 (U-15a, R-VR3-1): map_fw maps each firmware buffer with its kext class; no class (a) leaf (0x...c0b) remains. */
TEST(map_fw_maps_each_resource_with_its_kext_class) {
    struct fake_fw ffw;

    setup_mm();
    fake_os_set64(&f, GFX + AGX_OFF_ASC_GFX_RVBAR, 1);
    fake_fw_attach(&ffw, &f, ASC);
    CHECK_EQ(agx_bringup_run(&b), AGX_OK); /* AU4-4: READY (was the AU4-1 refusal of the bank-0 init block) */
    CHECK_EQ(b.fw_mapped, AGX_FWRES_COUNT);
    for (int i = 0; i < AGX_FWRES_COUNT; i++) {
        uint64_t pa = 0, leaf = 0, want = 0;
        struct agx_fwres_kext k;
        /* AU4-4: every fw buffer is a slot-2 VA, so its leaf is the bank-1 form (design round-4 A.3 table, "bank 1 form") */
        static const uint64_t top[AGX_FWRES_COUNT] = {
            [AGX_FWRES_T1] = 0x00c0000000000443ULL, [AGX_FWRES_T2] = 0x00c000000000044bULL, [AGX_FWRES_CFG] = 0x008000000000044bULL,
            [AGX_FWRES_E4] = 0x00c0000000000443ULL, [AGX_FWRES_RECORD] = 0x008000000000044bULL, [AGX_FWRES_BLOCK] = 0x008000000000044bULL,
        };

        CHECK_EQ(agx_fwinit_res_kext((enum agx_fwinit_res)i, &k), AGX_OK);
        CHECK(agx_fwcpu_va_ok(fw.res[i].fwva, fw.res[i].bytes));
        CHECK(fake_uat_walk(&uat, AGX_UAT_CTX_FW, fw.res[i].fwva, &pa, &leaf));
        CHECK_EQ(agx_uat_pte_live(pa, k.flags, true, &want), AGX_OK);
        CHECK_EQ(leaf, want);
        CHECK(leaf != agx_uat_pte_encode(pa, AGX_UAT_CLASS_FW, true));
        CHECK_EQ(leaf & ~0x3ffffffc000ULL, top[i]);
    }
    tear_down();
    fake_fw_detach(&ffw);
}

TEST(map_fw_registers_the_same_class_in_agx_mm) {
    struct fake_fw ffw;

    setup_mm();
    fake_os_set64(&f, GFX + AGX_OFF_ASC_GFX_RVBAR, 1);
    fake_fw_attach(&ffw, &f, ASC);
    CHECK_EQ(agx_bringup_run(&b), AGX_OK); /* AU4-4: was the AU4-1 refusal (AGX_EINVAL) */
    CHECK_EQ(bringup_extents(), AGX_FWRES_COUNT);
    for (int i = 0; i < AGX_FWRES_COUNT; i++) {
        struct agx_fwres_kext k;
        bool found = false;

        CHECK_EQ(agx_fwinit_res_kext((enum agx_fwinit_res)i, &k), AGX_OK);
        for (unsigned j = 0; j < mm.n; j++)
            if (mm.ext[j].owner == AGX_MM_OWNER_BRINGUP && mm.ext[j].va == fw.res[i].fwva) {
                found = true;
                CHECK_EQ((int)mm.ext[j].cls, (int)k.cls);
            }
        CHECK(found);
    }
    tear_down();
    fake_fw_detach(&ffw);
}

/* what it covers: agx_mm_register refuses a buffer whose PA the UAT would refuse, so that buffer is never recorded or mapped (the forget
 * after a failed agx_uat_map is covered by a_uat_table_alloc_failure_in_map_fw_forgets_the_failed_buffer below) */
TEST(a_fw_buffer_agx_mm_refuses_is_not_recorded_and_teardown_forgets_the_rest) {
    setup_mm();
    real_alloc = f.os.alloc_coherent;
    f.os.alloc_coherent = tainting_alloc;
    taint_countdown = 0;
    f.on_write = arm_taint_at_mmu_enable; /* the third fw buffer gets a PA the UAT refuses */
    CHECK_EQ(agx_bringup_run(&b), AGX_EINVAL);
    CHECK_EQ(b.fw_mapped, 2);
    CHECK_EQ(bringup_extents(), 2); /* the two that were mapped; the refused third is not recorded */
    /* AU4-4: T2 (range 8) sorts before T1 (range 9) */
    CHECK_EQ(mm.ext[0].va, fw.res[AGX_FWRES_T2].fwva);
    CHECK_EQ(mm.ext[1].va, fw.res[AGX_FWRES_T1].fwva);
    agx_bringup_teardown(&b);
    CHECK_EQ(mm.n, 0); /* unmapped before live, so the VA ranges are free again */
    f.os.alloc_coherent = real_alloc;
    f.on_write = NULL;
}

/* agx_mm_register succeeds, agx_uat_map then fails on a table allocation: map_fw must forget that record (agx_bringup.c, map_fw) */
static unsigned spy_n, spy_fail_from;
static void *spy_alloc(agx_os *os, size_t bytes, size_t align, uint64_t *out_pa)
{
    if (spy_fail_from && ++spy_n >= spy_fail_from)
        return NULL;
    return real_alloc(os, bytes, align, out_pa);
}
static void arm_spy_at_mmu_enable(fake_os *fo, uint64_t addr)
{
    (void)fo;
    if (addr == GFX + 0xd08000)
        spy_fail_from = 7; /* the six fw buffers are calls 1-6; the first table of the first map is call 7 */
}

TEST(a_uat_table_alloc_failure_in_map_fw_forgets_the_failed_buffer) {
    setup_mm();
    real_alloc = f.os.alloc_coherent;
    f.os.alloc_coherent = spy_alloc;
    spy_n = 0;
    spy_fail_from = 0;
    f.on_write = arm_spy_at_mmu_enable;
    CHECK_EQ(agx_bringup_run(&b), AGX_ENOMEM);
    CHECK(b.stop != NULL);
    if (b.stop)
        CHECK_STR(b.stop, "map fw buffers");
    CHECK_EQ(bringup_extents(), b.fw_mapped); /* the failed buffer's record is gone */
    agx_bringup_teardown(&b);
    CHECK_EQ(mm.n, 0);
    f.os.alloc_coherent = real_alloc;
    f.on_write = NULL;
    spy_fail_from = 0;
}

TEST(an_fw_range_agx_mm_cannot_record_stops_the_ladder_with_nothing_mapped) {
    uint64_t pa;

    setup_mm();
    /* an extent on the first fw VA: a double-booked band */
    CHECK_EQ(agx_mm_register(&mm, AGX_MM_BAND_FW9, AGX_MM_FW9_BASE, 0x800004000ULL, AGX_UAT_PAGE, AGX_UAT_CLASS_SHARED_RW, 99), AGX_OK); /* T1's VA (AU4-4) */
    CHECK_EQ(agx_bringup_run(&b), AGX_EINVAL);
    CHECK(b.stop != NULL);
    if (b.stop)
        CHECK_STR(b.stop, "map fw buffers");
    CHECK_EQ(b.fw_mapped, 0);
    CHECK(!uat.fw_live);
    CHECK(!fake_uat_walk(&uat, AGX_UAT_CTX_FW, fw.res[0].fwva, &pa, NULL)); /* nothing mapped */
    CHECK_EQ(mm.n, 1); /* only the foreign extent */
    agx_bringup_teardown(&b);
    CHECK_EQ(mm.n, 1);
}

TEST(teardown_after_live_keeps_the_fw_records_in_agx_mm) {
    setup_mm();
    agx_bringup_run(&b);
    CHECK_EQ(uat.fw_live, 1);
    CHECK_EQ(bringup_extents(), AGX_FWRES_COUNT);
    agx_bringup_teardown(&b);
    CHECK_EQ(bringup_extents(), AGX_FWRES_COUNT); /* grow-only: the buffers stay mapped, so their ranges stay taken */
    tear_down();
}

/* ---- Plan AU4-4 (U-13c): the fail-closed "shared-l2" pre-check. Nothing is written to the shared L2 page on an armed run until HWQ-A25 (2)
 * shows its contents and the maintainer allows that write (params.shl2_write_ok, set only from the registry value AgxHwqA25Shl2Write, absent by default). The rule is checked on the params right
 * after the fw-regwin pre-check, before agx_power_on, so the run writes nothing at all. */
TEST(armed_stops_at_shared_l2_before_power_on_writes_nothing) {
    static const struct { uint64_t pa; _Bool ok; } cases[] = {
        {SHL2_PA, 0},          /* the default: the maintainer has not allowed the write */
        {0, 1},                /* no shared L2 described (_DSM row absent) */
        {SHL2_PA + 0x1000, 1}, /* not 16 KiB aligned */
    };
    agx_fwinit_params p = {0};

    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        unsigned logs;

        setup();
        domains_off_and_iboot_owns_the_mmu(); /* the worst case for writes, as in armed_bring_up_without_region_17_writes_nothing_at_all */
        supply_region17();                    /* past fw-regwin, so the stop below is the shared-l2 one */
        memset(shl2_page, 0, sizeof shl2_page);
        fw.params.shl2_pa = cases[i].pa;
        fw.params.shl2_size = AGX_UAT_PAGE; /* A8-SWITCH fixture line: a well-formed _DSM row, so the stop is the PA or the flag */
        fw.params.shl2_write_ok = cases[i].ok;
        CHECK_EQ(agx_bringup_run(&b), AGX_EUNRESOLVED);
        CHECK(b.stop != NULL);
        if (b.stop)
            CHECK_STR(b.stop, "shared-l2");
        CHECK_EQ(b.stop_st, AGX_EUNRESOLVED);
        CHECK_EQ(b.reached, AGX_BS_PROBE);
        CHECK_EQ(f.nwrites, 0);       /* no PMGR write, no UAT register, no 0xd08030 */
        CHECK_EQ(map_phys_calls, 0);  /* neither iBoot's context page nor the shared L2 was mapped */
        CHECK_EQ(f.live_allocs, 0);
        CHECK_EQ(f.udelays, 0);
        CHECK(shl2_zero_except(AGX_UAT_SHL2_ENTRIES, AGX_UAT_SHL2_ENTRIES));
        CHECK_EQ(uat.fw_live, 0);
        CHECK(strstr(logbuf, "agx_bringup: stopped at shared-l2 (AGX_EUNRESOLVED") != NULL);
        CHECK(strstr(logbuf, "bring-up stopped at shared-l2: 5") != NULL);
        logs = f.nlog;
        agx_bringup_teardown(&b);
        CHECK_EQ(f.nwrites, 0);
        CHECK_EQ(map_phys_calls, 0);
        CHECK_EQ(f.nlog, logs);
    }
    /* the rule alone */
    CHECK_EQ(agx_bringup_shl2_precheck(NULL), AGX_EINVAL);
    CHECK_EQ(agx_bringup_shl2_precheck(&p), AGX_EUNRESOLVED);
    p.shl2_pa = SHL2_PA;
    p.shl2_size = AGX_UAT_PAGE; /* A8-SWITCH fixture line: the _DSM row size */
    CHECK_EQ(agx_bringup_shl2_precheck(&p), AGX_EUNRESOLVED);
    p.shl2_write_ok = 1;
    CHECK_EQ(agx_bringup_shl2_precheck(&p), AGX_OK);
    p.shl2_pa = SHL2_PA | 0x2000;
    CHECK_EQ(agx_bringup_shl2_precheck(&p), AGX_EUNRESOLVED);
    p.shl2_pa = 0;
    CHECK_EQ(agx_bringup_shl2_precheck(&p), AGX_EUNRESOLVED);
}

/* With the PA and the maintainer's flag (tests only) the pre-check passes and the ladder reaches the next existing stop (agx_asc_start: RVBAR bit 0
 * clear). map_fw has then mapped every fw buffer into slot 2: the driver's L3 pages sit in the shared-L2 entries of range 8 (index 0) and range 9
 * (index 0x60) only, each a MAP_TABLE descriptor (sptm b9f68:60 [PROVEN]), and the driver's own bank-1 root entry 2 stays 0. Teardown before live
 * puts the zeros back and unmaps the view; after live it changes nothing in the page. */
TEST(shared_l2_precheck_passes_with_pa_and_owner_flag) {
    setup();
    supply_region17();
    supply_shl2();
    CHECK_EQ(agx_bringup_run(&b), AGX_EUNRESOLVED);
    CHECK(b.stop != NULL);
    if (b.stop)
        CHECK_STR(b.stop, "agx_asc_start");
    CHECK_EQ(b.reached, AGX_BS_LIVE);
    CHECK_EQ(shl2_maps, 1);
    CHECK(uat.shl2 == shl2_page);
    CHECK_EQ(uat.shl2_pa, SHL2_PA);
    CHECK(shl2_page[0] != 0 && shl2_page[0x60] != 0);
    CHECK_EQ(shl2_page[0], agx_uat_shl2_table_desc(uat.shl2_l3_pa[0]));
    CHECK_EQ(shl2_page[0x60], agx_uat_shl2_table_desc(uat.shl2_l3_pa[0x60]));
    CHECK(shl2_zero_except(0, 0x60));
    CHECK_EQ(uat.root[1][2], 0);
    for (int i = 0; i < AGX_FWRES_COUNT; i++)
        CHECK(fake_uat_walk(&uat, AGX_UAT_CTX_FW, fw.res[i].fwva, NULL, NULL));
    CHECK(strstr(logbuf, "stopped at shared-l2") == NULL);
    /* live: teardown keeps the links */
    agx_bringup_teardown(&b);
    CHECK(shl2_page[0] != 0 && shl2_page[0x60] != 0);
    CHECK_EQ(shl2_unmaps, 0);
    /* not live (host cleanup): the driver's links go, the view is unmapped */
    tear_down();
    CHECK(shl2_zero_except(AGX_UAT_SHL2_ENTRIES, AGX_UAT_SHL2_ENTRIES));
    CHECK_EQ(shl2_unmaps, 1);
    CHECK(uat.shl2 == NULL);
}

/* ---- A8-SWITCH (final-review-4 L-3 and AU4-4 review L-2; design note A8-SWITCH (a), (a')). The two owner switches past AgxArmed are registry
 * values the glue reads at StartDevice (AgxHwqA25Shl2Write, AgxHwqA18RtkitBufFlags, absent by default, named by neither INF); the rule that turns
 * a registry read into a switch is core code. Only one value, read cleanly, turns a switch on; everything else is off. ---- */
TEST(switch_decoders_turn_on_only_for_the_one_value_of_a_clean_read) {
    static const agx_status bad_reads[] = {AGX_EIO, AGX_EINVAL, AGX_ENOMEM, AGX_EUNRESOLVED, AGX_EPOLICY};
    static const uint32_t not_one[] = {0, 2, 3, 0x10, 0x80000001u, 0xffffffffu};
    static const uint32_t not_three[] = {0, 1, 2, 7, 0xb, 0x9, 0x103, 0xffffffffu};

    CHECK_STR(AGX_SWITCH_SHL2_WRITE_NAME, "AgxHwqA25Shl2Write");
    CHECK_STR(AGX_SWITCH_RTKIT_BUF_FLAGS_NAME, "AgxHwqA18RtkitBufFlags");
    CHECK(agx_switch_shl2_write_ok(AGX_OK, 1));
    CHECK_EQ(agx_switch_rtkit_buf_flags(AGX_OK, 3), 0x3);
    for (unsigned i = 0; i < sizeof not_one / sizeof not_one[0]; i++)
        CHECK(!agx_switch_shl2_write_ok(AGX_OK, not_one[i]));
    /* 0x1 is the other candidate of HWQ-A18 addendum 6 item 3 (unk-Q3-r4): the driver has no leaf class for it, so it stays off (a code change, not a switch) */
    for (unsigned i = 0; i < sizeof not_three / sizeof not_three[0]; i++)
        CHECK_EQ(agx_switch_rtkit_buf_flags(AGX_OK, not_three[i]), 0);
    for (unsigned i = 0; i < sizeof bad_reads / sizeof bad_reads[0]; i++) {
        CHECK(!agx_switch_shl2_write_ok(bad_reads[i], 1));
        CHECK_EQ(agx_switch_rtkit_buf_flags(bad_reads[i], 3), 0);
    }
}

/* An armed run whose switches are absent (agx_os_wdm_read_dword: AGX_OK and 0) writes nothing, even with region 17 and a well-formed shared-L2
 * row supplied: it stops at shared-l2 before agx_power_on. */
TEST(armed_run_with_both_switches_absent_writes_nothing) {
    unsigned logs;

    setup();
    domains_off_and_iboot_owns_the_mmu();
    supply_region17();
    supply_shl2(); /* PA and size; its shl2_write_ok = 1 is replaced by the decoded "absent" below */
    fw.params.shl2_write_ok = agx_switch_shl2_write_ok(AGX_OK, 0);
    b.rtkit_buf_flags = agx_switch_rtkit_buf_flags(AGX_OK, 0);
    CHECK(!fw.params.shl2_write_ok);
    CHECK_EQ(b.rtkit_buf_flags, 0);
    CHECK_EQ(agx_bringup_run(&b), AGX_EUNRESOLVED);
    CHECK(b.stop != NULL);
    if (b.stop)
        CHECK_STR(b.stop, "shared-l2");
    CHECK_EQ(b.reached, AGX_BS_PROBE);
    CHECK_EQ(f.nwrites, 0);
    CHECK_EQ(map_phys_calls, 0);
    CHECK_EQ(f.live_allocs, 0);
    CHECK_EQ(f.udelays, 0);
    CHECK(shl2_zero_except(AGX_UAT_SHL2_ENTRIES, AGX_UAT_SHL2_ENTRIES));
    CHECK_EQ(rtkit.buf_flags, 0);
    CHECK(strstr(logbuf, "shl2_write_ok 0") != NULL);
    logs = f.nlog;
    agx_bringup_teardown(&b);
    CHECK_EQ(f.nwrites, 0);
    CHECK_EQ(map_phys_calls, 0);
    CHECK_EQ(f.nlog, logs);
}

/* AU4-4 review L-2: the _DSM row of the shared L2 must be 0x4000 bytes, the size the SPTM requires (design round-4 A.2, sptm bac0c:139-157
 * [PROVEN]) and the size bring-up maps; any other size stops the armed run at shared-l2 before the first write, even with the maintainer's flag. */
TEST(shared_l2_precheck_refuses_a_dsm_row_that_is_not_16_kib) {
    static const uint64_t sizes[] = {0, 0x1000, 0x3fff, 0x4001, 0x8000, 0x80000};
    agx_fwinit_params p = {.shl2_pa = SHL2_PA, .shl2_write_ok = 1};

    for (unsigned i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        setup();
        domains_off_and_iboot_owns_the_mmu();
        supply_region17();
        supply_shl2();
        fw.params.shl2_size = sizes[i];
        CHECK_EQ(agx_bringup_run(&b), AGX_EUNRESOLVED);
        CHECK(b.stop != NULL);
        if (b.stop)
            CHECK_STR(b.stop, "shared-l2");
        CHECK_EQ(b.reached, AGX_BS_PROBE);
        CHECK_EQ(f.nwrites, 0);
        CHECK_EQ(map_phys_calls, 0);
        CHECK_EQ(f.live_allocs, 0);
        CHECK(strstr(logbuf, "shl2_size 0x") != NULL);
        p.shl2_size = sizes[i];
        CHECK_EQ(agx_bringup_shl2_precheck(&p), AGX_EUNRESOLVED);
    }
    p.shl2_size = AGX_UAT_PAGE;
    CHECK_EQ(agx_bringup_shl2_precheck(&p), AGX_OK);
}

/* agx_rtkit_init zeroes struct agx_rtkit, so the RTKit class reaches it as a bring-up input that agx_bringup_run copies in right after that
 * call; the default (0) stays UNRESOLVED. The ladder runs to the agx_asc_start stop (RVBAR bit 0 clear), which is past agx_rtkit_init. */
TEST(rtkit_buf_flags_input_reaches_agx_rtkit_after_its_init) {
    static const uint32_t in[] = {0, 0x3};

    for (unsigned i = 0; i < sizeof in / sizeof in[0]; i++) {
        setup();
        supply_region17();
        supply_shl2();
        rtkit.buf_flags = 0x55; /* stale: agx_rtkit_init must clear it and the input must win */
        b.rtkit_buf_flags = in[i];
        CHECK_EQ(agx_bringup_run(&b), AGX_EUNRESOLVED);
        CHECK(b.stop != NULL);
        if (b.stop)
            CHECK_STR(b.stop, "agx_asc_start");
        CHECK_EQ(b.reached, AGX_BS_LIVE);
        CHECK_EQ(rtkit.buf_flags, in[i]);
        tear_down();
    }
}

/* S1-B: bring-up installs dev.winram_top into the UAT before agx_uat_init (core/agx_winram.h), so with
 * the bound below every coherent allocation the ladder stops at the first table allocation — before
 * any firmware buffer exists, before any map and long before ASC RUN. The only write of the run is
 * the reviewed FENDER dyn-gate enable of the power step (the domains themselves were on). */
TEST(bring_up_refuses_uat_tables_above_the_winram_top_before_any_map) {
    setup();
    supply_region17();
    supply_shl2();
    dev.winram_top = 0x1000; /* every coherent PA is above this */
    CHECK_EQ(agx_bringup_run(&b), AGX_ENOMEM);
    CHECK(b.stop != NULL);
    if (b.stop)
        CHECK_STR(b.stop, "agx_uat_init");
    CHECK_EQ(b.reached, AGX_BS_CHIP);
    CHECK(!uat.fw_live);
    CHECK_EQ(b.fw_mapped, 0);
    for (int i = 0; i < AGX_FWRES_COUNT; i++)
        CHECK(fw.res[i].va == NULL);
    CHECK_EQ(f.nwrites, 1); /* the FENDER dyn-gate enable, the reviewed power step; nothing else */
    CHECK(wrote_to(GFX + AGX_GFX_FENDER_DYN_GATE));
}

/* ---- agx_bringup_init_probe (H2-INIT): the dedicated init sequence over the H1B-MEM2 zero fixtures. The fixtures replay
 * gpu-s1-h1b-mem2/probe-1.txt (2026-11-16): TTBAT ctx0..3 all zero, the full shared-L2 page all zero, every sampled handoff
 * qword zero; H1 adds iBoot's MMU state (0xd08000 != 0, ttba 0x042fffea) and ASC CPU_CONTROL = 0. ---- */

#define TTBAT_FIXTURE_PA 0x900000000ULL /* the test label iBoot's 0xd0802c holds (PA >> 14, D:1942-1950) */
static uint64_t ttbat_page[AGX_UAT_PAGE / 8] __attribute__((aligned(0x4000)));
static unsigned probe_unmap_phys_calls;

static void *probe_map_phys(agx_os *os, uint64_t pa, size_t bytes)
{
    map_phys_calls++;
    if (pa == SHL2_PA && bytes == AGX_UAT_PAGE)
        return shl2_page;
    if (pa - HANDOFF_PA < AGX_HANDOFF_PAGE && bytes <= AGX_HANDOFF_PAGE - (pa - HANDOFF_PA))
        return (char *)handoff_page + (pa - HANDOFF_PA);
    if (pa == TTBAT_FIXTURE_PA && bytes == AGX_UAT_PAGE)
        return ttbat_page;
    return NULL;
}

static void probe_spy_unmap_phys(agx_os *os, void *va, size_t bytes)
{
    if (va == (void *)shl2_page) /* the shared-L2 view is the only unmap the hold/teardown rule is about */
        probe_unmap_phys_calls++;
}

static void setup_init_probe(void)
{
    setup(); /* chip G17S, domains on (H1), handoff described and zero */
    fake_os_set32(&f, GFX + 0xd08000, 1); /* iBoot enabled the MMU (H1) */
    fake_os_set32(&f, GFX + 0xd0802c, (uint32_t)(TTBAT_FIXTURE_PA >> 14));
    memset(ttbat_page, 0, sizeof ttbat_page); /* H1B-MEM2: ctx0..3 all zero */
    map_phys_calls = 0;
    probe_unmap_phys_calls = 0;
    b.map_phys = probe_map_phys;
    b.unmap_phys = probe_spy_unmap_phys;
    supply_shl2(); /* keeps the probe hooks (set above), supplies the params incl. the maintainer's consent flag */
}

TEST(init_probe_holds_the_state_for_el2_readback_and_teardown_restores_zero) {
    size_t n;
    const struct fake_os_write *w;

    setup_init_probe();
    CHECK_EQ(agx_bringup_init_probe(&b), AGX_OK);
    CHECK(b.stop == NULL);
    CHECK_EQ(b.stop_st, AGX_OK);
    CHECK_EQ(b.reached, AGX_BS_UAT);
    /* TTBAT: the write set is exactly the 16-byte ctx-0 record; the rest of iBoot's page is byte-for-byte the zero fixture */
    CHECK(ttbat_page[0] != 0 && ttbat_page[1] != 0);
    for (unsigned i = 2; i < AGX_UAT_PAGE / 8; i++)
        CHECK_EQ(ttbat_page[i], 0);
    CHECK(wrote_to(GFX + 0xd08030)); /* the one proven invalidate, written then read back */
    /* the hold: the bounded shared-L2 link, the handoff magic qwords and the view all stay, externally readable
     * (this is what a post-drvload EL2 `hwprobe agxmem` must witness while the driver is loaded) */
    CHECK(b.init_probe_held);
    CHECK_EQ(b.init_probe_va, AGX_FWCPU_SLOT2_BASE + ((uint64_t)0x100 << 25));
    CHECK(shl2_page[0x100] != 0); /* the linked descriptor is still there */
    CHECK_EQ(handoff_page[0], AGX_HANDOFF_MAGIC);
    CHECK_EQ(handoff_page[1], AGX_HANDOFF_MAGIC);
    for (unsigned i = 2; i < AGX_HANDOFF_PAGE / 8; i++)
        CHECK_EQ(handoff_page[i], 0);
    CHECK_EQ(probe_unmap_phys_calls, 0); /* the view stays mapped on the held path */
    CHECK(strstr(logbuf, "state held for external EL2 readback") != NULL);
    CHECK(strstr(logbuf, "shared-L2 entry 0x100 = 0x0,") == NULL); /* the probe descriptor was really linked */
    /* the ASC witness: CPU_CONTROL read before and after, never written; no ASC register at all; no RTKit, no firmware data */
    CHECK(strstr(logbuf, "agx init-probe: CPU_CONTROL before 0x0") != NULL);
    CHECK(strstr(logbuf, "agx init-probe: CPU_CONTROL after 0x0") != NULL);
    CHECK(strstr(logbuf, "no RTKit, ASC CPU_CONTROL untouched") != NULL);
    CHECK(!wrote_to(ASC + AGX_ASC_CPU_CONTROL));
    w = fake_os_writes(&f, &n);
    for (size_t i = 0; i < n; i++)
        CHECK(w[i].addr < ASC || w[i].addr >= ASC + AGX_ASC_GFX_LEN);
    CHECK(!uat.fw_live);
    CHECK(dev.rtkit == NULL);
    CHECK(!dev.asc_started);
    CHECK_EQ(chans.submission_enabled, 0);
    CHECK(fw.res[AGX_FWRES_T1].va == NULL); /* no agx_fwinit_alloc of any kind */
    /* StopDevice/unload (the caller's teardown): the probe leaf, the descriptor and the view go, the page reads back
     * all zero — the byte-identical zero state H1B-MEM2 captured */
    log_clear();
    agx_bringup_teardown(&b);
    for (unsigned i = 0; i < AGX_UAT_SHL2_ENTRIES; i++)
        CHECK_EQ(shl2_page[i], 0);
    CHECK_EQ(probe_unmap_phys_calls, 1);
    CHECK(!b.init_probe_held);
    CHECK_EQ(b.init_probe_va, 0);
    CHECK(strstr(logbuf, "agx init-probe: teardown: shared-L2 page all zero after the restore") != NULL);
}

/* StopDevice/unload after somebody else overwrote the held descriptor: the entry is not the driver's, the unlink
 * leaves it exactly as it is and the teardown witness says so factually (a not-zero answer, never a silent zero) */
TEST(init_probe_teardown_leaves_a_foreign_entry_and_logs_it_factually) {
    setup_init_probe();
    CHECK_EQ(agx_bringup_init_probe(&b), AGX_OK);
    CHECK(b.init_probe_held);
    shl2_page[0x100] = 0xdeadbeefcafef00dULL; /* a foreign store after the driver's link */
    log_clear();
    agx_bringup_teardown(&b);
    CHECK_EQ(shl2_page[0x100], 0xdeadbeefcafef00dULL); /* never changed by the cleanup */
    CHECK(strstr(logbuf, "is no longer the driver's") != NULL);   /* agx_uat_shl2_unlink_all's refusal */
    CHECK(strstr(logbuf, "not zero, left as it is") != NULL);     /* the teardown zero read-back witness */
    CHECK(strstr(logbuf, "shared-L2 page all zero after the restore") == NULL);
    CHECK(!b.init_probe_held);
    CHECK_EQ(b.init_probe_va, 0);
}

/* A foreign shared-L2 entry at the probe index refuses the link before anything is written there (the same zero-entry rule
 * the armed path keeps, HWQ-A25 addendum 2); the sequence stops at the link, so the handoff write never happens. */
TEST(init_probe_refuses_a_foreign_shared_l2_entry_before_the_link) {
    setup_init_probe();
    shl2_page[0x100] = 0xdeadbeefcafef00dULL;
    CHECK_EQ(agx_bringup_init_probe(&b), AGX_EUNRESOLVED);
    CHECK(b.stop != NULL);
    if (b.stop)
        CHECK_STR(b.stop, "init-probe map");
    CHECK_EQ(shl2_page[0x100], 0xdeadbeefcafef00dULL); /* never changed */
    CHECK_EQ(handoff_page[0], 0);                      /* the sequence stopped before the handoff step */
    CHECK_EQ(handoff_page[1], 0);
    CHECK(ttbat_page[0] != 0); /* the TTBAT record of the earlier step is written (its own zero check passed) */
    agx_bringup_teardown(&b);  /* the caller's teardown releases the view; the foreign entry still untouched */
    CHECK_EQ(shl2_page[0x100], 0xdeadbeefcafef00dULL);
}

/* No consent (shl2_write_ok 0) and an unmapped shared-L2 page (no _DSM row) both stop at the pre-write params check:
 * no register write, no mapping, no allocation. */
TEST(init_probe_refuses_without_consent_or_without_the_region_before_any_access) {
    setup_init_probe();
    fw.params.shl2_write_ok = 0;
    CHECK_EQ(agx_bringup_init_probe(&b), AGX_EUNRESOLVED);
    CHECK(b.stop != NULL);
    if (b.stop)
        CHECK_STR(b.stop, "shared-l2");
    CHECK_EQ(f.nwrites, 0);
    CHECK_EQ(map_phys_calls, 0);
    CHECK_EQ(f.live_allocs, 0);
    CHECK_EQ(f.udelays, 0);
    CHECK_EQ(ttbat_page[0], 0);
    for (unsigned i = 0; i < AGX_UAT_SHL2_ENTRIES; i++)
        CHECK_EQ(shl2_page[i], 0);

    setup_init_probe();
    fw.params.shl2_pa = 0; /* the _DSM row is absent */
    fw.params.shl2_size = 0;
    CHECK_EQ(agx_bringup_init_probe(&b), AGX_EUNRESOLVED);
    CHECK(b.stop != NULL);
    if (b.stop)
        CHECK_STR(b.stop, "shared-l2");
    CHECK_EQ(f.nwrites, 0);
    CHECK_EQ(map_phys_calls, 0);
}

/* An undescribed handoff region and a wrapping geometry both refuse at the builder before its writes; the linked shared-L2
 * state of the earlier step is still returned to zero by the caller's teardown. */
TEST(init_probe_refuses_the_handoff_step_before_its_writes_and_teardown_restores_zero) {
    setup_init_probe();
    handoff.pa = handoff.size = 0;
    CHECK_EQ(agx_bringup_init_probe(&b), AGX_EUNRESOLVED);
    CHECK(b.stop != NULL);
    if (b.stop)
        CHECK_STR(b.stop, "agx_handoff_init");
    agx_bringup_teardown(&b);
    for (unsigned i = 0; i < AGX_UAT_SHL2_ENTRIES; i++)
        CHECK_EQ(shl2_page[i], 0);

    setup_init_probe();
    handoff.pa = 0xffffffffffffc000ULL; /* pa + size wraps: agx_handoff_check AGX_EINVAL */
    CHECK_EQ(agx_bringup_init_probe(&b), AGX_EINVAL);
    CHECK(b.stop != NULL);
    if (b.stop)
        CHECK_STR(b.stop, "agx_handoff_init");
    for (unsigned i = 0; i < AGX_HANDOFF_PAGE / 8; i++)
        CHECK_EQ(handoff_page[i], 0); /* nothing was written into the region */
    agx_bringup_teardown(&b);
    for (unsigned i = 0; i < AGX_UAT_SHL2_ENTRIES; i++)
        CHECK_EQ(shl2_page[i], 0);
}

/* A nonzero ctx-0 record in iBoot's GPTBAT is a refusal on every boot, init probe included: the attach builder stops and the
 * shared-L2 link and the handoff write never happen. */
TEST(init_probe_refuses_a_nonzero_ttbat_record_on_every_boot) {
    setup_init_probe();
    ttbat_page[0] = 0x1234; /* ctx 0 reserved by somebody else */
    CHECK_EQ(agx_bringup_init_probe(&b), AGX_EUNRESOLVED);
    CHECK(b.stop != NULL);
    if (b.stop)
        CHECK_STR(b.stop, "agx_uat_program");
    CHECK_EQ(ttbat_page[0], 0x1234);
    for (unsigned i = 0; i < AGX_UAT_SHL2_ENTRIES; i++)
        CHECK_EQ(shl2_page[i], 0);
    for (unsigned i = 0; i < AGX_HANDOFF_PAGE / 8; i++)
        CHECK_EQ(handoff_page[i], 0);
}

/* CPU_CONTROL must be 0 before anything is written (H1: the ASC is resident, not running); a nonzero value is a stop with
 * no write, no mapping and no delay at all. */
TEST(init_probe_stops_before_any_write_when_cpu_control_is_not_zero) {
    setup_init_probe();
    fake_os_set32(&f, ASC + AGX_ASC_CPU_CONTROL, 0x10);
    CHECK_EQ(agx_bringup_init_probe(&b), AGX_EPOLICY);
    CHECK(b.stop != NULL);
    if (b.stop)
        CHECK_STR(b.stop, "cpu-control-before");
    CHECK(strstr(logbuf, "CPU_CONTROL before 0x10") != NULL);
    CHECK_EQ(f.nwrites, 0);
    CHECK_EQ(map_phys_calls, 0);
    CHECK_EQ(f.live_allocs, 0);
    CHECK_EQ(f.udelays, 0);
    CHECK_EQ(ttbat_page[0], 0);
}

/* ---- H2-INIT6 P-LOG: the log-mirror PA publication on both ladders. The mirror is a bringup INPUT (the WDM glue
 * arms it in StartDevice); a run with b.logbuf NULL never publishes, a run with one writes the PA at handoff+0x10
 * right after the two magic qwords, and a publish failure is factual, never a ladder stop. ---- */

#define LOGM_PA 0x84000000ULL /* a Windows-owned-RAM PA the fake's coherent range also accepts */
static uint8_t logm_page[AGX_LOGBUF_PAGE] __attribute__((aligned(0x4000)));
static struct agx_logbuf logm;

static void supply_logbuf(void)
{
    agx_logbuf_init(&logm, logm_page, LOGM_PA);
    b.logbuf = &logm;
}

TEST(bring_up_publishes_the_log_pa_at_the_handoff_tail_slot_when_a_mirror_is_armed) {
    setup();
    supply_region17();
    supply_shl2();
    supply_logbuf();
    CHECK_EQ(agx_bringup_run(&b), AGX_EUNRESOLVED); /* the fixture's RVBAR bit 0 is clear, as in the sibling test */
    CHECK_EQ(b.reached, AGX_BS_LIVE);
    CHECK_EQ(handoff_page[0], AGX_HANDOFF_MAGIC);
    CHECK_EQ(handoff_page[1], AGX_HANDOFF_MAGIC);
    /* the armed ladder starts the firmware, which owns the head of the page: the PA goes to the tail slot (+0x3ff8), +0x10 stays 0 */
    CHECK_EQ(handoff_page[AGX_HANDOFF_OFF_LOGBUF_LIVE / 8], LOGM_PA);
    for (unsigned i = 2; i < AGX_HANDOFF_PAGE / 8 - 1; i++)
        CHECK_EQ(handoff_page[i], 0);
    CHECK(strstr(logbuf, "log PA 0x84000000 published at +0x3ff8") != NULL);
    tear_down();
}

TEST(the_log_pa_publish_failure_is_not_a_ladder_stop) {
    setup();
    supply_region17();
    supply_shl2();
    supply_logbuf();
    handoff_page[AGX_HANDOFF_OFF_LOGBUF_LIVE / 8] = 0x1234; /* the slot reserved by somebody else: publish refuses, the ladder continues */
    CHECK_EQ(agx_bringup_run(&b), AGX_EUNRESOLVED);
    CHECK_EQ(b.reached, AGX_BS_LIVE);
    CHECK_EQ(handoff_page[AGX_HANDOFF_OFF_LOGBUF_LIVE / 8], 0x1234); /* the foreign value was not overwritten */
    CHECK(strstr(logbuf, "log PA publish") != NULL);
    CHECK(strstr(logbuf, "stays unpublished") != NULL);
    tear_down();
}

TEST(init_probe_publishes_the_log_pa_at_handoff_0x10_and_holds_it) {
    setup_init_probe();
    supply_logbuf();
    CHECK_EQ(agx_bringup_init_probe(&b), AGX_OK);
    CHECK(b.init_probe_held);
    CHECK_EQ(handoff_page[0], AGX_HANDOFF_MAGIC);
    CHECK_EQ(handoff_page[1], AGX_HANDOFF_MAGIC);
    CHECK_EQ(handoff_page[2], LOGM_PA); /* externally readable while the driver stays loaded (hwprobe agxlog) */
    for (unsigned i = 3; i < AGX_HANDOFF_PAGE / 8; i++)
        CHECK_EQ(handoff_page[i], 0);
    CHECK(strstr(logbuf, "log PA 0x84000000 published at +0x10") != NULL);
    CHECK(strstr(logbuf, "state held for external EL2 readback") != NULL);
    agx_bringup_teardown(&b); /* the probe's cleanup contract is the shared-L2 zero restore only */
    CHECK(!b.init_probe_held);
}

TEST(init_probe_without_a_mirror_leaves_0x10_zero) {
    setup_init_probe(); /* b.logbuf NULL: the WDM glue found no page */
    CHECK_EQ(agx_bringup_init_probe(&b), AGX_OK);
    CHECK(b.init_probe_held);
    CHECK_EQ(handoff_page[2], 0);
    agx_bringup_teardown(&b);
}

/* ---- Milestone 1 (gpu-real): the register-window step. A caller that supplies regwin_fwva gets region 17 filled and the window mapped as
 * FW_MMIO in slot 2 before the init data is written; without the input the old fw-regwin stop is unchanged (tests above). ---- */
TEST(armed_bring_up_with_a_regwin_fwva_fills_region_17_maps_the_window_and_reaches_ready) {
    struct fake_fw ffw;
    uint64_t pa = 0, leaf = 0;
    const uint8_t *blk;
    unsigned o = AGX_FWINIT_BLK0_REGION_TABLE + AGX_FWINIT_BLK0_REGION_STRIDE * AGX_FWINIT_BLK0_REGWIN;

    setup();
    supply_shl2();
    b.regwin_fwva = AGX_MM_REGWIN_BASE; /* no supply_region17(): the ladder builds it */
    fake_os_set64(&f, GFX + AGX_OFF_ASC_GFX_RVBAR, 1);
    fake_fw_attach(&ffw, &f, ASC);
    CHECK_EQ(agx_bringup_run(&b), AGX_OK);
    CHECK_EQ(b.reached, AGX_BS_READY);
    CHECK(b.regwin_mapped);
    /* the region-table entry the firmware reads: base PA, fwva, count*length, length, aux, flags */
    blk = (const uint8_t *)fw.res[AGX_FWRES_T1].va + fw.t1_off[0];
    CHECK_EQ(qw(blk, o + 0x00), GFX);
    CHECK_EQ(qw(blk, o + 0x08), AGX_MM_REGWIN_BASE);
    CHECK_EQ(qw(blk, o + 0x10), 0x0002150000021500ULL);
    CHECK_EQ(qw(blk, o + 0x18), 0);
    CHECK_EQ(qw(blk, o + 0x20) & 0xffffffffu, 2);
    /* every page of the window walks to the GPU window, first and last */
    CHECK(fake_uat_walk(&uat, AGX_UAT_CTX_FW, AGX_MM_REGWIN_BASE, &pa, &leaf));
    CHECK_EQ(pa, GFX);
    CHECK(fake_uat_walk(&uat, AGX_UAT_CTX_FW, AGX_MM_REGWIN_BASE + AGX_BRINGUP_REGWIN_MAP_BYTES - AGX_UAT_PAGE, &pa, NULL));
    CHECK_EQ(pa, GFX + AGX_BRINGUP_REGWIN_MAP_BYTES - AGX_UAT_PAGE);
    CHECK(!fake_uat_walk(&uat, AGX_UAT_CTX_FW, AGX_MM_REGWIN_BASE + AGX_BRINGUP_REGWIN_MAP_BYTES, NULL, NULL));
    {
        uint64_t want = 0;

        CHECK_EQ(agx_uat_pte_live(GFX, agx_uat_slot2_flags(AGX_UAT_CLASS_FW_MMIO), true, &want), AGX_OK);
        CHECK_EQ(leaf, want);
    }
    CHECK(strstr(logbuf, "fw register window va 0xfffffc2180000000") != NULL);
    tear_down();
    CHECK(!b.regwin_mapped);
    fake_fw_detach(&ffw);
}

TEST(a_regwin_fwva_outside_gart_record_10_stops_before_any_write) {
    static const uint64_t bad[] = {
        AGX_MM_REGWIN_BASE + 0x1000,                                                 /* not 16 KiB aligned */
        AGX_MM_REGWIN_BASE - AGX_UAT_PAGE,                                           /* below the record */
        AGX_MM_REGWIN_BASE + AGX_MM_REGWIN_SIZE - AGX_BRINGUP_REGWIN_MAP_BYTES + AGX_UAT_PAGE, /* the window would run past it */
        0x1000000000ULL,                                                             /* not a slot-2 VA at all */
    };

    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        setup();
        supply_shl2();
        b.regwin_fwva = bad[i];
        CHECK_EQ(agx_bringup_run(&b), AGX_EINVAL);
        CHECK_STR(b.stop, "fw-regwin input");
        CHECK_EQ(b.reached, AGX_BS_PROBE);
        CHECK_EQ(f.nwrites, 0);
        CHECK_EQ(f.live_allocs, 0);
        CHECK(!fw.params.regions[AGX_FWINIT_BLK0_REGWIN].present);
        tear_down();
    }
}

TEST(a_regwin_fwva_that_disagrees_with_a_caller_filled_region_17_stops_before_any_write) {
    setup();
    supply_shl2();
    supply_region17(); /* fwva 0xf80000000 in the table */
    b.regwin_fwva = AGX_MM_REGWIN_BASE;
    CHECK_EQ(agx_bringup_run(&b), AGX_EINVAL);
    CHECK_STR(b.stop, "fw-regwin input");
    CHECK_EQ(f.nwrites, 0);
    CHECK_EQ(f.live_allocs, 0);
    tear_down();
}

TEST(pio_regions_fills_and_maps_every_sized_pio_region_and_the_firmware_still_reaches_ready) {
    struct fake_fw ffw;
    uint64_t pa = 0;
    const uint8_t *blk;
    const agx_fwinit_region *r1f = &fw.params.regions[0x1f], *r32 = &fw.params.regions[0x32];
    unsigned o = AGX_FWINIT_BLK0_REGION_TABLE + AGX_FWINIT_BLK0_REGION_STRIDE * 0x1f;

    setup();
    supply_shl2();
    b.regwin_fwva = AGX_MM_REGWIN_BASE;
    b.pio_regions = 1;
    fake_os_set64(&f, GFX + AGX_OFF_ASC_GFX_RVBAR, 1);
    fake_fw_attach(&ffw, &f, ASC);
    CHECK_EQ(agx_bringup_run(&b), AGX_OK);
    CHECK(r1f->present);
    CHECK_EQ(r1f->base, GFX + 0xd04000);
    CHECK_EQ(r1f->length, 0x8000);
    CHECK_EQ(r1f->fwva, AGX_MM_REGWIN_BASE + AGX_BRINGUP_PIO_VA_OFF + 0x4000); /* the second sized row: region 0x35 (one page) comes first */
    CHECK(fake_uat_walk(&uat, AGX_UAT_CTX_FW, r1f->fwva + 0x4000, &pa, NULL));
    CHECK_EQ(pa, GFX + 0xd08000);
    /* a region that does not start on a page (SAPT 0xd24000 is aligned; 0xd4c000 too): offsets inside the page are kept */
    CHECK(r32->present);
    CHECK(fake_uat_walk(&uat, AGX_UAT_CTX_FW, r32->fwva, &pa, NULL));
    CHECK_EQ(pa, GFX + 0xd24000);
    CHECK(!fw.params.regions[0x14].present); /* unused rows stay absent */
    CHECK(fw.params.regions[0x35].present); /* G + 0x23d00, 0x200 (gpu-real-recover-18) */
    CHECK_EQ(fw.params.regions[0x35].fwva, AGX_MM_REGWIN_BASE + AGX_BRINGUP_PIO_VA_OFF + 0x3d00);
    blk = (const uint8_t *)fw.res[AGX_FWRES_T1].va + fw.t1_off[0];
    CHECK_EQ(qw(blk, o + 0x00), GFX + 0xd04000);
    CHECK_EQ(qw(blk, o + 0x08), r1f->fwva);
    CHECK(b.pio_mapped_bytes >= 0x8000 + 0x4000 * 3 + 0x10000 + 0x20000);
    tear_down();
    CHECK_EQ(b.pio_mapped_bytes, 0);
    fake_fw_detach(&ffw);
}

TEST(without_pio_regions_only_entry_17_is_present) {
    struct fake_fw ffw;

    setup();
    supply_shl2();
    b.regwin_fwva = AGX_MM_REGWIN_BASE;
    fake_os_set64(&f, GFX + AGX_OFF_ASC_GFX_RVBAR, 1);
    fake_fw_attach(&ffw, &f, ASC);
    CHECK_EQ(agx_bringup_run(&b), AGX_OK);
    for (unsigned i = 0; i < AGX_FWINIT_BLK0_REGIONS; i++)
        CHECK_EQ(fw.params.regions[i].present, i == AGX_FWINIT_BLK0_REGWIN);
    tear_down();
    fake_fw_detach(&ffw);
}

TEST(the_3514_60_image_gets_the_block_constants_past_0x2720_four_bytes_further) {
    struct fake_fw ffw;
    const uint8_t *blk;
    uint32_t v;

    CHECK_EQ(agx_fwinit_blk0_off(0, 0x27e8), 0x27e8);
    CHECK_EQ(agx_fwinit_blk0_off(AGX_INIT_MAGIC_3514_60, 0x27e8), 0x27ec);
    CHECK_EQ(agx_fwinit_blk0_off(AGX_INIT_MAGIC_3514_60, 0x2720), 0x2724);
    CHECK_EQ(agx_fwinit_blk0_off(AGX_INIT_MAGIC_3514_60, 0x271c), 0x271c);
    for (unsigned pass = 0; pass < 2; pass++) {
        setup();
        supply_shl2();
        b.regwin_fwva = AGX_MM_REGWIN_BASE;
        fw.params.init_magic = pass ? AGX_INIT_MAGIC_3514_60 : 0;
        fake_os_set64(&f, GFX + AGX_OFF_ASC_GFX_RVBAR, 1);
        fake_fw_attach(&ffw, &f, ASC);
        CHECK_EQ(agx_bringup_run(&b), AGX_OK);
        blk = (const uint8_t *)fw.res[AGX_FWRES_T1].va + fw.t1_off[0];
        memcpy(&v, blk + (pass ? 0x27ec : 0x27e8), 4);
        CHECK_EQ(v, 1);                                   /* row 2.7x: the firmware's "1" */
        CHECK_EQ(qw(blk, pass ? 0x281c : 0x2818), 1);     /* row 2.80 */
        memcpy(&v, blk + (pass ? 0x27e8 : 0x27ec), 4);
        CHECK_EQ(v, 0);                                   /* and nothing at the other build's offset */
        memcpy(&v, blk + 0x2720, 4);
        CHECK_EQ(v, 0);                                   /* the new forced-idle timeout stays off */
        tear_down();
        fake_fw_detach(&ffw);
    }
}

TEST(fw1_absent_writes_the_no_wait_words_and_the_default_keeps_the_macos_values) {
    for (unsigned pass = 0; pass < 2; pass++) {
        struct fake_fw ffw;
        const uint8_t *e780, *c;
        uint32_t v;

        setup();
        supply_shl2();
        b.regwin_fwva = AGX_MM_REGWIN_BASE;
        fw.params.fw1_absent = pass;
        fake_os_set64(&f, GFX + AGX_OFF_ASC_GFX_RVBAR, 1);
        fake_fw_attach(&ffw, &f, ASC);
        CHECK_EQ(agx_bringup_run(&b), AGX_OK);
        e780 = (const uint8_t *)fw.res[AGX_FWRES_T2].va + fw.t2_off[AGX_FWINIT_T2_780];
        c = fw.res[AGX_FWRES_CFG].va;
        memcpy(&v, e780 + 0x774, 4);
        CHECK_EQ(v, pass ? 0 : 1);
        memcpy(&v, c + 0x38, 4);
        CHECK_EQ(v, pass ? 1 : 0);
        tear_down();
        fake_fw_detach(&ffw);
    }
}

/* ---- G2 (GFX1 bring-up): b.fw1 boots the role-1 firmware on gfx1-asc next to role 0. Two scripted firmwares (fake_fw_attach2); the
 * order macOS keeps (kext): no 0x89 before the second ready word, then exactly one to each role, role 0 first. ---- */
#define ASC1 (GFX + AGX_OFF_ASC_GFX1)
static struct agx_fw1 fw1;

static void setup_fw1(struct fake_fw *f0, struct fake_fw *f1)
{
    setup();
    supply_shl2();
    b.regwin_fwva = AGX_MM_REGWIN_BASE;
    b.pio_regions = 1;
    memset(&fw1, 0, sizeof fw1);
    b.fw1 = &fw1;
    fw.params.init_magic = AGX_INIT_MAGIC_3514_60;
    fake_os_set64(&f, GFX + AGX_OFF_ASC_GFX_RVBAR, 1);
    fake_os_set64(&f, GFX + AGX_OFF_ASC_GFX1_REG1, 0x0000010001078001ULL);
    fake_fw_attach(f0, &f, ASC);
    fake_fw_attach2(f1, &f, ASC1);
    f0->uat = &uat;
    f1->uat = &uat;
}

static void end_fw1(struct fake_fw *f0, struct fake_fw *f1)
{
    tear_down();
    fake_fw_detach(f1);
    fake_fw_detach(f0);
    b.fw1 = NULL;
}

TEST(two_firmwares_reach_ready_and_each_gets_one_ack_only_after_the_second_ready_word) {
    struct fake_fw f0, f1;

    setup_fw1(&f0, &f1);
    CHECK_EQ(agx_bringup_run(&b), AGX_OK);
    CHECK(b.stop == NULL);
    CHECK_EQ(b.reached, AGX_BS_READY);
    CHECK(rtkit.gfx_ready);
    CHECK(fw1.rtkit.gfx_ready);
    CHECK_EQ(rtkit.rx_owner, AGX_RX_DPC);
    CHECK_EQ(fw1.rtkit.rx_owner, AGX_RX_DPC);
    CHECK(fw1.stage);
    CHECK(fw1.dev.asc_started);
    CHECK_EQ(fw1.dev.asc_base, ASC1);
    CHECK_EQ(fw1.rvbar, 0x0000010001078001ULL);
    CHECK_EQ(f0.stage, 3);
    CHECK_EQ(f1.stage, 3);
    CHECK_EQ(f0.protocol_errors + f1.protocol_errors, 0);
    CHECK_EQ(f0.acks, 1);
    CHECK_EQ(f1.acks, 1);
    CHECK(f0.ready_pop_seq != 0 && f1.ready_pop_seq != 0);
    CHECK(f0.ready_pop_seq < f1.ready_pop_seq);
    CHECK(f0.ack_seq > f1.ready_pop_seq); /* no 0x89 before the second ready word */
    CHECK(f1.ack_seq > f0.ack_seq);       /* role 0 first, then role 1 */
    CHECK_EQ(agx_fwcpu_init_va(f0.init_va), agx_fwinit_block_gpu_va(&fw));
    CHECK_EQ(agx_fwcpu_init_va(f1.init_va), agx_fwinit_block1_gpu_va(&fw));
    CHECK(agx_fwinit_block1_gpu_va(&fw) != 0);
    CHECK(fw.params.fw1_present);
    CHECK(strstr(logbuf, "agx: gfx ready roles 0 and 1, ack sent to both") != NULL);
    CHECK(strstr(logbuf, "agx gfx1: rvbar 0x10001078001") != NULL);
    end_fw1(&f0, &f1);
}

TEST(the_role1_firmware_reads_its_init_block_and_state_block_through_the_uat) {
    struct fake_fw f0, f1;
    const uint64_t *q;
    const uint8_t *sb1, *blk, *r1, *e730;
    uint64_t pa;

    setup_fw1(&f0, &f1);
    CHECK_EQ(agx_bringup_run(&b), AGX_OK);
    CHECK(fake_uat_walk(&uat, AGX_UAT_CTX_FW, agx_fwcpu_init_va(f1.init_va), &pa, NULL));
    q = fake_os_pa_to_va(&f, pa, AGX_INIT_QWORDS * 8);
    CHECK(q != NULL);
    CHECK_EQ(q[AGX_INIT_Q_MAGIC], AGX_INIT_MAGIC_3514_60);
    CHECK_EQ(q[AGX_INIT_Q_HOSTMAP_ROLE], 0x100000001ULL);
    CHECK_EQ(q[AGX_INIT_Q_SHARED_STATE], fw.res[AGX_FWRES_T1].fwva + fw.t1_off[AGX_FWINIT_T1_STATE_ROLE1]);
    CHECK_EQ(q[AGX_INIT_Q_REGION_E730], 0);
    CHECK(fake_uat_walk(&uat, AGX_UAT_CTX_FW, q[AGX_INIT_Q_SHARED_STATE], NULL, NULL));
    CHECK(fake_uat_walk(&uat, AGX_UAT_CTX_FW, q[AGX_INIT_Q_REGION_780], NULL, NULL));
    CHECK(fake_uat_walk(&uat, AGX_UAT_CTX_FW, q[AGX_INIT_Q_REGION_A8], NULL, NULL));
    sb1 = (const uint8_t *)fw.res[AGX_FWRES_T1].va + fw.t1_off[AGX_FWINIT_T1_STATE_ROLE1];
    CHECK_EQ(qw(sb1, 0), fw.res[AGX_FWRES_T1].fwva + fw.t1_off[0]);
    CHECK_EQ(qw(sb1, AGX_CHAN_RINGTAB_CONSUMER_PTR), fw.res[AGX_FWRES_T2].fwva + fw.t2_off[AGX_CHAN_T2_DEVCTL_HDR_ROLE1]);
    CHECK_EQ(qw(sb1, AGX_CHAN_RINGTAB_TAIL_PTR), fw.res[AGX_FWRES_T2].fwva + fw.t2_off[AGX_CHAN_T2_DEVCTL_HDR_ROLE1] + 0x20);
    CHECK_EQ(qw(sb1, AGX_CHAN_RINGTAB_EVENT_HDR), fw.res[AGX_FWRES_T2].fwva + fw.t2_off[AGX_CHAN_T2_EVENT_HDR_ROLE1]);
    CHECK_EQ(qw(sb1, AGX_FWINIT_BLK1_HW), fw.res[AGX_FWRES_T1].fwva + fw.t1_off[AGX_FWINIT_T1_HW]);
    CHECK(fake_uat_walk(&uat, AGX_UAT_CTX_FW, qw(sb1, AGX_FWINIT_BLK1_HW), NULL, NULL));
    /* the cross-link words, macOS values */
    r1 = (const uint8_t *)fw.res[AGX_FWRES_T2].va + fw.t2_off[AGX_FWINIT_T2_780];
    e730 = (const uint8_t *)fw.res[AGX_FWRES_T2].va + fw.t2_off[AGX_FWINIT_T2_E730];
    CHECK_EQ(qw(e730, 0xe720), fw.res[AGX_FWRES_T2].fwva + fw.t2_off[AGX_FWINIT_T2_780] + 0x784);
    CHECK_EQ(r1[0x784], 1);
    /* the region-table entries GFX1 needs, filled and mapped (instance j at fwva + j * length) */
    blk = (const uint8_t *)fw.res[AGX_FWRES_T1].va + fw.t1_off[0];
    for (unsigned i = 0; i < AGX_FW1_REGIONS; i++) {
        const agx_fw1_region *p = &agx_fw1_regions[i];
        const agx_fwinit_region *r = &fw.params.regions[p->type];
        unsigned o = AGX_FWINIT_BLK0_REGION_TABLE + AGX_FWINIT_BLK0_REGION_STRIDE * p->type;

        CHECK(r->present);
        CHECK_EQ(qw(blk, o + 0x08), r->fwva);
        CHECK_EQ((uint32_t)qw(blk, o + 0x10), p->n * p->length);
        for (unsigned j = 0; j < p->n; j++) {
            CHECK(fake_uat_walk(&uat, AGX_UAT_CTX_FW, r->fwva + (uint64_t)j * p->length, &pa, NULL));
            CHECK_EQ(pa, ((p->gpu_rel ? GFX : 0) + p->base[j]) & ~0x3fffULL); /* the walk answers the page; 46 and 58 start at +0x3800 */
            CHECK_EQ(r->fwva & 0x3fff, p->base[0] & 0x3fff);
        }
    }
    CHECK(fw.params.regions[0x1f].present); /* the PIO rows as before */
    end_fw1(&f0, &f1);
}

TEST(a_gfx1_that_never_says_ready_stops_in_the_role1_stage_with_no_ack_to_either) {
    struct fake_fw f0, f1;

    setup_fw1(&f0, &f1);
    f1.no_ready = 1;
    CHECK_EQ(agx_bringup_run(&b), AGX_ETIMEDOUT);
    CHECK_STR(b.stop, "gfx1 agx_rtkit_gfx_wait_ready");
    CHECK_EQ(b.reached, AGX_BS_RTKIT);
    CHECK(fw1.stage);
    CHECK_EQ(f1.init_words, 1);
    CHECK_EQ(f0.acks, 0);
    CHECK_EQ(f1.acks, 0);
    CHECK(!rtkit.gfx_ready && rtkit.ready_seen);
    CHECK(!chans.submission_enabled);
    end_fw1(&f0, &f1);
}

TEST(a_gfx1_without_rvbar_bit_0_stops_at_gfx1_asc_start_with_no_run_written) {
    struct fake_fw f0, f1;

    setup_fw1(&f0, &f1);
    fake_os_set64(&f, GFX + AGX_OFF_ASC_GFX1_REG1, 0);
    CHECK_EQ(agx_bringup_run(&b), AGX_EUNRESOLVED);
    CHECK_STR(b.stop, "gfx1 agx_asc_start");
    CHECK(!wrote_to(ASC1 + AGX_ASC_CPU_CONTROL));
    CHECK_EQ(f0.acks, 0);
    CHECK(strstr(logbuf, "agx: fw-not-loaded rvbar=0x0") != NULL);
    end_fw1(&f0, &f1);
}

TEST(without_fw1_nothing_reaches_gfx1_asc_and_the_one_firmware_words_are_kept) {
    struct fake_fw f0;
    size_t n;
    const struct fake_os_write *w;

    setup();
    supply_shl2();
    b.regwin_fwva = AGX_MM_REGWIN_BASE;
    b.pio_regions = 1;
    fake_os_set64(&f, GFX + AGX_OFF_ASC_GFX_RVBAR, 1);
    fake_fw_attach(&f0, &f, ASC);
    CHECK_EQ(agx_bringup_run(&b), AGX_OK);
    CHECK(!fw.params.fw1_present);
    CHECK(fw.block1.va == NULL);
    CHECK_EQ(f0.nsent, 7);
    CHECK_EQ(f0.acks, 1);
    CHECK(!fw.params.regions[0].present && !fw.params.regions[20].present && !fw.params.regions[24].present);
    w = fake_os_writes(&f, &n);
    for (size_t i = 0; i < n; i++)
        CHECK(w[i].addr < ASC1 || w[i].addr >= ASC1 + AGX_ASC_GFX1_LEN);
    CHECK(strstr(logbuf, "agx: gfx ready role 0 ack sent") != NULL);
    CHECK(strstr(logbuf, "ack deferred") == NULL);
    tear_down();
    fake_fw_detach(&f0);
}

TEST(after_two_firmware_ready_a_role0_devctl_round_trip_and_both_polls_work) {
    struct fake_fw f0, f1;
    struct agx_submit sub = {0};
    uint64_t fence = 0;
    uint32_t ev = 0;

    setup_fw1(&f0, &f1);
    CHECK_EQ(agx_bringup_run(&b), AGX_OK);
    CHECK_EQ(agx_submit_devctl(&dev, &sub, AGX_DC_QUERY_SFE_THM_COUNT, NULL, &fence), AGX_OK);
    CHECK_EQ(agx_submit_wait(&dev, &sub, AGX_SUBMIT_DEVCTL_TIMEOUT_US), AGX_OK);
    CHECK_EQ(f0.devctl_kicks, 1);
    CHECK_EQ(f1.devctl_kicks, 0);
    CHECK_EQ(f0.ring_errors, 0);
    CHECK_EQ(agx_rtkit_poll(&fw1.dev, &ev), AGX_OK);
    CHECK_EQ(agx_rtkit_poll(&dev, &ev), AGX_OK);
    end_fw1(&f0, &f1);
}
