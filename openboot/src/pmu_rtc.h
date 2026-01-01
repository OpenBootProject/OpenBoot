/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Wall-clock time for the guest: one read of the Dialog PMU RTC over SPMI, before the guest starts (PMU_RTC=1 only).
 *
 * The PMU keeps a 47-bit upcount (6 bytes at ADT info-rtc, 0x2002) and a signed 6-byte clock offset (ADT info-clock_offset,
 * 0x2100). Time is (upcount + offset) >> 15 seconds from the Unix epoch, with the upcount scaled to 32768 Hz. The upcount rate was
 * measured at ~65.5 kHz (uefi/notes/rtc-epoch.md section 9), so this reader measures it against the generic counter and scales
 * it, or refuses. pmu_rtc.c is the pure core over an ops table (host tests); pmu_rtc_hw.c is the SPMI glue.
 *
 */
#ifndef PMU_RTC_H
#define PMU_RTC_H

#include "types.h"

#define PMU_RTC_REG_UPCOUNT 0x2002
#define PMU_RTC_REG_OFFSET  0x2100

#define PMU_RTC_ERR_READ  1 /* the transport failed */
#define PMU_RTC_ERR_RATE  2 /* the upcount did not advance, or at neither 32768 nor 65536 Hz */
#define PMU_RTC_ERR_RANGE 3 /* a value outside its field width */
#define PMU_RTC_ERR_ADT   4 /* the PMU node is not the layout this was written for */

struct pmu_rtc_ops {
    /* reads the 6 bytes at reg as a little-endian 48-bit value; 0 on success */
    int (*read48)(void *ctx, u16 reg, u64 *raw);
    u64 (*counter)(void *ctx); /* the generic counter, counter_hz ticks per second */
    /* returns once the counter advanced by ticks */
    void (*wait)(void *ctx, u64 ticks);
    u64 counter_hz;
    void *ctx;
};

struct pmu_rtc_sample {
    u64 upcount;  /* scaled to 32768 Hz */
    s64 offset;   /* signed, 32768-per-second units */
    u64 counter;  /* the generic counter at the upcount sample (native units) */
    u64 rate_hz;  /* the measured upcount rate, for the console line */
    u32 shift;    /* 0: the upcount runs at 32768 Hz, 1: at 65536 Hz */
};

/* 0, or -PMU_RTC_ERR_*; *out is written only on success. */
int pmu_rtc_acquire(const struct pmu_rtc_ops *ops, struct pmu_rtc_sample *out);

/* The same over the real SPMI bus (arm-io/nub-spmi0), the sample's counter in the 24 MHz units the handoff wants. 0 or -PMU_RTC_ERR_*. */
int pmu_rtc_read(struct pmu_rtc_sample *out);

#endif
