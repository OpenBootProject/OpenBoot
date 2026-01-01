// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests 'measured 2026-11-12 a-pwr-1' of the EL2 step `agxpwr` (openboot/src/dbg/dbg_agxpwr.c, plan run 10 task A10-MEAS): the step runs
 * against a fake that replays the words hardware run a-pwr-1 read on the M5 Pro (tests/agxkmd_host/meas_a_pwr_1.h). AFR and GFX read their
 * 'before' word until written, then the written word (bits 7:4 not 0xf: the poll right after the write missed, which is all the run printed
 * about it) until 10 us have passed since the write, then their measured 'on' word; GPX reads its measured on word throughout and is never
 * written; CS, the four GFX-die words and the 22 GPU-window rows read their measured values. A read of any other address is counted as
 * unmeasured. The step's reply must then be the run's raw reply line for line (probe-1.txt lines 2-47). */
#include "agx_test.h"
#include "dbg/dbg_agxpwr.h"
#include "meas_a_pwr_1.h"
#include <string.h>

/* probe-1.txt lines 2-47 verbatim (line 1 "=== monitor agxpwr" and line 48 "--- done=True" are the launcher's frame, not the step's) */
static const char meas_reply[] =
    "agxpwr: GFX power step: domains afr gpx gfx on in that order, never off; writes only 0x2300e80100 0x2300e80000 0x2300e80110\n"
    "agxpwr before ps_gfx 0x2300e80110 = 0x0f040300\n"
    "agxpwr before ps_gpx 0x2300e80000 = 0x1f0003ff\n"
    "agxpwr before ps_afr 0x2300e80100 = 0x0f040300\n"
    "agxpwr before ps_cs 0x2300e80108 = 0x0f000300\n"
    "agxpwr before ps_die_700000 0x2380700000 = 0x00000000\n"
    "agxpwr before ps_die_708000 0x2380708000 = 0x00000000\n"
    "agxpwr before ps_die_710000 0x2380710000 = 0x00000000\n"
    "agxpwr before ps_die_f04000 0x2300f04000 = 0x00000000\n"
    "agxpwr afr 0x2300e80100 write 0x0f040300 -> 0x0f04000f\n"
    "agxpwr afr on after 10 us = 0x0f0403ff\n"
    "agxpwr gpx 0x2300e80000 = 0x1f0003ff on, not written\n"
    "agxpwr gfx 0x2300e80110 write 0x0f040300 -> 0x0f04000f\n"
    "agxpwr gfx on after 10 us = 0x0f0403ff\n"
    "agxpwr sgx gates 616/615: no PS word, nothing written, 10 us delay; gfx-die group words not switched (not on the sgx gate path)\n"
    "agxpwr after ps_gfx 0x2300e80110 = 0x0f0403ff\n"
    "agxpwr after ps_gpx 0x2300e80000 = 0x1f0003ff\n"
    "agxpwr after ps_afr 0x2300e80100 = 0x0f0403ff\n"
    "agxpwr after ps_cs 0x2300e80108 = 0x0f000300\n"
    "agxpwr after ps_die_700000 0x2380700000 = 0x00000000\n"
    "agxpwr after ps_die_708000 0x2380708000 = 0x00000000\n"
    "agxpwr after ps_die_710000 0x2380710000 = 0x00000000\n"
    "agxpwr after ps_die_f04000 0x2300f04000 = 0x00000000\n"
    "agxpwr ps_gfx 0x2300e80110 = 0x0f0403ff\n"
    "agxpwr chip_info_0 0x2300d04000 = 0x0b031100\n"
    "agxpwr chip_info_1 0x2300d04008 = 0x000b0a00\n"
    "agxpwr chip_info_2 0x2300d04010 = 0x0011020a\n"
    "agxpwr chip_info_3 0x2300d04014 = 0x00040404\n"
    "agxpwr chip_info_4 0x2300d04018 = 0x01320311\n"
    "agxpwr chip_info_5 0x2300d0401c = 0x400c1809\n"
    "agxpwr uat_enable 0x2300d08000 = 0x00000001\n"
    "agxpwr uat_cfg_j 0x2300d08004 = 0x000003ff\n"
    "agxpwr uat_cfg_i 0x2300d08008 = 0x00000001\n"
    "agxpwr uat_cfg_a 0x2300d08014 = 0x003680d8\n"
    "agxpwr uat_cfg_b 0x2300d08018 = 0x003680d8\n"
    "agxpwr uat_ttba 0x2300d0802c = 0x042fffea\n"
    "agxpwr asc_cpu_control 0x2302600044 = 0x00000000\n"
    "agxpwr asc_idle 0x2302608000 = 0x0000006a\n"
    "agxpwr asc_outbox_ctrl 0x2302608114 = 0x00020001\n"
    "agxpwr rvbar 0x2302050000 = 0x0000010001028001\n"
    "agxpwr fault 0x230000d8c0 = 0x0000000000000000\n"
    "agxpwr fault_addr 0x230000d8c8 = 0x0000000000000000\n"
    "agxpwr chip_info_04 0x2300d04004 = 0x00000000\n"
    "agxpwr chip_info_0c 0x2300d0400c = 0x00070d00\n"
    "agxpwr sgx_d14000 0x2300d14000 = 0x00000000\n"
    "agxpwr: done, 22 rows read, domains left on\n"
    ;

