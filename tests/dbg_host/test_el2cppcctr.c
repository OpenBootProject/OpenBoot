// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* cppc_ctr.c: per-vCPU CPPC reference and delivered counters (design-stage2-cppc.md S§6, S§15 B4; ),
 * and the two counter offsets of cppc_reg_read. Times are in ns; the frequencies are T6050 table values
 * (cpuperf_t6050.c, PROVEN /arm-io/pmgr voltage-states22/23/5-sram): M-cluster Nominal 2652, Lowest 1344; P-cluster
 * Lowest 1308, top state 4608. */
#include "dbg_test.h"
#include "cppc_ctr.h"
#include "cppc_model.h"
#include <pthread.h>
#include <string.h>

#define NS_S 1000000000ull
#define NS_MS 1000000ull

static void ctrs16(struct cppc_ctrs *c, u32 nominal, u32 f, u64 now)
{
    u32 nom[16], fr[16];
    for (int i = 0; i < 16; i++) {
        nom[i] = nominal;
        fr[i] = f;
    }
    memset(c, 0xa5, sizeof(*c)); /* init must not depend on a zeroed block */
    cppc_ctr_init(c, 16, nom, fr, now);
}

static void rd(const struct cppc_ctrs *c, u8 cpu, u64 now, u64 *ref, u64 *del)
{
    *ref = *del = 0xdeadbeefULL;
    CHECK(cppc_ctr_read(c, cpu, now, ref, del));
}

TEST(ctr_ratio)
{
    struct cppc_ctrs c;
    u64 r, d;
    ctrs16(&c, 2652, 2652, 5 * NS_S);
    CHECK_EQ(c.n, 16);
    rd(&c, 3, 5 * NS_S, &r, &d);
    CHECK_EQ(r, 0);
    CHECK_EQ(d, 0);
    rd(&c, 3, 6 * NS_S, &r, &d);
    CHECK_EQ(r, 2652000000ull);
    CHECK_EQ(d, 2652000000ull);
    /* a read before the init time does not run backwards */
    rd(&c, 3, 4 * NS_S, &r, &d);
    CHECK_EQ(r, 0);
    CHECK_EQ(d, 0);
}

TEST(ctr_ratio_low)
{
    struct cppc_ctrs c;
    u64 r, d;
    ctrs16(&c, 2652, 1344, 0);
    rd(&c, 0, NS_S, &r, &d);
    CHECK_EQ(r, 2652000000ull);
    CHECK_EQ(d, 1344000000ull);
    CHECK_EQ(d * 2652, r * 1344); /* del / ref = 1344 / 2652 exactly */
    /* the same after a frequency change to the same value folded the first second in */
    cppc_ctr_set_freq(&c, 0, 1344, NS_S);
    rd(&c, 0, 3 * NS_S, &r, &d);
    CHECK_EQ(r, 3 * 2652000000ull);
    CHECK_EQ(d, 3 * 1344000000ull);
    CHECK_EQ(d * 2652, r * 1344);
}

/* cppc_ctr_init takes CPU i's rates from nominal_mhz[i] and f_mhz[i] (T20 review S2, final-review S-7). T6050
 * layout: Nominal 2652 for the M CPUs 0-11 and 2580 for the P CPUs 12-15 (index 4 of each cluster's row in
 * cpuperf_t6050.c), and a granted frequency that differs between neighbours, every value from those rows. A mutant
 * that reads index 0, a cluster index or a neighbour's slot gives at least one CPU a wrong count. */
TEST(ctr_init_per_cpu_rates)
{
    static const u32 nom[16] = {2652, 2652, 2652, 2652, 2652, 2652, 2652, 2652,
                                2652, 2652, 2652, 2652, 2580, 2580, 2580, 2580};
    static const u32 fr[16] = {1344, 1644, 1992, 2304, 2964, 3240, 2652, 3504,
                               3696, 3876, 1644, 1992, 4608, 1308, 2580, 2880};
    struct cppc_ctrs c;
    u64 r, d;
    memset(&c, 0xa5, sizeof(c));
    cppc_ctr_init(&c, 16, nom, fr, 0);
    CHECK_EQ(c.n, 16);
    /* the three CPUs the review names, then every CPU */
    rd(&c, 0, NS_S, &r, &d);
    CHECK_EQ(r, 2652000000ull);
    CHECK_EQ(d, 1344000000ull);
    rd(&c, 6, NS_S, &r, &d);
    CHECK_EQ(r, 2652000000ull);
    CHECK_EQ(d, 2652000000ull);
    rd(&c, 12, NS_S, &r, &d);
    CHECK_EQ(r, 2580000000ull);
    CHECK_EQ(d, 4608000000ull);
    for (u8 i = 0; i < 16; i++) {
        rd(&c, i, NS_S, &r, &d);
        CHECK_EQ(r, (u64)nom[i] * 1000000ull);
        CHECK_EQ(d, (u64)fr[i] * 1000000ull);
    }
}

