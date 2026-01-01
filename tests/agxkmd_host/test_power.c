// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "agx_test.h"
#include "fake_os.h"
#include "agx_fwinit.h"
#include "agx_power.h"
#include "agx_regs.h"

#define GFX 0x100000000ULL
/* the three PS words*/
#define PS_GPX (GFX + AGX_PMGR_PS_OFF_GPX)
#define PS_AFR (GFX + AGX_PMGR_PS_OFF_AFR)
#define PS_A   (GFX + AGX_PMGR_PS_OFF_GFX) /* the GFX word, also the one halWaitForFenderPowerGate polls */
#define PS_B   (GFX + 0xe80118ULL)         /* a made-up second PS word, only for the two-entry table tests */

static fake_os f;
static agx_dev dev;

static void setup(void)
{
    fake_os_init(&f);
    dev = (agx_dev){.os = &f.os, .gfx_base = GFX};
}

static bool is_ps(uint64_t addr) { return addr == PS_GPX || addr == PS_AFR || addr == PS_A || addr == PS_B; }

/* the actual level (bits 7:4) takes the target (bits 3:0) at once, for the words the tests watch */
static void actual_follows_target(fake_os *fo, uint64_t addr)
{
    if (is_ps(addr)) {
        uint32_t v = fake_os_get32(fo, addr);
        fake_os_set32(fo, addr, (v & ~AGX_PMGR_PS_ACTUAL_MASK) | (v & AGX_PMGR_PS_TARGET_MASK) << AGX_PMGR_PS_ACTUAL_SHIFT);
    }
}

/* the actual level of the GFX word follows its target on the third read after the first write; the other words at once */
static unsigned polls;
static void gfx_arrives_on_third_poll(fake_os *fo, uint64_t addr)
{
    if (addr == PS_A) {
        if (fo->nwrites > 0 && ++polls == 3)
            actual_follows_target(fo, addr);
    } else {
        actual_follows_target(fo, addr);
    }
}

static void actual_never_arrives(fake_os *fo, uint64_t addr) {}

static const struct fake_os_write *write_at(size_t i)
{
    size_t n;
    const struct fake_os_write *w = fake_os_writes(&f, &n);

    return i < n ? &w[i] : NULL;
}

static bool wrote_to(uint64_t addr)
{
    for (size_t i = 0; i < f.nwrites; i++)
        if (write_at(i)->addr == addr)
            return true;
    return false;
}

static const agx_pmgr_domain *gfx_domain(void) { return &agx_pmgr_gfx_domains[2]; }

/* ---- K-24 closed : the sgx clock + power gate step ---- */

#define DYN (GFX + AGX_GFX_FENDER_DYN_GATE)
#define PLACEHOLDER_PS 0x280600000ULL /* ps_ref 0 of devices 616/615 decodes here: MCPU0_0's word, never a GPU register (26.1) */

/* every register access in order, with the udelay count at that moment: the sequence is what the "no GPU window access before the toggle"
 * test reads. The behaviour hook runs on reads after the access is noted. */
struct acc { uint64_t addr; bool wr; unsigned udelays; };
static struct acc acc[64];
static size_t nacc;
static void (*behaviour)(fake_os *fo, uint64_t addr);

static void note(fake_os *fo, uint64_t addr, bool wr)
{
    if (nacc < sizeof acc / sizeof acc[0])
        acc[nacc++] = (struct acc){addr, wr, fo->udelays};
}
static void rec_read(fake_os *fo, uint64_t addr)
{
    note(fo, addr, false);
    if (behaviour)
        behaviour(fo, addr);
}
static void rec_write(fake_os *fo, uint64_t addr) { note(fo, addr, true); }

static void record_accesses(void (*b)(fake_os *, uint64_t))
{
    nacc = 0;
    behaviour = b;
    f.on_read = rec_read;
    f.on_write = rec_write;
}

static bool is_ps_word(uint64_t a) { return a == PS_GPX || a == PS_AFR || a == PS_A; }

/* the cold start: GPX and AFR arrive at once, GFX needs two 10 us poll delays after its write */
static void cold_gfx_after_two_polls(fake_os *fo, uint64_t addr)
{
    if (addr == PS_A) {
        if (fo->nwrites >= 3 && fo->udelays >= 2)
            actual_follows_target(fo, addr);
    } else {
        actual_follows_target(fo, addr);
    }
}

static void iboot_left_domains_on(void)
{
    fake_os_set32(&f, PS_GPX, 0xff);
    fake_os_set32(&f, PS_AFR, 0x000400ff); /* iBoot's 0x4000f write reads back like this */
    fake_os_set32(&f, PS_A, 0x000400ff);
}

