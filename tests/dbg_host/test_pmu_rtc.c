// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The PMU RTC reader core (src/pmu_rtc.c) over a fake PMU and a fake generic counter. */
#include "dbg_test.h"
#include "pmu_rtc.h"

#define HZ 24000000ULL

struct fake {
    u64 now;           /* the generic counter */
    u64 up_hz;         /* the upcount rate */
    u64 up0;           /* the upcount at counter 0 */
    u64 offset_raw;    /* the 6 bytes at 0x2100 */
    int fail_read;     /* the n-th read (1-based) fails; 0: none */
    int reads;
    u64 read_cost;     /* counter ticks one read takes */
    int offset_reads;
    int regress_read;  /* the n-th read (1-based) returns regress_up instead; 0: none */
    u64 regress_up;
};

static u64 f_counter(void *c) { return ((struct fake *)c)->now; }

static void f_wait(void *c, u64 ticks) { ((struct fake *)c)->now += ticks; }

static void f_wait_nothing(void *c, u64 ticks) { (void)c; (void)ticks; }

static int f_read(void *c, u16 reg, u64 *raw)
{
    struct fake *f = c;

    f->reads++;
    if (f->fail_read == f->reads)
        return -1;
    f->now += f->read_cost / 2; /* the PMU latches in the middle of the transaction */
    if (reg == PMU_RTC_REG_UPCOUNT) {
        *raw = f->up0 + f->now * f->up_hz / HZ;
        if (f->regress_read == f->reads)
            *raw = f->regress_up;
    } else if (reg == PMU_RTC_REG_OFFSET) {
        f->offset_reads++;
        *raw = f->offset_raw;
    } else
        return -1;
    f->now += f->read_cost - f->read_cost / 2;
    return 0;
}

static struct fake mk(u64 up_hz)
{
    struct fake f = {.now = 1000000, .up_hz = up_hz, .up0 = 913371323716ULL, .offset_raw = 58324210322098ULL, .read_cost = 24000};
    return f;
}

static int run(struct fake *f, struct pmu_rtc_sample *s)
{
    struct pmu_rtc_ops ops = {f_read, f_counter, f_wait, HZ, f};
    return pmu_rtc_acquire(&ops, s);
}

TEST(rate_65536_is_halved) {
    struct fake f = mk(65536);
    struct pmu_rtc_sample s = {0};

    CHECK_EQ(run(&f, &s), 0);
    CHECK_EQ(s.shift, 1);
    CHECK(s.rate_hz > 65000 && s.rate_hz < 66000);
    /* the scaled upcount is the 65536 Hz one at the sample instant, halved */
    CHECK_EQ(s.upcount, (913371323716ULL + s.counter * 65536 / HZ) >> 1);
    CHECK_EQ(s.offset, 58324210322098LL);
}

TEST(rate_32768_is_kept) {
    struct fake f = mk(32768);
    struct pmu_rtc_sample s = {0};

    CHECK_EQ(run(&f, &s), 0);
    CHECK_EQ(s.shift, 0);
    CHECK_EQ(s.upcount, 913371323716ULL + s.counter * 32768 / HZ);
}

TEST(counter_is_the_middle_of_the_second_read) {
    struct fake f = mk(65536);
    struct pmu_rtc_sample s = {0};

    f.read_cost = 24000; /* 1 ms */
    CHECK_EQ(run(&f, &s), 0);
    /* read 1 at 1.0e6..+24000, wait 1.2e6, read 2 starts at 2224000 and latches 12000 in */
    CHECK_EQ(s.counter, 1000000 + 24000 + 1200000 + 12000);
}

TEST(neither_rate_class_is_refused) {
    struct fake f = mk(1000);
    struct pmu_rtc_sample s = {.upcount = 7};

    CHECK_EQ(run(&f, &s), -PMU_RTC_ERR_RATE);
    CHECK_EQ(s.upcount, 7); /* untouched on failure */
    f = mk(200000);
    CHECK_EQ(run(&f, &s), -PMU_RTC_ERR_RATE);
}

TEST(a_stuck_upcount_is_refused) {
    struct fake f = mk(0);
    struct pmu_rtc_sample s;

    CHECK_EQ(run(&f, &s), -PMU_RTC_ERR_RATE);
}

TEST(a_failed_read_is_refused_wherever_it_happens) {
    struct pmu_rtc_sample s;

    for (int n = 1; n <= 3; n++) {
        struct fake f = mk(65536);
        f.fail_read = n;
        CHECK_EQ(run(&f, &s), -PMU_RTC_ERR_READ);
    }
}

TEST(only_two_upcount_reads_and_one_offset_read) {
    struct fake f = mk(65536);
    struct pmu_rtc_sample s;

    CHECK_EQ(run(&f, &s), 0);
    CHECK_EQ(f.reads, 3);
    CHECK_EQ(f.offset_reads, 1);
}

TEST(upcount_wider_than_47_bits_is_refused) {
    struct fake f = mk(65536);
    struct pmu_rtc_sample s;

    f.up0 = 1ULL << 47;
    CHECK_EQ(run(&f, &s), -PMU_RTC_ERR_RANGE);
}

TEST(negative_offset_is_sign_extended) {
    struct fake f = mk(65536);
    struct pmu_rtc_sample s;

    f.offset_raw = 0xFFFFFFFFFFFFULL;
    CHECK_EQ(run(&f, &s), 0);
    CHECK_EQ(s.offset, -1);
}

TEST(no_counter_frequency_is_refused) {
    struct fake f = mk(65536);
    struct pmu_rtc_sample s;
    struct pmu_rtc_ops ops = {f_read, f_counter, f_wait, 0, &f};

    CHECK_EQ(pmu_rtc_acquire(&ops, &s), -PMU_RTC_ERR_RATE);
    CHECK_EQ(f.reads, 0);
}

TEST(an_upcount_that_goes_backwards_is_refused) {
    struct fake f = mk(65536);
    struct pmu_rtc_sample s = {.upcount = 7};

    /* the PMU is reset between the two samples: the second upcount read is lower than the first */
    f.regress_read = 2;
    f.regress_up = 100;
    CHECK_EQ(run(&f, &s), -PMU_RTC_ERR_RATE);
    CHECK_EQ(s.upcount, 7);
}

TEST(a_counter_that_does_not_advance_is_refused) {
    struct fake f = mk(65536);
    struct pmu_rtc_sample s = {.upcount = 7};
    struct pmu_rtc_ops ops = {f_read, f_counter, f_wait_nothing, HZ, &f};

    f.read_cost = 0; /* no counter movement in the reads and none in the wait */
    CHECK_EQ(pmu_rtc_acquire(&ops, &s), -PMU_RTC_ERR_RATE);
    CHECK_EQ(s.upcount, 7);
}