TEST(ctr_stand_still_in_wfi)
{
    struct cppc_ctrs c;
    u64 r0, d0, r, d, r4, d4;
    ctrs16(&c, 2652, 2652, 0);
    cppc_ctr_wfi_enter(&c, 3, NS_S);
    rd(&c, 3, NS_S, &r0, &d0);
    CHECK_EQ(r0, 2652000000ull);
    CHECK_EQ(d0, 2652000000ull);
    rd(&c, 3, NS_S + 250 * NS_MS, &r, &d);
    CHECK_EQ(r, r0);
    CHECK_EQ(d, d0);
    cppc_ctr_wfi_enter(&c, 3, NS_S + 300 * NS_MS);      /* a second entry changes nothing */
    cppc_ctr_set_freq(&c, 3, 1344, NS_S + 400 * NS_MS); /* a frequency change inside WFI moves nothing */
    rd(&c, 3, NS_S + 500 * NS_MS, &r, &d);
    CHECK_EQ(r, r0);
    CHECK_EQ(d, d0);
    cppc_ctr_wfi_exit(&c, 3, NS_S + 500 * NS_MS);
    rd(&c, 3, NS_S + 500 * NS_MS, &r, &d);
    CHECK_EQ(r, r0);
    CHECK_EQ(d, d0);
    /* after the exit both count again, delivered at the frequency set inside WFI */
    rd(&c, 3, 2 * NS_S + 500 * NS_MS, &r, &d);
    CHECK_EQ(r, r0 + 2652000000ull);
    CHECK_EQ(d, d0 + 1344000000ull);
    cppc_ctr_wfi_exit(&c, 3, 2 * NS_S + 500 * NS_MS); /* a second exit changes nothing */
    rd(&c, 3, 2 * NS_S + 500 * NS_MS, &r, &d);
    CHECK_EQ(r, r0 + 2652000000ull);
    /* another vCPU ran through the whole time */
    rd(&c, 4, 2 * NS_S + 500 * NS_MS, &r4, &d4);
    CHECK_EQ(r4, 2652000000ull * 5 / 2);
    CHECK_EQ(d4, 2652000000ull * 5 / 2);
}

TEST(ctr_monotonic_across_freq_change)
{
    static const u32 f[6] = {4608, 1308, 2580, 1308, 4608, 3180};
    struct cppc_ctrs c;
    u64 pr = 0, pd = 0, r, d, want_d = 0;
    ctrs16(&c, 2580, f[0], 0);
    u64 t = 0, last_change = 0;
    u32 cur = f[0];
    for (int step = 1; step <= 600; step++) {
        t = (u64)step * NS_MS;
        if (step % 100 == 0) {
            u64 r1, d1;
            rd(&c, 12, t, &r1, &d1); /* just before the change: equal to just after it */
            cppc_ctr_set_freq(&c, 12, f[step / 100 % 6], t);
            rd(&c, 12, t, &r, &d);
            CHECK_EQ(r, r1);
            CHECK_EQ(d, d1);
            want_d += (t - last_change) / 1000 * cur;
            last_change = t;
            cur = f[step / 100 % 6];
        }
        rd(&c, 12, t, &r, &d);
        CHECK(r >= pr);
        CHECK(d >= pd);
        pr = r;
        pd = d;
    }
    CHECK_EQ(r, 600 * NS_MS / 1000 * 2580);
    CHECK_EQ(d, want_d);
}

