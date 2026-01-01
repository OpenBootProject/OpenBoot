// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The UMD's completion wait (agxumd_kwait.h) over a fake kernel: kernel wait satisfied, timeouts, failing signal/wait, the spin fallback and its 10 s bound. */
#include <string.h>
#include "agx_test.h"
#include "agxumd_kwait.h"

struct fake {
    uint64_t word;              /* the KMD's completion word */
    uint64_t now;
    int signal_rc, wait_rc;     /* signal: 0 ok; wait: 1 reached, 0 timeout, <0 error */
    int word_on_wait;           /* the wait sets the word to this value when > 0 (the KMD finishing while the thread sleeps) */
    int word_on_yield;          /* the word reaches nsub after this many yields + sleeps of the spin (0 = never) */
    unsigned signals, waits, yields, sleeps;
    uint64_t sig_value;
    uint64_t nsub;
};

static int op_signal(void *c, uint64_t v) { struct fake *f = c; f->signals++; f->sig_value = v; return f->signal_rc; }
static int op_wait(void *c, uint64_t v, uint32_t ms)
{
    struct fake *f = c;
    (void)v;
    f->waits++;
    f->now += f->wait_rc == 0 ? ms : 1;
    if (f->word_on_wait)
        f->word = f->nsub;
    return f->wait_rc;
}
static uint64_t op_now(void *c) { struct fake *f = c; return f->now += 0; }
static void op_yield(void *c)
{
    struct fake *f = c;
    f->yields++;
    if (f->word_on_yield && f->yields + f->sleeps >= (unsigned)f->word_on_yield)
        f->word = f->nsub;
}
static void op_sleep(void *c)
{
    struct fake *f = c;
    f->sleeps++;
    f->now += 1;
    if (f->word_on_yield && f->yields + f->sleeps >= (unsigned)f->word_on_yield)
        f->word = f->nsub;
}

static struct agx_kwait_ops ops_for(struct fake *f)
{
    struct agx_kwait_ops o = {f, op_signal, op_wait, op_now, op_yield, op_sleep};
    return o;
}

static struct fake mk(uint64_t nsub)
{
    struct fake f;
    memset(&f, 0, sizeof f);
    f.nsub = nsub;
    f.wait_rc = 1;
    return f;
}

TEST(a_word_that_is_already_there_needs_no_kernel_call) {
    struct fake f = mk(5);
    struct agx_kwait w = {.enabled = 1};
    struct agx_kwait_ops o = ops_for(&f);
    int how = -1;

    f.word = 5;
    CHECK_EQ(agx_kwait_complete(&w, &o, &f.word, 5, 5, &how), 1);
    CHECK_EQ(f.signals, 0);
    CHECK_EQ(f.waits, 0);
    CHECK_EQ(how, 0);
}

TEST(the_kernel_wait_signals_the_fence_with_the_context_count_and_is_satisfied) {
    struct fake f = mk(7);
    struct agx_kwait w = {.enabled = 1};
    struct agx_kwait_ops o = ops_for(&f);
    int how = -1;

    f.word_on_wait = 1;
    CHECK_EQ(agx_kwait_complete(&w, &o, &f.word, 7, 3, &how), 1);
    CHECK_EQ(f.signals, 1);
    CHECK_EQ(f.sig_value, 3);
    CHECK_EQ(f.waits, 1);
    CHECK_EQ(f.yields, 0); /* no spin at all */
    CHECK_EQ(how, 1);
    CHECK_EQ(w.kernel_hits, 1);
    CHECK(w.enabled);
}

TEST(a_kernel_wait_that_returns_before_the_word_is_finished_by_the_spin) {
    struct fake f = mk(2);
    struct agx_kwait w = {.enabled = 1};
    struct agx_kwait_ops o = ops_for(&f);
    int how = -1;

    f.word_on_yield = 40; /* 2000 plain rounds, then yields (inside the 50 ms grace) */
    CHECK_EQ(agx_kwait_complete(&w, &o, &f.word, 2, 2, &how), 1);
    CHECK_EQ(how, 2);
    CHECK(f.yields >= 1);
    CHECK(w.enabled);
}

TEST(a_fence_that_never_fires_with_the_word_done_drops_the_kernel_wait_after_two_times) {
    struct fake f = mk(1);
    struct agx_kwait w = {.enabled = 1};
    struct agx_kwait_ops o = ops_for(&f);
    int how;

    f.wait_rc = 0;      /* timeout */
    f.word_on_wait = 1; /* but the KMD finished meanwhile */
    how = 0; f.word = 0; f.nsub = 1;
    CHECK_EQ(agx_kwait_complete(&w, &o, &f.word, 1, 1, &how), 1);
    CHECK(w.enabled);
    CHECK_EQ(w.broken, 1);
    f.word = 1;
    f.nsub = 2;
    CHECK_EQ(agx_kwait_complete(&w, &o, &f.word, 2, 2, &how), 1);
    CHECK(!w.enabled);
    CHECK_EQ(w.broken, 2);
    f.nsub = 3;
    f.word_on_wait = 0;
    f.word_on_yield = 1;
    f.waits = 0;
    CHECK_EQ(agx_kwait_complete(&w, &o, &f.word, 3, 3, &how), 1); /* the spin only now */
    CHECK_EQ(f.waits, 0);
    CHECK_EQ(how, 0);
}

