// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* BURSTFLOOR K3 (core/agx_burstfloor.h): the burst policy of the submission thread (raise on a job, drop after BurstHoldMs with no job in flight), driven through the same GPUFLOOR writer
 * (agx_gpu_perf_floor_rt) over a scripted config block, the way wddm/agx_wddm.c does it. */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "agx_test.h"
#include "fake_os.h"
#include "agx_gpu.h"
#include "agx_knob.h"
#include "agx_burstfloor.h"

static fake_os f;
static struct agx_gpu g;
static uint8_t cbuf[0x2000] __attribute__((aligned(64)));
static unsigned cfg_cleans;

static uint32_t xfer(void) { return agx_dvfs_get32(cbuf, AGX_DVFS_CFG_DL_XFER); }

static void on_clean(fake_os *ff, const void *va, size_t bytes)
{
    (void)ff;
    (void)bytes;
    if ((const uint8_t *)va == cbuf + (AGX_DVFS_CFG_DL_XFER & ~63u))
        cfg_cleans++;
}

static void setup(void)
{
    fake_os_init(&f);
    f.on_clean = on_clean;
    memset(&g, 0, sizeof g);
    g.dev.os = &f.os;
    g.fw.res[AGX_FWRES_CFG].va = cbuf;
    g.fw.params.pwr.max_state = 13;
    memset(cbuf, 0, sizeof cbuf);
    cfg_cleans = 0;
}

/* what agx_wddm_bf_do does with the policy's answer */
static unsigned writes, last_act;
static void do_act(unsigned act, uint32_t floor_now, uint32_t const_floor)
{
    uint32_t b[2];

    last_act = act;
    if (act == AGX_BF_NONE)
        return;
    if (act == AGX_BF_DROP && const_floor != 0)
        return;
    (void)agx_gpu_perf_floor_rt(&g, act == AGX_BF_RAISE ? floor_now : 0, b);
    writes++;
}
static void job(struct agx_bf *b, uint32_t floor, uint32_t cf) { do_act(agx_bf_job_start(b, floor, cf), b->floor, cf); }
static void idle(struct agx_bf *b, uint32_t floor, uint32_t hold, uint64_t now, uint32_t cf) { do_act(agx_bf_queue_empty(b, floor, hold, now), floor, cf); }

TEST(knob_off_never_writes_nor_asks_for_a_timeout)
{
    struct agx_bf b = {0};

    setup();
    writes = 0;
    for (uint64_t t = 0; t < 1000; t += 3) {
        job(&b, 0, 0);
        idle(&b, 0, 0, t, 0);
        CHECK_EQ(agx_bf_wait_ms(&b, 0, t), 0);
    }
    CHECK_EQ(writes, 0);
    CHECK_EQ(cfg_cleans, 0);
    CHECK_EQ(xfer(), 0);
    CHECK_EQ(b.n_raise, 0);
}

TEST(first_job_raises_once_then_thousands_of_jobs_write_nothing)
{
    struct agx_bf b = {0};

    setup();
    writes = 0;
    job(&b, 13, 0);
    CHECK_EQ(last_act, AGX_BF_RAISE);
    CHECK_EQ(xfer(), 1300);
    CHECK_EQ(writes, 1);
    for (int i = 0; i < 5000; i++) {
        job(&b, 13, 0);
        CHECK_EQ(last_act, AGX_BF_NONE);
    }
    CHECK_EQ(writes, 1); /* no per-submit cost once raised: no write, no cache maintenance */
    CHECK_EQ(cfg_cleans, 2); /* the writer's two cleans of the one write */
    CHECK_EQ(b.n_raise, 1);
}

TEST(drop_after_the_hold_with_no_job_default_100_ms)
{
    struct agx_bf b = {0};

    setup();
    writes = 0;
    job(&b, 13, 0);
    idle(&b, 13, 0, 1000, 0); /* the queue ran empty at t = 1000 */
    CHECK_EQ(last_act, AGX_BF_NONE);
    CHECK_EQ(xfer(), 1300);
    CHECK_EQ(agx_bf_wait_ms(&b, 0, 1000), 100);
    CHECK_EQ(agx_bf_wait_ms(&b, 0, 1060), 40);
    idle(&b, 13, 0, 1099, 0);
    CHECK_EQ(last_act, AGX_BF_NONE);
    CHECK_EQ(xfer(), 1300);
    idle(&b, 13, 0, 1100, 0); /* the timeout wake */
    CHECK_EQ(last_act, AGX_BF_DROP);
    CHECK_EQ(xfer(), 0);
    CHECK_EQ(b.n_drop, 1);
    CHECK_EQ(agx_bf_wait_ms(&b, 0, 1100), 0); /* nothing raised: the thread waits without a timeout again */
    idle(&b, 13, 0, 1200, 0);
    CHECK_EQ(last_act, AGX_BF_NONE); /* never a second drop */
    CHECK_EQ(writes, 2);
}

