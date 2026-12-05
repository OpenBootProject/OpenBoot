// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests of dbg_agxpwr (the AGX_PWRPROBE=1 monitor step, task A9-PWR) against a fake PMGR island and a fake GPU window: the write
 * order and the waits, a domain that does not come on stops the step, nothing is read from the GPU window while ps_gfx is not on,
 * the row table equals win/gpu/agxkmd/core/agx_probe.c agx_probe_reads[], and no write lands outside the three named PS words. */
#include "agx_test.h"
#include "dbg/dbg_agxpwr.h"
#include "agx_probe_table.h"
#include "agx_regs.h"
#include <stdio.h>
#include <string.h>

/* ---- fake PMGR island + GPU window -------------------------------------------------------------------------------- */

enum { W_GPX, W_AFR, W_GFX, W_N };
static const u64 ps_pa[W_N] = {0x2300e80000ULL, 0x2300e80100ULL, 0x2300e80110ULL};

struct acc {
    char op; /* 'r' read, 'w' write, 'd' delay */
    u64 pa;
    u32 width;
    u64 val;
};

struct fake {
    u32 ps[W_N];
    int lag[W_N];     /* reads after a write before the actual field follows the target; -1 = never follows */
    int pending[W_N]; /* countdown after a write; -1 = nothing pending */
    u32 cs, die[4];
    bool drop_gfx_on_sgx_delay; /* the 10 us delay with all three words on turns the GFX actual field back to 0 */
    u64 fault_pa;
    int fault_kind; /* 1 sync fault, 2 SError, on any access to fault_pa */
    bool fault_write_only; /* only the write to fault_pa faults */
    struct acc log[4096];
    int n;
};

static int ps_index(u64 pa)
{
    for (int i = 0; i < W_N; i++)
        if (pa == ps_pa[i])
            return i;
    return -1;
}

static bool in_pmgr_blocks(u64 pa)
{
    return (pa >= 0x2300e80000ULL && pa < 0x2300eb0000ULL) || (pa >= 0x2300f00000ULL && pa < 0x2300f08000ULL);
}

/* a GPU-window access that is not one of the PMGR register blocks inside the window */
static bool gpu_window(u64 pa)
{
    return pa >= AGXPWR_GPU_WIN && pa < AGXPWR_GPU_WIN + AGXPWR_GPU_WIN_LEN && !in_pmgr_blocks(pa);
}

static void note(struct fake *f, char op, u64 pa, u32 width, u64 val)
{
    if (f->n < (int)(sizeof f->log / sizeof f->log[0]))
        f->log[f->n++] = (struct acc){op, pa, width, val};
}

static u64 window_value(u64 pa, u32 width)
{
    return width == 8 ? 0x1122334400000000ULL | (pa & 0xffffffffULL) : (u32)(0xa0000000u | (u32)(pa & 0x0fffffffu));
}

static int f_rd(void *ctx, u64 pa, u32 width, u64 *val, u64 *esr)
{
    struct fake *f = ctx;
    int i = ps_index(pa);

    note(f, 'r', pa, width, 0);
    if (f->fault_kind && !f->fault_write_only && pa == f->fault_pa) {
        *esr = 0x96000010;
        return f->fault_kind;
    }
    if (i >= 0) {
        if (f->pending[i] > 0)
            f->pending[i]--;
        else if (f->pending[i] == 0) {
            f->ps[i] = (f->ps[i] & ~AGXPWR_PS_ACTUAL) | ((f->ps[i] & AGXPWR_PS_TARGET) << 4);
            f->pending[i] = -1;
        }
        *val = f->ps[i];
    } else if (pa == AGXPWR_PS_CS)
        *val = f->cs;
    else if (pa == 0x2380700000ULL || pa == 0x2380708000ULL || pa == 0x2380710000ULL || pa == 0x2300f04000ULL)
        *val = f->die[pa == 0x2300f04000ULL ? 3 : (pa - 0x2380700000ULL) / 0x8000];
    else
        *val = window_value(pa, width);
    f->log[f->n - 1].val = *val;
    return 0;
}

static int f_wr32(void *ctx, u64 pa, u32 v, u64 *esr)
{
    struct fake *f = ctx;
    int i = ps_index(pa);

    note(f, 'w', pa, 4, v);
    if (f->fault_kind && pa == f->fault_pa) {
        *esr = 0x96000050;
        return f->fault_kind;
    }
    if (i >= 0) {
        /* the actual field is read-only: it keeps its value until the hardware follows the target */
        f->ps[i] = (v & ~AGXPWR_PS_ACTUAL) | (f->ps[i] & AGXPWR_PS_ACTUAL);
        f->pending[i] = f->lag[i];
    }
    return 0;
}