/* 26.3 and the task: no register of the GPU windows other than the three PS words is touched before the toggle has run, and nothing is
 * ever accessed outside the GPU window (in particular not the 0x280600000 placeholder). The first non-PS access is the dynamic-gating
 * read of step B.3 and by then every delay of the sequence, the toggle's last, has happened. */
static void check_nothing_but_ps_words_before_the_toggle_delay(void)
{
    size_t first = 0;

    for (size_t i = 0; i < nacc; i++) {
        CHECK(acc[i].addr >= GFX && acc[i].addr < GFX + AGX_GFX_WIN_LEN);
        CHECK(acc[i].addr != PLACEHOLDER_PS);
    }
    while (first < nacc && is_ps_word(acc[first].addr))
        first++;
    CHECK(first >= 4); /* at least the three domain reads and the toggle's GFX read */
    CHECK(first < nacc);
    CHECK_EQ(acc[first].addr, DYN);
    CHECK(!acc[first].wr);
    CHECK_EQ(acc[first].udelays, f.udelays); /* the toggle's delay (the last one) had run before the first GPU-window access */
    for (size_t i = first; i < nacc; i++)
        CHECK_EQ(acc[i].addr, DYN);
}

/* iBoot left the island on: the toggle's clock-gate call is the _setPSLevel early-return, the power-gate call a query. Zero writes, one delay. */
TEST(sgx_toggle_on_with_gfx_already_on_writes_nothing_and_delays_ten_us_once) {
    setup();
    fake_os_set32(&f, PS_A, 0x000400ff);
    record_accesses(NULL);

    CHECK_EQ(agx_power_sgx_toggle(&dev, true), AGX_OK);
    CHECK_EQ(f.nwrites, 0);
    CHECK_EQ(f.udelays, 1);
    CHECK_EQ(f.udelay_us, 10);
    CHECK_EQ(nacc, 1); /* the one nibble read of the GFX word, nothing else */
    if (nacc >= 1)
        CHECK_EQ(acc[0].addr, PS_A);
}

/* the GFX word's actual nibble is not 0xf: it is rewritten with (old & 0xfffffcf0) | 0xf, polled, then the one delay; no other word, not the placeholder */
TEST(sgx_toggle_on_rewrites_the_gfx_word_only_when_its_actual_level_is_not_0xf) {
    setup();
    fake_os_set32(&f, PS_A, 0x00030300); /* off, retention bits, auto-min level 3 */
    record_accesses(actual_follows_target);

    CHECK_EQ(agx_power_sgx_toggle(&dev, true), AGX_OK);
    CHECK_EQ(f.nwrites, 1);
    if (f.nwrites < 1)
        return;
    CHECK_EQ(write_at(0)->addr, PS_A);
    CHECK_EQ(write_at(0)->value, 0x0003000f);
    CHECK_EQ(f.udelays, 1); /* the actual level followed the target on the first poll read: only the toggle's delay */
    CHECK_EQ(f.udelay_us, 10);
    for (size_t i = 0; i < nacc; i++)
        CHECK_EQ(acc[i].addr, PS_A);
    CHECK(!wrote_to(PS_GPX) && !wrote_to(PS_AFR) && !wrote_to(PLACEHOLDER_PS));
}

TEST(sgx_toggle_on_polls_the_gfx_word_before_the_delay_and_gives_up_on_a_timeout) {
    setup();
    f.on_read = actual_never_arrives;
    CHECK_EQ(agx_power_sgx_toggle(&dev, true), AGX_ETIMEDOUT);
    CHECK_EQ(f.nwrites, 1);
    CHECK_EQ(f.udelays, AGX_PMGR_PS_WAIT_BOUND); /* the poll's delays only: no toggle delay after a failed gate */
}

/* the off path: power(0,0,0) is the query, clock(0,0) is _enableDevice(616, off); the probe teardown has no IODelay (26.3) */
TEST(sgx_toggle_off_writes_nothing_and_does_not_delay) {
    setup();
    iboot_left_domains_on();
    record_accesses(NULL);

    CHECK_EQ(agx_power_sgx_toggle(&dev, false), AGX_OK);
    CHECK_EQ(nacc, 0);
    CHECK_EQ(f.nwrites, 0);
    CHECK_EQ(f.udelays, 0);
    CHECK(strstr(f.last_log, "sgx off gate step") != NULL);
}

TEST(sgx_toggle_rejects_a_missing_device) {
    CHECK_EQ(agx_power_sgx_toggle(NULL, true), AGX_EINVAL);
    dev = (agx_dev){0};
    CHECK_EQ(agx_power_sgx_toggle(&dev, true), AGX_EINVAL);
}

