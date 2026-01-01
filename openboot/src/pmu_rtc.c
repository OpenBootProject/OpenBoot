/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "pmu_rtc.h"
#include "edk2_handoff.h"
#include <Library/OpenBootPMURtcLib.h>

#define SETTLE_DIV 20 /* 50 ms between the two upcount samples */

static int sample_up(const struct pmu_rtc_ops *ops, u64 *up, u64 *when)
{
    u64 before = ops->counter(ops->ctx);
    u64 raw;

    if (ops->read48(ops->ctx, PMU_RTC_REG_UPCOUNT, &raw))
        return -PMU_RTC_ERR_READ;
    u64 after = ops->counter(ops->ctx);
    if (raw > OPENBOOT_PMU_RTC_UPCOUNT_MAX)
        return -PMU_RTC_ERR_RANGE;
    *up = raw;
    /* the counter value of the middle of the transaction: the PMU latched somewhere inside it */
    *when = before + (after - before) / 2;
    return 0;
}

int pmu_rtc_acquire(const struct pmu_rtc_ops *ops, struct pmu_rtc_sample *out)
{
    u64 up0, up1, t0, t1, off_raw;
    u32 shift;
    int rc;

    if (!ops->counter_hz)
        return -PMU_RTC_ERR_RATE;
    rc = sample_up(ops, &up0, &t0);
    if (rc)
        return rc;
    ops->wait(ops->ctx, ops->counter_hz / SETTLE_DIV);
    rc = sample_up(ops, &up1, &t1);
    if (rc)
        return rc;
    if (up1 <= up0 || t1 <= t0 || PmuRtcClassifyRate(up1 - up0, t1 - t0, ops->counter_hz, &shift) != EFI_SUCCESS)
        return -PMU_RTC_ERR_RATE;
    if (ops->read48(ops->ctx, PMU_RTC_REG_OFFSET, &off_raw))
        return -PMU_RTC_ERR_READ;

    out->upcount = up1 >> shift;
    out->offset = PmuRtcSignExtend48(off_raw);
    out->counter = t1;
    out->rate_hz = (up1 - up0) * ops->counter_hz / (t1 - t0);
    out->shift = shift;
    return 0;
}