static bool all_on(const struct fake *f)
{
    for (int i = 0; i < W_N; i++)
        if ((f->ps[i] & AGXPWR_PS_ACTUAL) != AGXPWR_PS_ACTUAL)
            return false;
    return true;
}

static void f_udelay(void *ctx, u32 us)
{
    struct fake *f = ctx;

    note(f, 'd', 0, 0, us);
    if (f->drop_gfx_on_sgx_delay && us == AGXPWR_SGX_DELAY_US && all_on(f))
        f->ps[W_GFX] &= ~AGXPWR_PS_ACTUAL;
}

/* the live words of 2026-11-12 (hw-run-a-rd-1.md): GFX 0x0f040300 (off, retention 3, auto-min 4, bits 27:24 0xf); AFR and GPX were
 * never read on the hardware: AFR = 0 as iBoot leaves it, GPX on (always-on suspected, 21.1) */
static void live(struct fake *f)
{
    memset(f, 0, sizeof *f);
    f->ps[W_GPX] = 0x000000ff;
    f->ps[W_AFR] = 0x00000000;
    f->ps[W_GFX] = 0x0f040300;
    for (int i = 0; i < W_N; i++) {
        f->lag[i] = 2;
        f->pending[i] = -1;
    }
}

static char text[16384];

static int run(struct fake *f)
{
    struct agxpwr_io io = {f, f_rd, f_wr32, f_udelay};
    int end = -1;
    size_t n = dbg_agxpwr_run(&io, text, sizeof text, &end);

    CHECK_EQ(n, strlen(text));
    return end;
}

static int count(const struct fake *f, char op, u64 pa)
{
    int c = 0;
    for (int i = 0; i < f->n; i++)
        c += f->log[i].op == op && f->log[i].pa == pa;
    return c;
}

static int count_gpu_window_reads(const struct fake *f)
{
    int c = 0;
    for (int i = 0; i < f->n; i++)
        c += f->log[i].op == 'r' && gpu_window(f->log[i].pa);
    return c;
}

/* every write in every scenario: a 32-bit store to one of the three PS words, nothing else */
static void check_writes_only_ps(const struct fake *f)
{
    for (int i = 0; i < f->n; i++)
        if (f->log[i].op == 'w') {
            CHECK(ps_index(f->log[i].pa) >= 0);
            CHECK_EQ(f->log[i].width, 4);
        }
    CHECK_EQ(count(f, 'w', 0x230000d800ULL), 0);
    CHECK_EQ(count(f, 'w', 0x2302600044ULL), 0);
}

static int nth_write(const struct fake *f, int k, u64 *pa, u64 *val)
{
    for (int i = 0; i < f->n; i++)
        if (f->log[i].op == 'w' && k-- == 0) {
            *pa = f->log[i].pa;
            *val = f->log[i].val;
            return i;
        }
    return -1;
}

static int writes(const struct fake *f)
{
    int c = 0;
    for (int i = 0; i < f->n; i++)
        c += f->log[i].op == 'w';
    return c;
}

/* ---- the table ------------------------------------------------------------------------------------------------------ */

TEST(row_table_equals_agx_probe_reads)
{
    CHECK_EQ(AGXPWR_PROBE_ROWS, AGX_PROBE_NREADS);
    for (unsigned i = 0; i < AGX_PROBE_NREADS; i++) {
        CHECK_STR(agxpwr_rows[i].name, agx_probe_reads[i].name);
        CHECK_EQ(agxpwr_rows[i].gpu_off, agx_probe_reads[i].gpu_off);
        CHECK_EQ(agxpwr_rows[i].width, agx_probe_reads[i].width);
    }
    /* row 0 is the gate word, the same PA as the GFX domain */
    CHECK_EQ(AGXPWR_GPU_WIN + agxpwr_rows[0].gpu_off, AGXPWR_PS_GFX);
}