/* the exact power-on sequence when iBoot left GPX, AFR and GFX on: the three domain reads (zero PS writes), the toggle's GFX read, one 10 us
 * delay, then step B.3's dynamic-gating read-modify-write-readback. The one write of the whole sequence is that FENDER_DYN_GATE write. */
TEST(power_on_with_iboots_domains_on_has_zero_ps_writes_and_one_delay) {
    setup();
    iboot_left_domains_on();
    fake_os_set32(&f, DYN, 0x6);
    record_accesses(NULL);

    CHECK_EQ(agx_power_on(&dev), AGX_OK);
    CHECK_EQ(f.udelays, 1);
    CHECK_EQ(f.udelay_us, 10);
    CHECK_EQ(f.nwrites, 1);
    if (f.nwrites < 1)
        return;
    CHECK_EQ(write_at(0)->addr, DYN);
    CHECK_EQ(write_at(0)->value, 0x0); /* bits 2:1 cleared */
    CHECK_EQ(nacc, 7);
    if (nacc < 7)
        return;
    CHECK_EQ(acc[0].addr, PS_AFR); /* AFR, GPX, GFX: ApplePMGR's parent walk (VR2 Q5) */
    CHECK_EQ(acc[1].addr, PS_GPX);
    CHECK_EQ(acc[2].addr, PS_A); /* the domain step */
    CHECK_EQ(acc[3].addr, PS_A); /* the toggle's actual-level check */
    CHECK_EQ(acc[3].udelays, 0);
    CHECK_EQ(acc[4].udelays, 1); /* the delay sits between the toggle and the first access outside the PS words */
    for (size_t i = 4; i < 7; i++)
        CHECK_EQ(acc[i].addr, DYN);
    check_nothing_but_ps_words_before_the_toggle_delay();
}

/* cold start (GFX island off): the domain step writes AFR, GPX, GFX in ApplePMGR's parent order (VR2 Q5; each (old & 0xfffffcf0) | 0xf)
 * and polls each; the toggle then finds GFX on, adds no write, and the one 10 us delay follows the polls' delays */
TEST(power_on_cold_writes_afr_gpx_gfx_polls_each_then_one_delay) {
    setup();
    fake_os_set32(&f, DYN, 0x6);
    record_accesses(cold_gfx_after_two_polls);

    CHECK_EQ(agx_power_on(&dev), AGX_OK);
    CHECK_EQ(f.nwrites, 4);
    if (f.nwrites < 4)
        return;
    CHECK_EQ(write_at(0)->addr, PS_AFR);
    CHECK_EQ(write_at(1)->addr, PS_GPX);
    CHECK_EQ(write_at(2)->addr, PS_A);
    for (size_t i = 0; i < 3; i++)
        CHECK_EQ(write_at(i)->value, 0xf);
    CHECK_EQ(write_at(3)->addr, DYN); /* the toggle added no PS write */
    CHECK_EQ(f.udelays, 3);           /* GFX's two poll delays, then the toggle's one */
    CHECK_EQ(f.udelay_us, 30);
    CHECK_EQ(fake_os_get32(&f, PS_A) & AGX_PMGR_PS_ACTUAL_MASK, 0xf0);
    CHECK(!wrote_to(PLACEHOLDER_PS));
    check_nothing_but_ps_words_before_the_toggle_delay();
}

/* the domain step runs before the toggle: a domain that never arrives stops power-on before the toggle's delay and before any other GPU-window register */
TEST(power_on_stops_at_a_domain_timeout_before_the_toggle_and_the_dynamic_gating_write) {
    setup();
    record_accesses(actual_never_arrives);

    CHECK_EQ(agx_power_on(&dev), AGX_ETIMEDOUT);
    CHECK_EQ(f.nwrites, 1); /* AFR (the first domain) written, never arrived */
    if (f.nwrites < 1)
        return;
    CHECK_EQ(write_at(0)->addr, PS_AFR);
    CHECK_EQ(f.udelays, AGX_PMGR_PS_WAIT_BOUND);
    for (size_t i = 0; i < nacc; i++)
        CHECK_EQ(acc[i].addr, PS_AFR);
}

TEST(sgx_gates_616_and_615_have_no_ps_word_in_the_domain_table) {
    const agx_pmgr_domain *sgx = &agx_pmgr_gfx_domains[4], *asc = &agx_pmgr_gfx_domains[3];

    CHECK_EQ(sgx->device_id, 616);
    CHECK_EQ(sgx->device_id, AGX_PMGR_GATE_ID_0);
    CHECK_EQ(sgx->ps_off, AGX_PMGR_PS_NONE); /* 26.1: ADT flag byte 0x10, bit 4: skipped for the own-PS read and write */
    CHECK_EQ(asc->ps_off, AGX_PMGR_PS_NONE);
    for (unsigned i = 0; i < AGX_PMGR_GFX_DOMAIN_COUNT; i++) /* 615 (GFX_BUSY, gate 0x267) is not in the table at all: empty change set */
        CHECK(agx_pmgr_gfx_domains[i].device_id != AGX_PMGR_GATE_ID_1);
}