/* A writer time earlier than the last fold counts nothing and does not move last_ns back. */
TEST(ctr_old_writer_time_folds_nothing)
{
    struct cppc_ctrs c;
    u64 r, d;
    ctrs16(&c, 2652, 2652, 0);
    cppc_ctr_set_freq(&c, 5, 1344, 2 * NS_S);
    cppc_ctr_set_freq(&c, 5, 2652, NS_S); /* older time: the rate changes, nothing is counted */
    CHECK_EQ(c.v[5].last_ns, 2 * NS_S);
    rd(&c, 5, 2 * NS_S, &r, &d);
    CHECK_EQ(r, 2 * 2652000000ull);
    CHECK_EQ(d, 2 * 2652000000ull);
    cppc_ctr_wfi_enter(&c, 5, NS_S);
    CHECK_EQ(c.v[5].last_ns, 2 * NS_S);
    rd(&c, 5, 3 * NS_S, &r, &d);
    CHECK_EQ(r, 2 * 2652000000ull);
    cppc_ctr_wfi_exit(&c, 5, 3 * NS_S);
    rd(&c, 5, 4 * NS_S, &r, &d);
    CHECK_EQ(r, 3 * 2652000000ull);
    CHECK_EQ(d, 3 * 2652000000ull);
}

/* Exact accounting over many short segments: a per-segment floor would lose up to one count per event. */
TEST(ctr_remainder_no_drift)
{
    struct cppc_ctrs c;
    u64 r, d;
    ctrs16(&c, 1308, 4608, 0);
    for (u64 i = 1; i <= 100000; i++)
        cppc_ctr_set_freq(&c, 7, 4608, i * 7);
    rd(&c, 7, 700000, &r, &d);
    CHECK_EQ(r, 700000ull * 1308 / 1000); /* 915600; 9 per 7 ns segment would give 900000 */
    CHECK_EQ(d, 700000ull * 4608 / 1000); /* 3225600 */
    /* the same through WFI entries and exits of 1 ns each */
    ctrs16(&c, 1308, 1308, 0);
    for (u64 i = 0; i < 1000; i++) {
        cppc_ctr_wfi_enter(&c, 2, i * 10 + 3);
        cppc_ctr_wfi_exit(&c, 2, i * 10 + 4);
    }
    rd(&c, 2, 10000, &r, &d);
    CHECK_EQ(r, 9000ull * 1308 / 1000); /* 9 of every 10 ns running */
    CHECK_EQ(d, r);
}

/* 100 days without an event at 4608 MHz: dt x f does not fit in 64 bits, the counters do. */
TEST(ctr_long_run_no_overflow)
{
    struct cppc_ctrs c;
    u64 r, d, t = 100ull * 86400 * NS_S;
    ctrs16(&c, 2580, 4608, 0);
    rd(&c, 15, t, &r, &d);
    CHECK_EQ(r, 100ull * 86400 * 2580000000ull);
    CHECK_EQ(d, 100ull * 86400 * 4608000000ull);
    cppc_ctr_set_freq(&c, 15, 1308, t);
    rd(&c, 15, t + NS_S, &r, &d);
    CHECK_EQ(d, 100ull * 86400 * 4608000000ull + 1308000000ull);
}

static struct cppc_ctrs *g_hook_ctrs;
static u64 g_hook_t;
static u32 g_hook_calls, g_hook_bad;
static u64 hook_clock(void)
{
    const struct cppc_vctr *v = &g_hook_ctrs->v[3];
    g_hook_calls++;
    /* the writer reads the clock inside its critical section: lock held, seq odd */
    if (__atomic_load_n(&v->lock, __ATOMIC_RELAXED) == 0 || (__atomic_load_n(&v->seq, __ATOMIC_RELAXED) & 1u) == 0)
        g_hook_bad++;
    return g_hook_t;
}