TEST(extra_rows_are_the_a8_hwq_rows)
{
    static const struct { const char *name; u32 off; u8 width; } x[] = {
        {"fault_addr", 0xd8c8, 64}, {"chip_info_04", 0xd04004, 32}, {"chip_info_0c", 0xd0400c, 32}, {"sgx_d14000", 0xd14000, 32},
    };
    CHECK_EQ(AGXPWR_NROWS, AGXPWR_PROBE_ROWS + 4);
    for (unsigned i = 0; i < 4; i++) {
        CHECK_STR(agxpwr_rows[AGXPWR_PROBE_ROWS + i].name, x[i].name);
        CHECK_EQ(agxpwr_rows[AGXPWR_PROBE_ROWS + i].gpu_off, x[i].off);
        CHECK_EQ(agxpwr_rows[AGXPWR_PROBE_ROWS + i].width, x[i].width);
    }
    /* fault 0x230000d8c0 is row 17 of the driver table, 64-bit (hw-queue A8-HWQ-fix1 C-1) */
    CHECK_STR(agxpwr_rows[17].name, "fault");
    CHECK_EQ(AGXPWR_GPU_WIN + agxpwr_rows[17].gpu_off, 0x230000d8c0ULL);
    CHECK_EQ(AGXPWR_GPU_WIN + agxpwr_rows[18].gpu_off, 0x230000d8c8ULL);
    for (unsigned i = 0; i < AGXPWR_NROWS; i++)
        CHECK(agxpwr_rows[i].gpu_off + agxpwr_rows[i].width / 8 <= AGXPWR_GPU_WIN_LEN);
}

TEST(constants_are_the_drivers)
{
    CHECK_EQ(AGXPWR_GPU_WIN, AGX_GFX_WIN_BASE);
    CHECK_EQ(AGXPWR_PS_GPX, AGX_GFX_WIN_BASE + AGX_PMGR_PS_OFF_GPX);
    CHECK_EQ(AGXPWR_PS_AFR, AGX_GFX_WIN_BASE + AGX_PMGR_PS_OFF_AFR);
    CHECK_EQ(AGXPWR_PS_GFX, AGX_PMGR_GFX_PS_PA);
    CHECK_EQ(AGXPWR_PS_TARGET, AGX_PMGR_PS_TARGET_MASK);
    CHECK_EQ(AGXPWR_PS_ACTUAL, AGX_PMGR_PS_ACTUAL_MASK);
    CHECK_EQ(AGXPWR_PS_AUTO_PM, AGX_PMGR_PS_AUTO_PM);
    CHECK_EQ(AGXPWR_PS_BUSY, AGX_PMGR_PS_BUSY_MASK);
    CHECK_EQ(AGXPWR_PS_KEEP, AGX_PMGR_PS_WRITE_KEEP);
    CHECK_EQ(AGXPWR_PS_CLEAR_APM, AGX_PMGR_PS_CLEAR_AUTO_PM);
    CHECK_EQ(AGXPWR_PS_ON, AGX_PMGR_PS_LEVEL_ON);
    CHECK_EQ(AGXPWR_WAIT_US, AGX_PMGR_PS_WAIT_US);
    CHECK_EQ(AGXPWR_POLL_US, AGX_PMGR_PS_POLL_US);
    /* order AFR, GPX, GFX (agx_power.c agx_pmgr_gfx_domains[0..2]) */
    CHECK_STR(agxpwr_domains[0].name, "afr");
    CHECK_EQ(agxpwr_domains[0].ps, AGXPWR_PS_AFR);
    CHECK_STR(agxpwr_domains[1].name, "gpx");
    CHECK_EQ(agxpwr_domains[1].ps, AGXPWR_PS_GPX);
    CHECK_STR(agxpwr_domains[2].name, "gfx");
    CHECK_EQ(agxpwr_domains[2].ps, AGXPWR_PS_GFX);
}

TEST(write_allowed_only_for_the_three_ps_words)
{
    CHECK(agxpwr_write_allowed(AGXPWR_PS_AFR));
    CHECK(agxpwr_write_allowed(AGXPWR_PS_GPX));
    CHECK(agxpwr_write_allowed(AGXPWR_PS_GFX));
    CHECK(!agxpwr_write_allowed(AGXPWR_PS_CS));
    CHECK(!agxpwr_write_allowed(AGXPWR_PS_GFX + 4));
    CHECK(!agxpwr_write_allowed(AGXPWR_PS_AFR - 4));
    CHECK(!agxpwr_write_allowed(0x230000d800ULL));
    CHECK(!agxpwr_write_allowed(0x2302600044ULL));
    CHECK(!agxpwr_write_allowed(0x2380700000ULL));
    CHECK(!agxpwr_write_allowed(0x2300f04000ULL));
    CHECK(!agxpwr_write_allowed(0));
}