/* teardown: the dynamic-gating write, the sgx off step (no write, no delay), then the firmware drain. fw_power_off_wait still ends in
 * AGX_EUNRESOLVED (role-1 block), so the domain-off is not reached while a firmware object exists: pinned here as the known follow-up. */
TEST(power_off_does_the_sgx_off_step_with_no_delay_and_no_ps_write) {
    struct agx_fwinit fw = {.role = 0, .gart = {[0] = 0x4000}}; /* AU4-4: no gpu_va_base (slot-2 VAs) */

    setup();
    dev.fw = &fw;
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    iboot_left_domains_on();
    dev.power_off_allowed = 1;
    record_accesses(NULL);

    CHECK_EQ(agx_power_off(&dev), AGX_EUNRESOLVED);
    CHECK_EQ(f.udelays, 0);
    CHECK_EQ(f.nwrites, 1);
    if (f.nwrites < 1) {
        agx_fwinit_free(&dev, &fw);
        return;
    }
    CHECK_EQ(write_at(0)->addr, DYN); /* disableDynamicFenderGating, the only register write */
    for (size_t i = 0; i < nacc; i++)
        CHECK_EQ(acc[i].addr, DYN);
    agx_fwinit_free(&dev, &fw);
}

/* Ruling D-6: no power-off path runs by default. The gate sits before any register access or delay. */
TEST(power_off_is_refused_by_policy_without_writes_or_delays) {
    struct agx_fwinit fw = {.role = 0, .gart = {[0] = 0x4000}}; /* AU4-4: no gpu_va_base (slot-2 VAs) */

    setup();
    dev.fw = &fw;
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    iboot_left_domains_on();
    record_accesses(NULL);

    CHECK_EQ(dev.power_off_allowed, 0);
    CHECK_EQ(agx_power_off(&dev), AGX_EPOLICY);
    CHECK_EQ(f.nwrites, 0);
    CHECK_EQ(f.udelays, 0);
    CHECK_EQ(nacc, 0); /* no read either */
    agx_fwinit_free(&dev, &fw);
}

/* the policy flag only opens the existing path, which still stops at the role-1 block */
TEST(power_off_policy_allows_the_existing_off_path) {
    struct agx_fwinit fw = {.role = 0, .gart = {[0] = 0x4000}}; /* AU4-4: no gpu_va_base (slot-2 VAs) */

    setup();
    dev.fw = &fw;
    CHECK_EQ(agx_fwinit_alloc(&dev, &fw), AGX_OK);
    iboot_left_domains_on();
    dev.power_off_allowed = 1;
    record_accesses(NULL);

    CHECK_EQ(agx_power_off(&dev), AGX_EUNRESOLVED);
    agx_fwinit_free(&dev, &fw);
}

/* ---- the read-only nibble check the sgx toggle uses (agx_power_sgx_toggle) ---- */

TEST(gfx_is_on_reads_the_actual_nibble_and_writes_nothing) {
    setup();
    CHECK(!agx_power_gfx_is_on(&dev));          /* word 0: off */
    fake_os_set32(&f, PS_A, 0x0000000f);         /* target 0xf, actual still 0: not on yet */
    CHECK(!agx_power_gfx_is_on(&dev));
    fake_os_set32(&f, PS_A, 0x000400ff);         /* what iBoot's 0x4000f write leaves: actual 0xf */
    CHECK(agx_power_gfx_is_on(&dev));
    fake_os_set32(&f, PS_A, 0x00000030);         /* actual 3: partial level is not on */
    CHECK(!agx_power_gfx_is_on(&dev));
    CHECK_EQ(f.nwrites, 0);
}

/* ---- one domain ---- */

TEST(domain_on_writes_target_then_polls_for_actual_0xf) {
    setup();
    /* off, retention bits left from a power-down, auto-min level 3 (bits 19:16) */
    fake_os_set32(&f, PS_A, 0x00030300);
    polls = 0;
    f.on_read = gfx_arrives_on_third_poll;

    CHECK_EQ(agx_power_domain_set(&dev, gfx_domain(), true), AGX_OK);
    /* (old & 0xfffffcf0) | 0xf: retention cleared, upper bits kept, no bit 28, no bit 18 */
    CHECK_EQ(f.nwrites, 1);
    CHECK_EQ(write_at(0)->addr, PS_A);
    CHECK_EQ(write_at(0)->value, 0x0003000f);
    CHECK_EQ(polls, 3);
    CHECK_EQ(f.udelays, 2);
    CHECK_EQ(f.udelay_us, 20);
    CHECK_EQ(fake_os_get32(&f, PS_A) & AGX_PMGR_PS_ACTUAL_MASK, 0xf0);
}