TEST(a_job_inside_the_hold_restarts_the_hold)
{
    struct agx_bf b = {0};

    setup();
    writes = 0;
    job(&b, 7, 0);
    idle(&b, 7, 200, 0, 0);
    job(&b, 7, 0); /* t = 150: a new job */
    idle(&b, 7, 200, 150, 0); /* empty again: the hold counts from here */
    idle(&b, 7, 200, 349, 0);
    CHECK_EQ(last_act, AGX_BF_NONE);
    CHECK_EQ(xfer(), 700);
    idle(&b, 7, 200, 350, 0);
    CHECK_EQ(last_act, AGX_BF_DROP);
    CHECK_EQ(xfer(), 0);
    CHECK_EQ(writes, 2); /* one raise, one drop for the whole burst */
    job(&b, 7, 0); /* the next burst raises again */
    CHECK_EQ(last_act, AGX_BF_RAISE);
    CHECK_EQ(xfer(), 700);
}

TEST(hold_is_clamped_and_zero_means_100)
{
    CHECK_EQ(agx_bf_hold(0), 100);
    CHECK_EQ(agx_bf_hold(1), AGX_BF_HOLD_MIN);
    CHECK_EQ(agx_bf_hold(19), AGX_BF_HOLD_MIN);
    CHECK_EQ(agx_bf_hold(250), 250);
    CHECK_EQ(agx_bf_hold(5000), 5000);
    CHECK_EQ(agx_bf_hold(99999), 5000);
}

TEST(a_lower_floor_is_the_same_writer_with_a_smaller_word)
{
    struct agx_bf b = {0};

    setup();
    job(&b, 7, 0); /* P7 1084 MHz */
    CHECK_EQ(xfer(), 700);
    job(&b, 13, 0); /* the knob moved while raised: written once at the new level */
    CHECK_EQ(last_act, AGX_BF_RAISE);
    CHECK_EQ(xfer(), 1300);
    job(&b, 13, 0);
    CHECK_EQ(last_act, AGX_BF_NONE);
}

TEST(knob_back_to_0_drops_at_the_next_empty_queue_without_waiting_for_the_hold)
{
    struct agx_bf b = {0};

    setup();
    job(&b, 13, 0);
    idle(&b, 0, 0, 5, 0);
    CHECK_EQ(last_act, AGX_BF_DROP);
    CHECK_EQ(xfer(), 0);
    job(&b, 0, 0);
    CHECK_EQ(last_act, AGX_BF_NONE);
}

TEST(a_constant_floor_wins_the_burst_policy_neither_raises_nor_zeroes_it)
{
    struct agx_bf b = {0};
    uint32_t bb[2];

    setup();
    (void)agx_gpu_perf_floor_rt(&g, 13, bb); /* PerfFloorRt 13 */
    writes = 0;
    job(&b, 7, 13);
    CHECK_EQ(last_act, AGX_BF_NONE);
    CHECK_EQ(xfer(), 1300);
    CHECK_EQ(writes, 0);
    /* the constant floor appears while the burst is raised: the drop must not write 0 over it */
    setup();
    job(&b, 7, 0);
    CHECK_EQ(xfer(), 700);
    (void)agx_gpu_perf_floor_rt(&g, 13, bb);
    idle(&b, 7, 0, 10, 13);
    idle(&b, 7, 0, 10 + 100, 13);
    CHECK_EQ(last_act, AGX_BF_DROP);
    CHECK_EQ(xfer(), 1300);
}

TEST(a_reset_makes_the_next_job_raise_again)
{
    struct agx_bf b = {0};

    setup();
    job(&b, 13, 0);
    b.raised = 0; /* agx_wddm_bf_job: bf_reset after a PerfFloorRt write or a recovery */
    agx_dvfs_put32(cbuf, AGX_DVFS_CFG_DL_XFER, 0); /* a recovery rewrote cfg */
    job(&b, 13, 0);
    CHECK_EQ(last_act, AGX_BF_RAISE);
    CHECK_EQ(xfer(), 1300);
}