/* ---- the step ------------------------------------------------------------------------------------------------------- */

/* From the live state: ps_gfx is the first read, AFR is written, GPX (on) is not, GFX is written, then the 10 us sgx delay, and only
 * then the GPU window; every row is read once with its width and printed. */
TEST(live_state_powers_afr_then_gfx_and_reads_every_row)
{
    struct fake f;
    u64 pa, v;
    int w_afr, w_gfx, first_gpu = -1, sgx_delay = -1, gfx_on = -1;

    live(&f);
    CHECK_EQ(run(&f), AGXPWR_DONE);
    check_writes_only_ps(&f);
    CHECK_EQ(f.log[0].op, 'r');
    CHECK_EQ(f.log[0].pa, AGXPWR_PS_GFX);
    CHECK_EQ(writes(&f), 2);
    w_afr = nth_write(&f, 0, &pa, &v);
    CHECK_EQ(pa, AGXPWR_PS_AFR);
    CHECK_EQ(v, 0x0000000f);
    w_gfx = nth_write(&f, 1, &pa, &v);
    CHECK_EQ(pa, AGXPWR_PS_GFX);
    CHECK_EQ(v, (0x0f040300u & AGX_PMGR_PS_WRITE_KEEP) | 0xf);
    CHECK_EQ(v, 0x0f04000f);
    CHECK(w_afr < w_gfx);
    /* GPX was read between the two writes and left alone */
    CHECK_EQ(count(&f, 'w', AGXPWR_PS_GPX), 0);
    for (int i = w_afr; i < w_gfx; i++)
        if (f.log[i].op == 'r' && f.log[i].pa == AGXPWR_PS_GPX)
            goto gpx_read;
    CHECK(0);
gpx_read:
    /* the 10 us sgx delay comes after the read that shows GFX on, and before the first GPU-window read */
    for (int i = w_gfx; i < f.n; i++)
        if (gfx_on < 0 && f.log[i].op == 'r' && f.log[i].pa == AGXPWR_PS_GFX && (f.log[i].val & AGXPWR_PS_ACTUAL) == AGXPWR_PS_ACTUAL)
            gfx_on = i;
    for (int i = 0; i < f.n; i++)
        if (first_gpu < 0 && f.log[i].op == 'r' && gpu_window(f.log[i].pa))
            first_gpu = i;
    for (int i = gfx_on; i < first_gpu; i++)
        if (f.log[i].op == 'd') {
            CHECK_EQ(f.log[i].val, AGXPWR_SGX_DELAY_US);
            sgx_delay = i;
        }
    CHECK(gfx_on > w_gfx);
    CHECK(sgx_delay > gfx_on);
    CHECK(first_gpu > sgx_delay);
    for (unsigned r = 0; r < AGXPWR_NROWS; r++) {
        u64 a = AGXPWR_GPU_WIN + agxpwr_rows[r].gpu_off;
        int c = 0;
        for (int i = first_gpu - 1; i < f.n; i++)
            if (f.log[i].op == 'r' && f.log[i].pa == a) {
                c++;
                CHECK_EQ(f.log[i].width, agxpwr_rows[r].width / 8);
            }
        CHECK_EQ(c, 1);
    }
    CHECK(strstr(text, "agxpwr chip_info_0 0x2300d04000 = 0xa0d04000\n") != NULL);
    CHECK(strstr(text, "agxpwr rvbar 0x2302050000 = 0x1122334402050000\n") != NULL);
    CHECK(strstr(text, "agxpwr fault_addr 0x230000d8c8 = 0x112233440000d8c8\n") != NULL);
    CHECK(strstr(text, "agxpwr sgx_d14000 0x2300d14000 = 0xa0d14000\n") != NULL);
    CHECK(strstr(text, "agxpwr afr 0x2300e80100 write 0x00000000 -> 0x0000000f\n") != NULL);
    CHECK(strstr(text, "agxpwr gpx 0x2300e80000 = 0x000000ff on, not written\n") != NULL);
    CHECK(strstr(text, "agxpwr gfx 0x2300e80110 write 0x0f040300 -> 0x0f04000f\n") != NULL);
    CHECK(strstr(text, "agxpwr: done, 22 rows read, domains left on\n") != NULL);
    CHECK_EQ(text[strlen(text) - 1], '\n');
}