TEST(domain_off_sets_retention_and_waits_for_actual_zero) {
    setup();
    fake_os_set32(&f, PS_A, 0x000000ff); /* target 0xf, actual 0xf */
    polls = 0;
    f.on_read = gfx_arrives_on_third_poll;

    CHECK_EQ(agx_power_domain_set(&dev, gfx_domain(), false), AGX_OK);
    CHECK_EQ(f.nwrites, 1);
    CHECK_EQ(write_at(0)->value, 0x000003f0); /* target 0, 0x300 ORed in, actual nibble kept until the hardware drops it */
    CHECK_EQ(polls, 3);                       /* it kept polling while the nibble was still 0xf */
    CHECK_EQ(f.udelays, 2);
    CHECK_EQ(fake_os_get32(&f, PS_A) & AGX_PMGR_PS_ACTUAL_MASK, 0);
}

TEST(domain_on_times_out_when_the_actual_level_never_arrives) {
    setup();
    f.on_read = actual_never_arrives;

    CHECK_EQ(agx_power_domain_set(&dev, gfx_domain(), true), AGX_ETIMEDOUT);
    CHECK_EQ(f.nwrites, 1);
    CHECK_EQ(f.udelays, AGX_PMGR_PS_WAIT_BOUND);
    CHECK_EQ(f.udelay_us, AGX_PMGR_PS_WAIT_US); /* 8 ms, ApplePMGR's mach-time bound (VR2 Q5), not 0x2ee00 polls */
}

TEST(domain_already_on_is_not_written) {
    setup();
    fake_os_set32(&f, PS_A, 0x000000ff);
    CHECK_EQ(agx_power_domain_set(&dev, gfx_domain(), true), AGX_OK);
    CHECK_EQ(f.nwrites, 0);
    /* the word iBoot's 0x4000f write leaves (bit 18 set): still on, nothing to do */
    fake_os_set32(&f, PS_A, 0x000400ff);
    CHECK_EQ(agx_power_domain_set(&dev, gfx_domain(), true), AGX_OK);
    CHECK_EQ(f.nwrites, 0);
    /* already on with auto-PM set (bit 28): still nothing to do */
    fake_os_set32(&f, PS_A, 0x100000ff);
    CHECK_EQ(agx_power_domain_set(&dev, gfx_domain(), true), AGX_OK);
    CHECK_EQ(f.nwrites, 0);
}

TEST(domain_mid_transition_is_written_even_when_the_actual_level_reads_on) {
    setup();
    fake_os_set32(&f, PS_A, 0x400000ff); /* busy flag (bit 30) set */
    f.on_read = actual_follows_target;
    CHECK_EQ(agx_power_domain_set(&dev, gfx_domain(), true), AGX_OK);
    CHECK_EQ(f.nwrites, 1);
    setup();
    fake_os_set32(&f, PS_A, 0x000000f0); /* actual 0xf but the target already dropped to 0 */
    f.on_read = actual_follows_target;
    CHECK_EQ(agx_power_domain_set(&dev, gfx_domain(), true), AGX_OK);
    CHECK_EQ(f.nwrites, 1);
}

TEST(domain_on_with_auto_pm_set_while_off_writes_nothing) {
    setup();
    fake_os_set32(&f, PS_A, 0x10000000);
    CHECK_EQ(agx_power_domain_set(&dev, gfx_domain(), true), AGX_EUNRESOLVED);
    CHECK_EQ(f.nwrites, 0);
}

/* ---- AU2-4: ApplePMGR's 8 ms wait and the bit-28 sequence (VR2 Q5, design amendment round 2 A.6) ---- */

/* reads of the GFX word after the first write, and the udelay count at the newest of them */
static unsigned wait_reads, wait_last_read_udelays;
static void count_wait_reads(fake_os *fo, uint64_t addr)
{
    if (addr == PS_A && fo->nwrites > 0) {
        wait_reads++;
        wait_last_read_udelays = fo->udelays;
    }
}