TEST(a_reset_with_no_next_job_still_drops_after_the_hold)
{
    struct agx_bf b = {0};

    /* GPUBURST-REVIEW: a recovery (or a PerfFloorRt 0 write racing a RAISE) between the last job and the empty queue: the glue keeps `raised` at the empty queue, so the hold ends in a DROP that writes 0 */
    setup();
    job(&b, 7, 0);
    CHECK_EQ(xfer(), 700);
    idle(&b, 7, 0, 10, 0);
    idle(&b, 7, 0, 10 + 100, 0);
    CHECK_EQ(last_act, AGX_BF_DROP);
    CHECK_EQ(xfer(), 0);
    /* the same with BurstFloor set to 0 in between: dropped at the first empty queue */
    setup();
    job(&b, 13, 0);
    idle(&b, 0, 0, 20, 0);
    CHECK_EQ(last_act, AGX_BF_DROP);
    CHECK_EQ(xfer(), 0);
}

TEST(wait_timeout_is_never_zero_while_raised_and_the_word_follows_the_state_clamp)
{
    struct agx_bf b = {0};

    setup();
    job(&b, 99 > 13 ? 13 : 99, 0);
    CHECK(agx_bf_wait_ms(&b, 0, 0) >= 1);
    idle(&b, 13, 0, 0, 0);
    CHECK(agx_bf_wait_ms(&b, 0, 5000) >= 1); /* overdue: wake at once */
}

/* the glue text: the policy is wired at the job boundaries only, behind the knob, with the transitions in PerfLedger */
static char *slurp_f(const char *p)
{
    FILE *fp = fopen(p, "rb");
    long n;
    char *s;

    if (!fp)
        return NULL;
    fseek(fp, 0, SEEK_END);
    n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    s = malloc((size_t)n + 1);
    if (s && fread(s, 1, (size_t)n, fp) != (size_t)n) {
        free(s);
        s = NULL;
    }
    if (s)
        s[n] = 0;
    fclose(fp);
    return s;
}

static int before_f(const char *t, const char *a, const char *b)
{
    const char *pa = strstr(t, a), *pb = strstr(t, b);

    return pa && pb && pa < pb;
}

TEST(glue_wires_burst_floor_behind_the_knob_at_job_start_idle_and_thread_end)
{
    char *s = slurp_f("../../win/gpu/agxkmd/wddm/agx_wddm.c");
    char *aux = slurp_f("../../win/gpu/agxkmd/wddm/agx_wddm_aux.c");

    CHECK(s && aux);
    CHECK(aux && strstr(aux, "{L\"BurstFloor\", offsetof(struct agx_params, burst_floor)}") && strstr(aux, "{L\"BurstHoldMs\", offsetof(struct agx_params, burst_hold_ms)}") &&
          strstr(aux, "p->burst_floor = p->burst_hold_ms = 0;"));
    CHECK(s && strstr(s, "if (a->g.burst_floor != 0 || a->bf.raised)\n                    agx_wddm_bf_job(a);") != NULL); /* default off: a load and a branch, no call */
    CHECK(s && before_f(s, "agx_wddm_bf_job(a); /* BURSTFLOOR", "st = agx_wddm_run_req(a, (AGX_CONTEXT *)rq.ctx"));
    CHECK(s && strstr(s, "if (a->bf.raised)\n                    agx_wddm_bf_idle(a);") != NULL);
    CHECK(s && strstr(s, "a->bf.raised ? agx_bf_wait_ms(") != NULL); /* a timeout only while raised */
    CHECK(s && strstr(s, "PL burst v1") != NULL && strstr(s, "if (a->g.perf_ledger)\n        agx_log(&a->os.os, \"agxkmd: PL burst v1") != NULL);
    CHECK(s && strstr(s, "w = agx_gpu_perf_floor_rt(&a->g, want, b);") != NULL); /* the existing GPUFLOOR writer, no second one */
    CHECK(s && strstr(s, "t.burst_floor = &a->g.burst_floor;") != NULL && strstr(s, "a->g.burst_floor = (uint32_t)a->prm.burst_floor;") != NULL);
    CHECK(s && strstr(s, "a->gf_floor_written = act == AGX_BF_RAISE || a->g.perf_floor_rt != 0;") != NULL); /* stop_hw_locked writes the 0 back */
    { /* GPUBURST-REVIEW: the empty-queue path never forgets a raised floor (bf_reset is consumed only by the job path) */
        const char *i = s ? strstr(s, "static void agx_wddm_bf_idle(AGX_ADAPTER *a)\n{") : NULL;
        const char *e = i ? strstr(i, "\n}\n") : NULL;

        CHECK(i && e);
        if (i && e) {
            const char *r = strstr(i, "bf_reset");
            const char *z = strstr(i, "bf.raised = 0");
            CHECK(r == NULL || r > e);
            CHECK(z == NULL || z > e);
        }
    }
    free(s);
    free(aux);
}