TEST(ctr_writer_clock_inside)
{
    struct cppc_ctrs c;
    u64 r, d;
    ctrs16(&c, 2652, 2652, 0);
    g_hook_ctrs = &c;
    g_hook_calls = g_hook_bad = 0;
    cppc_ctr_set_clock(&c, hook_clock);
    g_hook_t = 2 * NS_S;
    cppc_ctr_wfi_enter(&c, 3, NS_S); /* the argument is ignored when a clock is set */
    CHECK_EQ(g_hook_calls, 1);
    rd(&c, 3, 3 * NS_S, &r, &d);
    CHECK_EQ(r, 2 * 2652000000ull);
    g_hook_t = 4 * NS_S;
    cppc_ctr_wfi_exit(&c, 3, 0);
    g_hook_t = 5 * NS_S;
    cppc_ctr_set_freq(&c, 3, 1344, 0);
    CHECK_EQ(g_hook_calls, 3);
    CHECK_EQ(g_hook_bad, 0);
    rd(&c, 3, 6 * NS_S, &r, &d);
    CHECK_EQ(r, 4 * 2652000000ull);
    CHECK_EQ(d, 3 * 2652000000ull + 1344000000ull);
    CHECK_EQ(c.v[3].lock, 0);
    CHECK_EQ(c.v[3].seq, 6); /* three writes, each odd then even */
    /* readers never call the clock: they use their argument */
    rd(&c, 3, 7 * NS_S, &r, &d);
    CHECK_EQ(g_hook_calls, 3);
    CHECK_EQ(r, 5 * 2652000000ull);
    /* clearing the clock goes back to the argument */
    cppc_ctr_set_clock(&c, NULL);
    cppc_ctr_wfi_enter(&c, 3, 7 * NS_S);
    CHECK_EQ(g_hook_calls, 3);
    rd(&c, 3, 9 * NS_S, &r, &d);
    CHECK_EQ(r, 5 * 2652000000ull);
}

TEST(ctr_unstable_read_false)
{
    struct cppc_ctrs c;
    u64 r = 7, d = 9;
    ctrs16(&c, 2652, 2652, 0);
    c.v[3].seq = 1; /* a writer that never finishes */
    CHECK(!cppc_ctr_read(&c, 3, NS_S, &r, &d));
    CHECK_EQ(r, 7);
    CHECK_EQ(d, 9);
    c.v[3].seq = 2;
    c.v[3].lock = 1; /* readers never take the lock */
    rd(&c, 3, NS_S, &r, &d);
    CHECK_EQ(r, 2652000000ull);
}

TEST(ctr_bad_args)
{
    struct cppc_ctrs c;
    u64 r = 7, d = 9;
    u32 nom[20], fr[20];
    for (int i = 0; i < 20; i++)
        nom[i] = fr[i] = 2652;
    memset(&c, 0xa5, sizeof(c));
    cppc_ctr_init(&c, 20, nom, fr, 0);
    CHECK_EQ(c.n, 18);
    CHECK(cppc_ctr_read(&c, 17, NS_S, &r, &d)); /* the last block of the window */
    r = 7;
    d = 9;
    CHECK(!cppc_ctr_read(&c, 18, NS_S, &r, &d));
    CHECK(!cppc_ctr_read(NULL, 0, NS_S, &r, &d));
    CHECK(!cppc_ctr_read(&c, 0, NS_S, NULL, &d));
    CHECK(!cppc_ctr_read(&c, 0, NS_S, &r, NULL));
    CHECK_EQ(r, 7);
    CHECK_EQ(d, 9);
    /* writers ignore a CPU outside the block and a NULL block */
    cppc_ctr_wfi_enter(&c, 18, NS_S);
    cppc_ctr_set_freq(&c, 200, 1, NS_S);
    cppc_ctr_wfi_exit(NULL, 0, NS_S);
    cppc_ctr_set_clock(NULL, NULL);
    /* NULL rate arrays read as 0 MHz: the counters stand still */
    memset(&c, 0xa5, sizeof(c));
    cppc_ctr_init(&c, 2, NULL, NULL, 0);
    CHECK_EQ(c.n, 2);
    rd(&c, 1, NS_S, &r, &d);
    CHECK_EQ(r, 0);
    CHECK_EQ(d, 0);
    cppc_ctr_init(NULL, 2, nom, fr, 0);
}

/* ---- concurrency: a frequency writer (and a WFI writer) against a lock-free reader ---- */

static u64 g_clk;
static u64 fake_now(void) { return __atomic_add_fetch(&g_clk, 1000, __ATOMIC_SEQ_CST); }

static const u32 conc_f[5] = {1308, 4608, 2580, 1620, 3984};

struct conc {
    struct cppc_ctrs *c;
    u64 t0;
    int writers_done;
    bool check_time; /* only while nothing stops the counters */
    u64 ok, unstable, bad_mono, bad_time, bad_del;
};