TEST(ps_wait_gives_up_after_8_ms_of_polls) {
    setup();
    wait_reads = wait_last_read_udelays = 0;
    f.on_read = count_wait_reads; /* the actual level never arrives */

    CHECK_EQ(AGX_PMGR_PS_WAIT_US, 8000u); /* 0x2ee00 ticks at 24 MHz */
    CHECK_EQ(agx_power_domain_set(&dev, gfx_domain(), true), AGX_ETIMEDOUT);
    CHECK_EQ(f.nwrites, 1);
    CHECK(f.udelay_us >= AGX_PMGR_PS_WAIT_US);
    CHECK(f.udelay_us < AGX_PMGR_PS_WAIT_US + AGX_PMGR_PS_POLL_US);
    CHECK_EQ(f.udelay_us, (uint64_t)f.udelays * AGX_PMGR_PS_POLL_US); /* every delay is one poll step */
    CHECK_EQ(wait_reads, f.udelays + 1);         /* one read per step and one more after the deadline */
    CHECK_EQ(wait_last_read_udelays, f.udelays); /* the last access is that read, after the last delay */
    CHECK(strstr(f.last_log, "8000 us") != NULL);
}

/* the actual level arrives exactly on the read after the deadline: that read decides, AGX_OK */
static void gfx_arrives_after_the_deadline(fake_os *fo, uint64_t addr)
{
    if (addr == PS_A && fo->nwrites > 0 && fo->udelays >= AGX_PMGR_PS_WAIT_US / AGX_PMGR_PS_POLL_US)
        actual_follows_target(fo, addr);
}

TEST(ps_wait_last_read_at_level_is_ok) {
    setup();
    f.on_read = gfx_arrives_after_the_deadline;

    CHECK_EQ(agx_power_domain_set(&dev, gfx_domain(), true), AGX_OK);
    CHECK_EQ(f.nwrites, 1);
    CHECK_EQ(f.udelay_us, AGX_PMGR_PS_WAIT_US);
    CHECK_EQ(fake_os_get32(&f, PS_A) & AGX_PMGR_PS_ACTUAL_MASK, 0xf0);
}

/* the actual level of the GFX word goes to 0xf once a write has happened (the fake raises it after WRITE A); each write records the actual
 * level the word showed just before it, so WRITE B is seen to follow a completed wait */
static uint32_t actual_before_write[4];
static unsigned reads_before_write[4], gfx_reads;
static void raise_actual_after_first_write(fake_os *fo, uint64_t addr)
{
    if (addr == PS_A) {
        gfx_reads++;
        if (fo->nwrites > 0)
            fake_os_set32(fo, addr, fake_os_get32(fo, addr) | AGX_PMGR_PS_ACTUAL_MASK);
    }
}
static void note_actual_before_write(fake_os *fo, uint64_t addr)
{
    if (addr == PS_A && fo->nwrites < 4) {
        actual_before_write[fo->nwrites] = (fake_os_get32(fo, addr) & AGX_PMGR_PS_ACTUAL_MASK) >> AGX_PMGR_PS_ACTUAL_SHIFT;
        reads_before_write[fo->nwrites] = gfx_reads;
    }
}

static void bit28_case(uint32_t old, uint32_t want_a, uint32_t want_b)
{
    setup();
    gfx_reads = 0;
    memset(actual_before_write, 0xff, sizeof actual_before_write);
    fake_os_set32(&f, PS_A, old);
    f.on_read = raise_actual_after_first_write;
    f.on_write = note_actual_before_write;

    CHECK_EQ(agx_power_domain_set(&dev, gfx_domain(), true), AGX_OK);
    CHECK_EQ(f.nwrites, 2);
    if (f.nwrites < 2)
        return;
    CHECK_EQ(write_at(0)->addr, PS_A);
    CHECK_EQ(write_at(0)->value, want_a); /* WRITE A = old & 0xeffffcff */
    CHECK_EQ(write_at(1)->addr, PS_A);
    CHECK_EQ(write_at(1)->value, want_b); /* WRITE B = (A & 0xfffffcf0) | 0xf */
    CHECK_EQ(actual_before_write[0], (old & AGX_PMGR_PS_ACTUAL_MASK) >> AGX_PMGR_PS_ACTUAL_SHIFT);
    CHECK_EQ(actual_before_write[1], 0xf);           /* WAIT A completed before WRITE B */
    CHECK(reads_before_write[1] > reads_before_write[0]);
    CHECK(gfx_reads > reads_before_write[1]);        /* WAIT B read the word after WRITE B */
    CHECK_EQ(write_at(1)->value & AGX_PMGR_PS_AUTO_PM, 0); /* no WRITE C: auto-PM is not requested */
    CHECK_EQ(write_at(1)->value & AGX_PMGR_PS_AUTO_MIN_MASK, old & AGX_PMGR_PS_AUTO_MIN_MASK);
    f.on_write = NULL;
}