TEST(all_three_off_are_powered_afr_gpx_gfx_in_that_order)
{
    struct fake f;
    u64 pa, v;

    live(&f);
    f.ps[W_GPX] = 0x00000300;
    CHECK_EQ(run(&f), AGXPWR_DONE);
    check_writes_only_ps(&f);
    CHECK_EQ(writes(&f), 3);
    nth_write(&f, 0, &pa, &v);
    CHECK_EQ(pa, AGXPWR_PS_AFR);
    nth_write(&f, 1, &pa, &v);
    CHECK_EQ(pa, AGXPWR_PS_GPX);
    CHECK_EQ(v, 0x0000000f);
    nth_write(&f, 2, &pa, &v);
    CHECK_EQ(pa, AGXPWR_PS_GFX);
}

/* each write is followed by polls of its own word 10 us apart until bits 7:4 read 0xf, and the next domain's write comes only after */
TEST(each_wait_polls_its_word_10us_apart_until_on)
{
    struct fake f;
    int w, i, delays = 0;
    u64 pa, v;

    live(&f);
    f.lag[W_AFR] = 5;
    CHECK_EQ(run(&f), AGXPWR_DONE);
    w = nth_write(&f, 0, &pa, &v);
    CHECK_EQ(pa, AGXPWR_PS_AFR);
    for (i = w + 1; i < f.n; i++) {
        if (f.log[i].op == 'd') {
            CHECK_EQ(f.log[i].val, AGXPWR_POLL_US);
            delays++;
            continue;
        }
        CHECK_EQ(f.log[i].op, 'r');
        CHECK_EQ(f.log[i].pa, AGXPWR_PS_AFR);
        if ((f.log[i].val & AGXPWR_PS_ACTUAL) == AGXPWR_PS_ACTUAL)
            break;
    }
    CHECK_EQ(delays, 5);
    CHECK(strstr(text, "agxpwr afr on after 50 us = 0x000000ff\n") != NULL);
}

TEST(stops_if_afr_does_not_come_on)
{
    struct fake f;
    u32 us = 0;

    live(&f);
    f.lag[W_AFR] = -1;
    CHECK_EQ(run(&f), AGXPWR_END_TIMEOUT);
    check_writes_only_ps(&f);
    CHECK_EQ(writes(&f), 1);
    CHECK_EQ(count(&f, 'w', AGXPWR_PS_GFX), 0);
    CHECK_EQ(count(&f, 'w', AGXPWR_PS_GPX), 0);
    CHECK_EQ(count_gpu_window_reads(&f), 0);
    for (int i = 0; i < f.n; i++)
        us += f.log[i].op == 'd' ? (u32)f.log[i].val : 0;
    CHECK_EQ(us, AGXPWR_WAIT_US);
    /* 800 polls and the last read after the deadline */
    CHECK_EQ(count(&f, 'r', AGXPWR_PS_AFR), 1 + 1 + AGXPWR_WAIT_US / AGXPWR_POLL_US + 1);
    CHECK(strstr(text, "agxpwr afr 0x2300e80100 not on after 8000 us = 0x0000000f\n") != NULL);
    CHECK(strstr(text, "agxpwr: stop, afr did not come on; nothing after it written, no GPU window read, domains left as they are\n") != NULL);
}

TEST(stops_if_gfx_does_not_come_on_and_reads_no_gpu_window)
{
    struct fake f;

    live(&f);
    f.lag[W_GFX] = -1;
    CHECK_EQ(run(&f), AGXPWR_END_TIMEOUT);
    check_writes_only_ps(&f);
    CHECK_EQ(count(&f, 'w', AGXPWR_PS_GFX), 1);
    CHECK_EQ(count_gpu_window_reads(&f), 0);
    CHECK(strstr(text, "agxpwr gfx 0x2300e80110 not on after 8000 us = 0x0f04000f\n") != NULL);
}

/* the wait sees GFX on, the re-read after the sgx delay does not: no GPU window read */
TEST(gfx_not_on_at_the_reread_reads_no_gpu_window)
{
    struct fake f;

    live(&f);
    f.drop_gfx_on_sgx_delay = true;
    CHECK_EQ(run(&f), AGXPWR_END_GFX_OFF);
    CHECK_EQ(count_gpu_window_reads(&f), 0);
    CHECK(strstr(text, "agxpwr after ps_gfx 0x2300e80110 = 0x0f04000f\n") != NULL);
    CHECK(strstr(text, "agxpwr: stop, ps_gfx 0x0f04000f bits 7:4 are not 0xf after the domain step; no GPU window read, domains left on\n") != NULL);
}