TEST(a_slow_job_that_outlives_one_kernel_wait_timeout_does_not_drop_it) {
    struct fake f = mk(1);
    struct agx_kwait w = {.enabled = 1};
    struct agx_kwait_ops o = ops_for(&f);
    int how;

    f.wait_rc = 0;       /* timeout with the word still missing */
    f.word_on_yield = 5000;
    CHECK_EQ(agx_kwait_complete(&w, &o, &f.word, 1, 1, &how), 1);
    CHECK(w.enabled);
    CHECK_EQ(w.broken, 0);
}

TEST(a_failing_signal_or_wait_switches_the_kernel_wait_off_and_the_spin_completes) {
    struct fake f = mk(1);
    struct agx_kwait w = {.enabled = 1};
    struct agx_kwait_ops o = ops_for(&f);
    int how;

    f.signal_rc = -1;
    f.word_on_yield = 1;
    CHECK_EQ(agx_kwait_complete(&w, &o, &f.word, 1, 1, &how), 1);
    CHECK(!w.enabled);
    CHECK_EQ(f.waits, 0);
    f = mk(1);
    w.enabled = 1;
    f.wait_rc = -1;
    f.word_on_yield = 1;
    CHECK_EQ(agx_kwait_complete(&w, &o, &f.word, 1, 1, &how), 1);
    CHECK(!w.enabled);
}

TEST(the_switch_off_is_the_old_spin_and_a_missing_word_gives_up_after_ten_seconds) {
    struct fake f = mk(9);
    struct agx_kwait w = {.enabled = 0};
    struct agx_kwait_ops o = ops_for(&f);
    int how = -1;

    CHECK_EQ(agx_kwait_complete(&w, &o, &f.word, 9, 9, &how), 0);
    CHECK_EQ(f.signals, 0);
    CHECK_EQ(f.waits, 0);
    CHECK(f.now >= 10000);
    CHECK(f.yields > 0 && f.sleeps > 0); /* yields first, then Sleep(1) */
}

/* D3D11-SUBMIT-PRESENT.md (agx-int-150): dxgkrnl signalled the fence (a device the runtime had removed: SubmitCommandCB skipped, MarkDeviceAsError signals the fences) but agxkmd never wrote the
 * word.  The wait ends after the short grace, not the 10 s bound, and says so (*how 3) */
TEST(a_signalled_fence_without_the_word_ends_after_the_grace_not_10_s)
{
    struct fake f = mk(1);
    struct agx_kwait w = {.enabled = 1};
    struct agx_kwait_ops o = ops_for(&f);
    int how = -1;

    f.wait_rc = 1;       /* the fence reached the value */
    CHECK_EQ(agx_kwait_complete(&w, &o, &f.word, 1, 1, &how), 0);
    CHECK_EQ(how, 3);
    CHECK_EQ(w.kernel_hits, 1);
    CHECK(f.now < 1000);                                  /* well under the 10 s bound (fake ms) */
    CHECK(f.now >= AGX_KWAIT_FENCE_GRACE_MS);
    CHECK(w.enabled);                                     /* the kernel wait itself worked: not dropped */
}

TEST(a_word_that_arrives_within_the_grace_still_completes)
{
    struct fake f = mk(4);
    struct agx_kwait w = {.enabled = 1};
    struct agx_kwait_ops o = ops_for(&f);
    int how = -1;

    f.wait_rc = 1;
    f.word_on_yield = 90;   /* 64 yields + 26 one-ms sleeps: inside the 50 ms grace */
    CHECK_EQ(agx_kwait_complete(&w, &o, &f.word, 4, 4, &how), 1);
    CHECK_EQ(how, 2);
}

/* CPUBURN.md: the fallback spin is bounded: the plain reads, at most AGX_KWAIT_YIELD_ROUNDS yields, then the thread only sleeps (no busy wait for the 10 s bound) */
TEST(the_spin_yields_a_bounded_number_of_times_then_sleeps)
{
    struct fake f = mk(9);
    struct agx_kwait w = {.enabled = 0};
    struct agx_kwait_ops o = ops_for(&f);
    int how = -1;

    CHECK_EQ(agx_kwait_complete(&w, &o, &f.word, 9, 9, &how), 0);
    CHECK(f.yields <= AGX_KWAIT_YIELD_ROUNDS);
    CHECK(f.sleeps >= 10000 - 1);
}