TEST(bit28_target_f_clears_auto_pm_then_writes_target) {
    bit28_case(0x1000000f, 0x0000000f, 0x0000000f);
    bit28_case(0x1004030f, 0x0004000f, 0x0004000f); /* bits 9:8 cleared, bits 19:16 kept */
}

/* the driver fails closed where the kext returns silently: no WRITE B after a WAIT A that never arrived */
TEST(bit28_wait_after_write_a_times_out_without_write_b) {
    setup();
    fake_os_set32(&f, PS_A, 0x1000000f);
    f.on_read = actual_never_arrives;

    CHECK_EQ(agx_power_domain_set(&dev, gfx_domain(), true), AGX_ETIMEDOUT);
    CHECK_EQ(f.nwrites, 1);
    if (f.nwrites >= 1)
        CHECK_EQ(write_at(0)->value, 0x0000000f);
    CHECK_EQ(f.udelay_us, AGX_PMGR_PS_WAIT_US);
}

/* bit 28 with an old target field other than 0xf is ApplePMGR's "Unexpected PS state" panic: no defined sequence, nothing written */
TEST(bit28_target_not_f_is_unresolved_and_writes_nothing) {
    static const uint32_t olds[] = {0x10000000, 0x10040003, 0x1000000e, 0x100003f0};

    for (size_t i = 0; i < sizeof olds / sizeof olds[0]; i++) {
        setup();
        fake_os_set32(&f, PS_A, olds[i]);
        CHECK_EQ(agx_power_domain_set(&dev, gfx_domain(), true), AGX_EUNRESOLVED);
        CHECK_EQ(f.nwrites, 0);
        CHECK_EQ(f.udelays, 0);
        CHECK(strstr(f.last_log, "macOS panics on this state (Unexpected PS state), maintainer decision") != NULL);
    }
}

TEST(auto_min_field_is_kept_on_power_up) {
    setup();
    fake_os_set32(&f, PS_A, 0x00040000); /* off, auto-min level 4 (iBoot's 0x4000f field) */
    f.on_read = actual_follows_target;

    CHECK_EQ(agx_power_domain_set(&dev, gfx_domain(), true), AGX_OK);
    CHECK_EQ(f.nwrites, 1);
    if (f.nwrites >= 1)
        CHECK_EQ(write_at(0)->value, 0x0004000f);
}

TEST(children_without_a_ps_word_follow_the_parent_and_write_nothing) {
    setup();
    for (size_t i = 3; i < AGX_PMGR_GFX_DOMAIN_COUNT; i++) {
        CHECK_EQ(agx_pmgr_gfx_domains[i].ps_off, AGX_PMGR_PS_NONE);
        CHECK_EQ(agx_power_domain_set(&dev, &agx_pmgr_gfx_domains[i], true), AGX_OK);
        CHECK_EQ(agx_power_domain_set(&dev, &agx_pmgr_gfx_domains[i], false), AGX_OK);
    }
    CHECK_EQ(f.nwrites, 0);
}

/* ---- the table and the sequences ---- */

TEST(domain_table_is_afr_gpx_gfx_then_the_two_children) {
    CHECK_EQ(AGX_PMGR_GFX_DOMAIN_COUNT, 5);
    CHECK_EQ(agx_pmgr_gfx_domains[0].device_id, 360); /* parent index 0 (low16 of GFX's w1 0x01670168) first, VR2 Q5 */
    CHECK_EQ(agx_pmgr_gfx_domains[0].ps_off, 0xe80100);
    CHECK_EQ(agx_pmgr_gfx_domains[1].device_id, 359);
    CHECK_EQ(agx_pmgr_gfx_domains[1].ps_off, 0xe80000);
    CHECK_EQ(agx_pmgr_gfx_domains[2].device_id, 362);
    CHECK_EQ(agx_pmgr_gfx_domains[2].ps_off, 0xe80110);
    CHECK_EQ(agx_pmgr_gfx_domains[3].device_id, 614);
    CHECK_EQ(agx_pmgr_gfx_domains[4].device_id, 616);
}

TEST(domains_on_powers_afr_then_gpx_then_gfx) {
    setup();
    f.on_read = actual_follows_target;

    CHECK_EQ(agx_power_domains_on(&dev), AGX_OK);
    CHECK_EQ(f.nwrites, 3); /* GFX_ASC and GFX_SGX have no word */
    CHECK_EQ(write_at(0)->addr, PS_AFR);
    CHECK_EQ(write_at(1)->addr, PS_GPX);
    CHECK_EQ(write_at(2)->addr, PS_A);
    for (size_t i = 0; i < 3; i++)
        CHECK_EQ(write_at(i)->value, 0xf);
}