struct acc {
    char op; /* 'r' read, 'w' write, 'd' delay */
    u64 pa;
    u32 width;
    u64 val;
};

struct replay {
    u64 now_us;
    u32 afr, gfx;
    bool afr_written, gfx_written;
    u64 afr_t, gfx_t;
    int unmeasured, bad_width, stray_writes;
    struct acc log[512];
    int n;
};

static void note(struct replay *r, char op, u64 pa, u32 width, u64 val)
{
    if (r->n < (int)(sizeof r->log / sizeof r->log[0]))
        r->log[r->n++] = (struct acc){op, pa, width, val};
}

/* a PS word that was written reads the written word until MEAS_ON_AFTER_US have passed, then the measured on word */
static u32 ps_now(const struct replay *r, u32 cur, bool written, u64 t, u32 on)
{
    return written && r->now_us - t >= MEAS_ON_AFTER_US ? on : cur;
}

static int r_rd(void *ctx, u64 pa, u32 width, u64 *val, u64 *esr)
{
    struct replay *r = ctx;
    u64 v = 0;
    bool known = true;

    if (pa == MEAS_PA_PS_AFR)
        v = ps_now(r, r->afr, r->afr_written, r->afr_t, MEAS_ON_AFR);
    else if (pa == MEAS_PA_PS_GFX)
        v = ps_now(r, r->gfx, r->gfx_written, r->gfx_t, MEAS_ON_GFX);
    else if (pa == MEAS_PA_PS_GPX)
        v = MEAS_BEFORE_PS_GPX; /* = MEAS_AFTER_PS_GPX: on before the step, not written, the same after */
    else if (pa == MEAS_PA_PS_CS)
        v = MEAS_BEFORE_PS_CS;
    else {
        known = false;
        for (unsigned i = 0; i < MEAS_NDIE; i++)
            if (pa == meas_die_pa[i]) {
                v = MEAS_DIE_WORD;
                known = true;
            }
        for (unsigned i = 0; i < MEAS_NROWS; i++)
            if (pa == MEAS_GPU_WIN + meas_rows[i].gpu_off) {
                v = meas_rows[i].value;
                known = true;
                if (width * 8u != meas_rows[i].width)
                    r->bad_width++;
            }
    }
    if (!known)
        r->unmeasured++;
    if (width != 4 && width != 8)
        r->bad_width++;
    *val = v;
    note(r, 'r', pa, width, v);
    return 0;
}

static int r_wr32(void *ctx, u64 pa, u32 v, u64 *esr)
{
    struct replay *r = ctx;

    note(r, 'w', pa, 4, v);
    if (pa == MEAS_PA_PS_AFR) {
        r->afr = v;
        r->afr_written = true;
        r->afr_t = r->now_us;
    } else if (pa == MEAS_PA_PS_GFX) {
        r->gfx = v;
        r->gfx_written = true;
        r->gfx_t = r->now_us;
    } else
        r->stray_writes++; /* GPX included: the run did not write it */
    return 0;
}

static void r_udelay(void *ctx, u32 us)
{
    struct replay *r = ctx;

    note(r, 'd', 0, 0, us);
    r->now_us += us;
}

static struct replay rp;
static char text[16384];

static int run_replay(void)
{
    struct agxpwr_io io = {&rp, r_rd, r_wr32, r_udelay};
    int end = -1;

    memset(&rp, 0, sizeof rp);
    rp.afr = MEAS_BEFORE_PS_AFR;
    rp.gfx = MEAS_BEFORE_PS_GFX;
    memset(text, 0, sizeof text);
    CHECK_EQ(dbg_agxpwr_run(&io, text, sizeof text, &end), strlen(text));
    return end;
}

static int count(char op, u64 pa)
{
    int c = 0;

    for (int i = 0; i < rp.n; i++)
        c += rp.log[i].op == op && (op == 'd' || rp.log[i].pa == pa);
    return c;
}

/* the fixture's 22 rows are the step's rows (names, offsets, widths, order), so the replay feeds each row the word the run printed for it */
TEST(meas_fixture_rows_are_the_steps_rows)
{
    CHECK_EQ(MEAS_NROWS, AGXPWR_NROWS);
    for (unsigned i = 0; i < AGXPWR_NROWS; i++) {
        CHECK_STR(meas_rows[i].name, agxpwr_rows[i].name);
        CHECK_EQ(meas_rows[i].gpu_off, agxpwr_rows[i].gpu_off);
        CHECK_EQ(meas_rows[i].width, agxpwr_rows[i].width);
    }
    CHECK_EQ(MEAS_GPU_WIN, AGXPWR_GPU_WIN);
    CHECK_EQ(MEAS_PA_PS_AFR, AGXPWR_PS_AFR);
    CHECK_EQ(MEAS_PA_PS_GPX, AGXPWR_PS_GPX);
    CHECK_EQ(MEAS_PA_PS_GFX, AGXPWR_PS_GFX);
    CHECK_EQ(MEAS_PA_PS_CS, AGXPWR_PS_CS);
    for (unsigned i = 0; i < MEAS_NDIE; i++)
        CHECK_EQ(meas_die_pa[i], agxpwr_words[4 + i].pa);
}