/* bit 28 set with a target other than 0xf: ApplePMGR panics there, there is no write sequence; nothing of that domain or after it */
TEST(auto_pm_with_target_not_f_is_unresolved_and_writes_nothing)
{
    struct fake f;

    live(&f);
    f.ps[W_AFR] = 0x10000300;
    CHECK_EQ(run(&f), AGXPWR_END_UNRESOLVED);
    CHECK_EQ(writes(&f), 0);
    CHECK_EQ(count_gpu_window_reads(&f), 0);
    CHECK(strstr(text, "agxpwr afr 0x2300e80100 = 0x10000300: auto-PM bit 28 set with target 0x0, no PROVEN write sequence (ApplePMGR panics), UNRESOLVED; afr and the domains after it not switched\n") != NULL);
}

/* bit 28 set with target 0xf: WRITE A clears bit 28 and bits 9:8, wait, then WRITE B = (A & 0xfffffcf0) | 0xf, wait */
TEST(auto_pm_with_target_f_takes_write_a_then_write_b)
{
    struct fake f;
    u64 pa, v, a;

    live(&f);
    f.ps[W_AFR] = 0x1004030f;
    CHECK_EQ(run(&f), AGXPWR_DONE);
    check_writes_only_ps(&f);
    nth_write(&f, 0, &pa, &a);
    CHECK_EQ(pa, AGXPWR_PS_AFR);
    CHECK_EQ(a, 0x1004030fu & AGX_PMGR_PS_CLEAR_AUTO_PM);
    nth_write(&f, 1, &pa, &v);
    CHECK_EQ(pa, AGXPWR_PS_AFR);
    CHECK_EQ(v, (a & AGX_PMGR_PS_WRITE_KEEP) | 0xf);
    nth_write(&f, 2, &pa, &v);
    CHECK_EQ(pa, AGXPWR_PS_GFX);
    CHECK(strstr(text, "agxpwr afr 0x2300e80100 write 0x1004030f -> 0x0004000f (bit 28 cleared, WRITE A)\n") != NULL);
}

/* target and actual 0xf but a busy bit set: mid-transition, written (agx_power_domain_set's rule) */
TEST(a_busy_word_is_written_a_settled_one_is_not)
{
    struct fake f;

    live(&f);
    f.ps[W_GPX] = 0x000004ff;
    CHECK_EQ(run(&f), AGXPWR_DONE);
    CHECK_EQ(count(&f, 'w', AGXPWR_PS_GPX), 1);
    live(&f);
    f.ps[W_AFR] = 0x0004000f | 0xf0;
    f.ps[W_GFX] = 0x0f0400ff;
    CHECK_EQ(run(&f), AGXPWR_DONE);
    CHECK_EQ(writes(&f), 0);
    CHECK_EQ(count_gpu_window_reads(&f), (int)AGXPWR_NROWS - 1); /* row 0 ps_gfx is in the PMGR island */
}

TEST(a_row_fault_stops_the_walk_and_nothing_after_it_is_read)
{
    struct fake f;

    live(&f);
    f.fault_pa = 0x2300d08000ULL; /* uat_enable, row 7 */
    f.fault_kind = 1;
    CHECK_EQ(run(&f), AGXPWR_END_FAULT);
    check_writes_only_ps(&f);
    CHECK_EQ(count(&f, 'r', 0x2300d0401cULL), 1); /* chip_info_5, row 6 */
    CHECK_EQ(count(&f, 'r', 0x2300d08004ULL), 0); /* uat_cfg_j, row 8 */
    CHECK_EQ(count(&f, 'r', 0x2300d14000ULL), 0);
    CHECK_EQ(f.log[f.n - 1].pa, 0x2300d08000ULL);
    CHECK(strstr(text, "agxpwr uat_enable 0x2300d08000 fault esr=0x96000010\n") != NULL);
    CHECK(strstr(text, "agxpwr: stop at row uat_enable, 7 of 22 rows read, domains left on\n") != NULL);
}

