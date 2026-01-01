/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The SPMI glue of pmu_rtc.c: read only. Two 6-byte long extended reads per call, no write of any kind. */
#include "adt.h"
#include "stdbool.h"
#include "pmu_rtc.h"
#include "spmi.h"
#include "utils.h"

#define PMU_BUS  "/arm-io/nub-spmi0"
#define PMU_NODE "/arm-io/nub-spmi0/spmi-abbeyL1"

struct hw {
    spmi_dev_t *bus;
    u8 sid;
};

static int hw_read48(void *ctx, u16 reg, u64 *raw)
{
    struct hw *hw = ctx;
    u8 buf[6];

    /* the retry shape of the kext (4 attempts, 1 ms apart); a failed read leaves no state behind */
    for (int attempt = 0; attempt < 4; attempt++) {
        if (!spmi_ext_read_long(hw->bus, hw->sid, reg, buf, sizeof(buf))) {
            u64 v = 0;
            for (int i = 5; i >= 0; i--)
                v = (v << 8) | buf[i];
            *raw = v;
            return 0;
        }
        udelay(1000);
    }
    return -1;
}

static u64 hw_counter(void *ctx)
{
    (void)ctx;
    return get_ticks();
}

static void hw_wait(void *ctx, u64 ticks)
{
    (void)ctx;
    u64 start = get_ticks();

    while (get_ticks() - start < ticks)
        ;
}

/* A u32 cell of a property that is at least (index + 1) cells long. adt_getprop, not ADT_GETPROP: the latter copies the whole property. */
static bool pmu_cell(int node, const char *name, u32 index, u32 *value)
{
    u32 len = 0;
    const u32 *p = adt_getprop(adt, node, name, &len);

    if (!p || len < (index + 1) * 4)
        return false;
    *value = p[index];
    return true;
}

/* the layout this was written for: the primary abbey PMU, info-rtc = 0x2002, info-clock_offset = {0x2100, 6}, SID in reg[0] */
static int pmu_node_sid(u8 *sid)
{
    int node = adt_path_offset(adt, PMU_NODE);
    u32 primary, rtc, off, count, reg0;

    if (node < 0 || !pmu_cell(node, "is-primary", 0, &primary) || primary != 1 ||
        !pmu_cell(node, "info-rtc", 0, &rtc) || rtc != PMU_RTC_REG_UPCOUNT ||
        !pmu_cell(node, "info-clock_offset", 0, &off) || off != PMU_RTC_REG_OFFSET ||
        !pmu_cell(node, "info-clock_offset", 1, &count) || count != 6 ||
        !pmu_cell(node, "reg", 0, &reg0) || reg0 > 0xf)
        return -PMU_RTC_ERR_ADT;
    *sid = (u8)reg0;
    return 0;
}

int pmu_rtc_read(struct pmu_rtc_sample *out)
{
    struct hw hw;
    struct pmu_rtc_sample s;
    u64 freq = mrs(CNTFRQ_EL0);

    int rc = pmu_node_sid(&hw.sid);

    if (rc)
        return rc;
    hw.bus = spmi_init(PMU_BUS);
    if (!hw.bus)
        return -PMU_RTC_ERR_READ;
    const struct pmu_rtc_ops ops = {hw_read48, hw_counter, hw_wait, freq, &hw};
    rc = pmu_rtc_acquire(&ops, &s);
    spmi_shutdown(hw.bus);
    if (rc)
        return rc;
    /* the handoff counts in the 24 MHz ADT timebase (uefi_launch.c rtc_counter_24mhz) */
    s.counter = (s.counter / freq) * 24000000ULL + ((s.counter % freq) * 24000000ULL) / freq;
    *out = s;
    return 0;
}