static void *freq_writer(void *arg)
{
    struct conc *k = arg;
    for (u32 i = 0; i < 100000; i++)
        cppc_ctr_set_freq(k->c, 3, conc_f[i % 5], 0);
    __atomic_add_fetch(&k->writers_done, 1, __ATOMIC_RELEASE);
    return NULL;
}

static void *wfi_writer(void *arg)
{
    struct conc *k = arg;
    for (u32 i = 0; i < 50000; i++) {
        cppc_ctr_wfi_enter(k->c, 3, 0);
        cppc_ctr_wfi_exit(k->c, 3, 0);
    }
    __atomic_add_fetch(&k->writers_done, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* Nominal 1308 and every frequency in [1308, 4608], all times multiples of 1000 ns: every consistent snapshot has
 * ref <= del <= ref * 4608 / 1308 exactly, and without WFI ref is exactly 1308 per 1000 ns since t0. */
static void reader(struct conc *k, int nwriters)
{
    u64 pr = 0, pd = 0;
    for (;;) {
        int done = __atomic_load_n(&k->writers_done, __ATOMIC_ACQUIRE);
        u64 now = fake_now(), r, d;
        if (!cppc_ctr_read(k->c, 3, now, &r, &d)) {
            k->unstable++;
        } else {
            u64 after = __atomic_load_n(&g_clk, __ATOMIC_SEQ_CST);
            k->ok++;
            if (r < pr || d < pd)
                k->bad_mono++;
            if (d < r || d * 1308 > r * 4608)
                k->bad_del++;
            if (k->check_time) {
                u64 t_ref = k->t0 + r / 1308 * 1000; /* the time the reference count stands for */
                if (r % 1308 != 0 || t_ref < now || t_ref > after)
                    k->bad_time++;
            }
            pr = r;
            pd = d;
        }
        if (done == nwriters && k->ok >= 1000)
            break;
    }
}

static void run_conc(bool with_wfi)
{
    static struct cppc_ctrs c;
    struct conc k;
    pthread_t w1, w2;
    memset(&k, 0, sizeof(k));
    g_clk = 1000000;
    k.t0 = g_clk;
    k.c = &c;
    k.check_time = !with_wfi;
    ctrs16(&c, 1308, 1308, k.t0);
    cppc_ctr_set_clock(&c, fake_now);
    CHECK_EQ(pthread_create(&w1, NULL, freq_writer, &k), 0);
    if (with_wfi)
        CHECK_EQ(pthread_create(&w2, NULL, wfi_writer, &k), 0);
    reader(&k, with_wfi ? 2 : 1);
    pthread_join(w1, NULL);
    if (with_wfi)
        pthread_join(w2, NULL);
    CHECK(k.ok >= 1000);
    CHECK_EQ(k.bad_mono, 0);
    CHECK_EQ(k.bad_del, 0);
    CHECK_EQ(k.bad_time, 0);
    CHECK_EQ(c.v[3].lock, 0);
    CHECK_EQ(c.v[3].seq, with_wfi ? 2 * 200000 : 2 * 100000); /* no writer section lost or overlapped */
    CHECK_EQ(c.v[3].f_mhz, conc_f[99999 % 5]);
    CHECK(c.v[3].running);
}

TEST(ctr_concurrent_reader) { run_conc(false); }
TEST(ctr_concurrent_two_writers) { run_conc(true); }

/* ---- cppc_reg_read of the two counter offsets ---- */

static void model16(struct cppc_model *m)
{
    struct cppc_cluster cl;
    memset(&cl, 0, sizeof(cl));
    cl.nstates = 5;
    const u32 khz[5] = {1344000, 1644000, 1992000, 2304000, 2652000};
    memcpy(cl.khz, khz, sizeof(khz));
    cl.ceil_idx = cl.max_idx = 4;
    u8 map[16];
    memset(map, 0, sizeof(map));
    cppc_model_init(m, &cl, 1, map, 16);
}

TEST(ctr_counter_regs)
{
    struct cppc_model m;
    struct cppc_ctrs c;
    u64 v = 0, r, d;
    model16(&m);
    ctrs16(&c, 2652, 1344, 0);
    cppc_ctr_set_freq(&c, 2, 2652, 0); /* another CPU's rate must not show in CPU 3's block */
    CHECK_EQ(cppc_reg_read(&m, &c, 2 * NS_S, 3 * CPPC_CPU_STRIDE + CPPC_REF_CTR, 8, &v), CPPC_OK);
    CHECK_EQ(v, 2 * 2652000000ull);
    CHECK_EQ(cppc_reg_read(&m, &c, 2 * NS_S, 3 * CPPC_CPU_STRIDE + CPPC_DEL_CTR, 8, &v), CPPC_OK);
    CHECK_EQ(v, 2 * 1344000000ull);
    rd(&c, 3, 2 * NS_S, &r, &d);
    CHECK_EQ(d, v);
    CHECK_EQ(cppc_reg_read(&m, &c, 2 * NS_S, 2 * CPPC_CPU_STRIDE + CPPC_DEL_CTR, 8, &v), CPPC_OK);
    CHECK_EQ(v, 2 * 2652000000ull);
    /* width 4 on either counter, either half, faults */
    v = 5;
    CHECK_EQ(cppc_reg_read(&m, &c, 2 * NS_S, 3 * CPPC_CPU_STRIDE + CPPC_REF_CTR, 4, &v), CPPC_FAULT);
    CHECK_EQ(cppc_reg_read(&m, &c, 2 * NS_S, 3 * CPPC_CPU_STRIDE + CPPC_REF_CTR + 4, 4, &v), CPPC_FAULT);
    CHECK_EQ(cppc_reg_read(&m, &c, 2 * NS_S, 3 * CPPC_CPU_STRIDE + CPPC_DEL_CTR, 4, &v), CPPC_FAULT);
    CHECK_EQ(cppc_reg_read(&m, &c, 2 * NS_S, 3 * CPPC_CPU_STRIDE + CPPC_DEL_CTR + 4, 4, &v), CPPC_FAULT);
    CHECK_EQ(v, 5);
    /* a write stays ignored and counted */
    CHECK_EQ(cppc_reg_write(&m, 3 * CPPC_CPU_STRIDE + CPPC_REF_CTR, 8, 1), CPPC_OK);
    CHECK_EQ(m.ctr.ro_writes, 1);
    CHECK_EQ(cppc_reg_read(&m, &c, 2 * NS_S, 3 * CPPC_CPU_STRIDE + CPPC_REF_CTR, 8, &v), CPPC_OK);
    CHECK_EQ(v, 2 * 2652000000ull);
    /* the counters stand still in WFI through the register too */
    cppc_ctr_wfi_enter(&c, 3, 2 * NS_S);
    CHECK_EQ(cppc_reg_read(&m, &c, 9 * NS_S, 3 * CPPC_CPU_STRIDE + CPPC_REF_CTR, 8, &v), CPPC_OK);
    CHECK_EQ(v, 2 * 2652000000ull);
    /* an unstable snapshot asks the caller to re-execute the access; other registers are unaffected */
    c.v[3].seq = 3;
    CHECK_EQ(cppc_reg_read(&m, &c, 9 * NS_S, 3 * CPPC_CPU_STRIDE + CPPC_DEL_CTR, 8, &v), CPPC_RETRY);
    CHECK_EQ(cppc_reg_read(&m, &c, 9 * NS_S, 3 * CPPC_CPU_STRIDE + CPPC_GUARANTEED, 4, &v), CPPC_OK);
    CHECK_EQ(v, 2652);
    /* without a counter block, or for a CPU the block does not hold, the counters read 0 */
    CHECK_EQ(cppc_reg_read(&m, NULL, 9 * NS_S, 3 * CPPC_CPU_STRIDE + CPPC_DEL_CTR, 8, &v), CPPC_OK);
    CHECK_EQ(v, 0);
    u32 nom[4] = {2652, 2652, 2652, 2652};
    cppc_ctr_init(&c, 4, nom, nom, 0);
    v = 5;
    CHECK_EQ(cppc_reg_read(&m, &c, 9 * NS_S, 5 * CPPC_CPU_STRIDE + CPPC_REF_CTR, 8, &v), CPPC_OK);
    CHECK_EQ(v, 0);
    CHECK_EQ(cppc_reg_read(&m, &c, 9 * NS_S, 3 * CPPC_CPU_STRIDE + CPPC_REF_CTR, 8, &v), CPPC_OK);
    CHECK_EQ(v, 9 * 2652000000ull);
}