TEST(an_serror_stops_the_walk)
{
    struct fake f;

    live(&f);
    f.fault_pa = 0x2302600044ULL; /* asc_cpu_control, row 13 */
    f.fault_kind = 2;
    CHECK_EQ(run(&f), AGXPWR_END_SERROR);
    CHECK_EQ(count(&f, 'r', 0x2302608000ULL), 0);
    CHECK_EQ(f.log[f.n - 1].pa, 0x2302600044ULL);
    CHECK(strstr(text, "agxpwr asc_cpu_control 0x2302600044 serror\n") != NULL);
}

TEST(a_fault_on_a_before_word_writes_nothing)
{
    struct fake f;

    live(&f);
    f.fault_pa = 0x2380708000ULL;
    f.fault_kind = 1;
    CHECK_EQ(run(&f), AGXPWR_END_FAULT);
    CHECK_EQ(writes(&f), 0);
    CHECK_EQ(count_gpu_window_reads(&f), 0);
    CHECK(strstr(text, "agxpwr before ps_die_708000 0x2380708000 fault esr=0x96000010\n") != NULL);
}

TEST(a_fault_on_a_domain_write_stops_before_the_next_domain)
{
    struct fake f;

    live(&f);
    f.ps[W_GPX] = 0x00000300;
    f.fault_pa = AGXPWR_PS_AFR;
    f.fault_kind = 1;
    f.fault_write_only = true;
    CHECK_EQ(run(&f), AGXPWR_END_FAULT);
    CHECK_EQ(writes(&f), 1);
    CHECK_EQ(count(&f, 'w', AGXPWR_PS_GPX), 0);
    CHECK_EQ(count(&f, 'w', AGXPWR_PS_GFX), 0);
    CHECK_EQ(count_gpu_window_reads(&f), 0);
    CHECK_EQ(f.log[f.n - 1].op, 'w');
    CHECK(strstr(text, "agxpwr afr 0x2300e80100 write fault esr=0x96000050\n") != NULL);
}

/* an SError on the very first read (ps_gfx): nothing is written */
TEST(an_serror_on_the_first_read_writes_nothing)
{
    struct fake f;

    live(&f);
    f.fault_pa = AGXPWR_PS_GFX;
    f.fault_kind = 2;
    CHECK_EQ(run(&f), AGXPWR_END_SERROR);
    CHECK_EQ(f.n, 1);
    CHECK(strstr(text, "agxpwr before ps_gfx 0x2300e80110 serror\n") != NULL);
}

TEST(null_callbacks_read_and_write_nothing)
{
    struct fake f;
    struct agxpwr_io io = {&f, f_rd, NULL, f_udelay};
    int end = -1;

    live(&f);
    dbg_agxpwr_run(&io, text, sizeof text, &end);
    CHECK_EQ(end, AGXPWR_END_BAD_IO);
    CHECK_EQ(f.n, 0);
    CHECK(strstr(text, "agxpwr: no io\n") != NULL);
    CHECK_EQ(dbg_agxpwr_run(NULL, text, sizeof text, &end), strlen(text));
    CHECK_EQ(end, AGXPWR_END_BAD_IO);
}

/* a reply room too small for the whole text: nothing is read or written (never a hardware step whose answer cannot be shown) */
TEST(too_small_a_reply_room_touches_nothing)
{
    struct fake f;
    struct agxpwr_io io = {&f, f_rd, f_wr32, f_udelay};
    char small[100];
    size_t n;
    int end = -1;

    live(&f);
    n = dbg_agxpwr_run(&io, small, sizeof small, &end);
    CHECK_EQ(end, AGXPWR_END_BAD_IO);
    CHECK_EQ(f.n, 0);
    CHECK(n < sizeof small);
    CHECK_EQ(n, strlen(small));
    CHECK_EQ(small[n - 1], '\n');
    CHECK_EQ(dbg_agxpwr_run(&io, small, 0, NULL), 0);
    CHECK_EQ(f.n, 0);
}

/* the whole reply of a full run is under AGXPWR_MIN_CAP, and the monitor's reply room (dbg_region.h DBG_RSP_TX_SIZE 0x20000 less the
 * 0x10005-byte packet) is far above it */
TEST(a_full_reply_is_under_the_minimum_room)
{
    struct fake f;

    live(&f);
    f.ps[W_GPX] = 0x00000300;
    run(&f);
    CHECK(strlen(text) < AGXPWR_MIN_CAP);
    CHECK(0x20000 - 0x10005 > AGXPWR_MIN_CAP);
}