/* the step against the replay gives the run's reply line for line, ends DONE and reads nothing the run did not print */
TEST(meas_replay_reproduces_the_measured_reply)
{
    CHECK_EQ(run_replay(), AGXPWR_DONE);
    CHECK_STR(text, meas_reply);
    CHECK_EQ(rp.unmeasured, 0);
    CHECK_EQ(rp.bad_width, 0);
}

/* the two measured writes, in the measured order (AFR, then GFX), each once; GPX (already on, bit 28 set, target and actual 0xf, busy clear)
 * and every other word are never written */
TEST(meas_replay_writes_afr_then_gfx_and_never_gpx)
{
    int w_afr = -1, w_gfx = -1, nw = 0;

    run_replay();
    for (int i = 0; i < rp.n; i++)
        if (rp.log[i].op == 'w') {
            nw++;
            if (rp.log[i].pa == MEAS_PA_PS_AFR) {
                w_afr = i;
                CHECK_EQ(rp.log[i].val, MEAS_WRITE_AFR);
            }
            if (rp.log[i].pa == MEAS_PA_PS_GFX) {
                w_gfx = i;
                CHECK_EQ(rp.log[i].val, MEAS_WRITE_GFX);
            }
        }
    CHECK_EQ(nw, 2);
    CHECK(w_afr >= 0 && w_gfx > w_afr);
    CHECK_EQ(count('w', MEAS_PA_PS_GPX), 0);
    CHECK_EQ(rp.stray_writes, 0);
    /* the written words are the PS rule applied to the measured before words: (old & 0xfffffcf0) | 0xf */
    CHECK_EQ((MEAS_BEFORE_PS_AFR & AGXPWR_PS_KEEP) | AGXPWR_PS_ON, MEAS_WRITE_AFR);
    CHECK_EQ((MEAS_BEFORE_PS_GFX & AGXPWR_PS_KEEP) | AGXPWR_PS_ON, MEAS_WRITE_GFX);
    /* GPX is skipped by the 'already on' rule, before the bit-28 branch could apply */
    CHECK_EQ(MEAS_BEFORE_PS_GPX & AGXPWR_PS_TARGET, AGXPWR_PS_ON);
    CHECK_EQ((MEAS_BEFORE_PS_GPX & AGXPWR_PS_ACTUAL) >> 4, AGXPWR_PS_ON);
    CHECK_EQ(MEAS_BEFORE_PS_GPX & AGXPWR_PS_BUSY, 0);
    CHECK(MEAS_BEFORE_PS_GPX & AGXPWR_PS_AUTO_PM);
}

/* the delays of the run: one 10 us poll delay per written domain (each read on at its second poll, "on after 10 us"), then the sgx delay;
 * nothing near the 8 ms bound */
TEST(meas_replay_delays_are_two_polls_and_the_sgx_delay)
{
    u64 d[8] = {0};
    int nd = 0;

    run_replay();
    for (int i = 0; i < rp.n; i++)
        if (rp.log[i].op == 'd' && nd < 8)
            d[nd++] = rp.log[i].val;
    CHECK_EQ(count('d', 0), 3);
    CHECK_EQ(d[0], AGXPWR_POLL_US);
    CHECK_EQ(d[1], AGXPWR_POLL_US);
    CHECK_EQ(d[2], AGXPWR_SGX_DELAY_US);
    CHECK_EQ(rp.now_us, 30);
}

/* every GPU-window row is read after the last PS write and after the ps_gfx gate read returned the measured on word */
TEST(meas_replay_reads_the_rows_only_after_gfx_reads_on)
{
    int last_w = -1, gate = -1, first_row = -1;

    run_replay();
    for (int i = 0; i < rp.n; i++) {
        if (rp.log[i].op == 'w')
            last_w = i;
        if (rp.log[i].op == 'r' && rp.log[i].pa == MEAS_PA_PS_GFX && rp.log[i].val == MEAS_ON_GFX && first_row < 0)
            gate = i;
        if (rp.log[i].op == 'r' && rp.log[i].pa == MEAS_GPU_WIN + 0xd04000 && first_row < 0)
            first_row = i;
    }
    CHECK(last_w >= 0 && gate > last_w && first_row > gate);
    for (int i = 0; i < first_row; i++)
        if (rp.log[i].op == 'r')
            CHECK(rp.log[i].pa == MEAS_PA_PS_AFR || rp.log[i].pa == MEAS_PA_PS_GPX || rp.log[i].pa == MEAS_PA_PS_GFX ||
                  rp.log[i].pa == MEAS_PA_PS_CS || rp.log[i].pa >= 0x2380000000ULL || rp.log[i].pa == meas_die_pa[3]);
}