/* N-1 of the final review, VR2 Q5: GFX 362's parents are walked index 0 first (AFR 360, low16 of w1 0x01670168), then index 1 (GPX 359),
 * then GFX itself (_updateDeviceStatus post-order). The recorded PS writes of a cold power-on come in that order. */
TEST(power_up_order_is_afr_gpx_gfx) {
    setup();
    record_accesses(actual_follows_target);

    CHECK_EQ(agx_power_on(&dev), AGX_OK);
    CHECK(f.nwrites >= 3);
    if (f.nwrites < 3)
        return;
    CHECK_EQ(write_at(0)->addr, GFX + 0xe80100ULL);
    CHECK_EQ(write_at(1)->addr, GFX + 0xe80000ULL);
    CHECK_EQ(write_at(2)->addr, GFX + 0xe80110ULL);
    CHECK_EQ(acc[0].addr, PS_AFR); /* AFR is also the first word read */
    for (size_t i = 3; i < f.nwrites; i++)
        CHECK(!is_ps_word(write_at(i)->addr)); /* no PS write after GFX's */
}

TEST(domains_on_skips_gpx_when_it_is_already_on) {
    setup();
    fake_os_set32(&f, PS_GPX, 0xff);
    f.on_read = actual_follows_target;

    CHECK_EQ(agx_power_domains_on(&dev), AGX_OK);
    CHECK_EQ(f.nwrites, 2);
    CHECK_EQ(write_at(0)->addr, PS_AFR);
    CHECK_EQ(write_at(1)->addr, PS_A);
}

/* iBoot left the domains on: AFR and GFX read 0x400ff after its 0x4000f write,
 * GPX reads on; the domain step reads all three and writes none */
TEST(domains_on_writes_nothing_when_iboot_left_them_on) {
    setup();
    fake_os_set32(&f, PS_GPX, 0xff);
    fake_os_set32(&f, PS_AFR, 0x000400ff);
    fake_os_set32(&f, PS_A, 0x000400ff);

    CHECK_EQ(agx_power_domains_on(&dev), AGX_OK);
    CHECK_EQ(f.nwrites, 0);
}

TEST(domains_on_stops_at_the_first_timeout_before_the_next_domain) {
    setup();
    f.on_read = actual_never_arrives;

    CHECK_EQ(agx_power_domains_on(&dev), AGX_ETIMEDOUT);
    CHECK_EQ(f.nwrites, 1); /* AFR never arrived, GPX and GFX untouched */
    CHECK_EQ(write_at(0)->addr, PS_AFR);
}

TEST(domains_off_powers_gfx_then_afr_down_and_leaves_gpx) {
    setup();
    fake_os_set32(&f, PS_GPX, 0xff);
    fake_os_set32(&f, PS_AFR, 0xff);
    fake_os_set32(&f, PS_A, 0xff);
    polls = 0;
    f.on_read = gfx_arrives_on_third_poll;

    CHECK_EQ(agx_power_domains_off(&dev), AGX_OK);
    CHECK_EQ(f.nwrites, 2);
    CHECK_EQ(write_at(0)->addr, PS_A);
    CHECK_EQ(write_at(1)->addr, PS_AFR);
    CHECK_EQ(polls, 3); /* AFR was written only after the GFX word had reached 0 */
    CHECK_EQ(fake_os_get32(&f, PS_A) & AGX_PMGR_PS_ACTUAL_MASK, 0);
    CHECK_EQ(fake_os_get32(&f, PS_GPX), 0xff);
}

static const agx_pmgr_domain two[] = {
    {"A", 1, AGX_PMGR_PS_OFF_GFX, true, NULL},
    {"B", 2, 0xe80118, true, NULL},
};

TEST(domains_apply_goes_in_table_order_on_and_reverse_order_off) {
    setup();
    f.on_read = actual_follows_target;
    CHECK_EQ(agx_power_domains_apply(&dev, two, 2, true), AGX_OK);
    CHECK_EQ(f.nwrites, 2);
    CHECK_EQ(write_at(0)->addr, PS_A);
    CHECK_EQ(write_at(1)->addr, PS_B);

    fake_os_reset(&f);
    fake_os_set32(&f, PS_A, 0xff);
    fake_os_set32(&f, PS_B, 0xff);
    f.on_read = actual_follows_target;
    CHECK_EQ(agx_power_domains_apply(&dev, two, 2, false), AGX_OK);
    CHECK_EQ(f.nwrites, 2);
    CHECK_EQ(write_at(0)->addr, PS_B);
    CHECK_EQ(write_at(1)->addr, PS_A);
}
