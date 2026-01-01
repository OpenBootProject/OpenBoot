/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Resets iBoot's boot-error counter in the primary PMU once a boot is stable (pmu_errcount.h). */

#include "pmu_errcount.h"
#include "adt.h"
#include "spmi.h"
#include "utils.h"

/* Everything the stable point needs is chosen in pmu_errcount_prepare, on the main core: a guest vCPU's EL2 exit path calls pmu_errcount_stable and
 * may neither allocate nor look into the ADT. */
static bool g_have;
static char g_why[128];
static struct pmu_ec_target g_t;
static spmi_dev_t *g_bus;

static volatile u32 g_claimed;
enum { ST_NONE, ST_DONE, ST_REFUSED, ST_FAILED };
static volatile u32 g_state;
static volatile u32 g_point;

void pmu_errcount_prepare(void)
{
    char path[64];

    g_have = false;
    g_bus = NULL;
    if (pmu_ec_select(adt, &g_t, g_why, sizeof g_why))
        return;
    snprintf(path, sizeof path, "/arm-io/%s", g_t.bus);
    g_bus = spmi_init(path);
    if (!g_bus) {
        snprintf(g_why, sizeof g_why, "the SPMI bus object of %s could not be opened", path);
        return;
    }
    g_have = true;
}

static int hw_read8(void *ctx, u32 addr, u8 *v)
{
    (void)ctx;
    return spmi_ext_read_long(g_bus, (u8)g_t.sid, (u16)addr, v, 1);
}

static int hw_write8(void *ctx, u32 addr, u8 v)
{
    (void)ctx;
    return spmi_ext_write_long(g_bus, (u8)g_t.sid, (u16)addr, &v, 1);
}

static void hw_pause(void *ctx)
{
    (void)ctx;
    udelay(1000);
}

static const struct pmu_ec_ops g_ops = {hw_read8, hw_write8, hw_pause, NULL};

void pmu_errcount_stable(enum pmu_ec_point why)
{
    struct pmu_ec_result r;
    char was[12];

    /* one claim for the whole boot: the hold's main loop and a guest vCPU can both get here, and the second one must find the first one's work done or under way */
    if (__atomic_exchange_n(&g_claimed, 1, __ATOMIC_ACQ_REL))
        return;
    g_point = why;
    if (!g_have) {
        g_state = ST_REFUSED;
        printf("pmu: boot error counter not reset: %s\n", g_why);
        return;
    }
    pmu_ec_reset(&g_ops, g_t.addr, &r);
    if (r.before < 0)
        snprintf(was, sizeof was, "unread");
    else
        snprintf(was, sizeof was, "%d", r.before);
    switch (r.outcome) {
        case PMU_EC_RESET:
            g_state = ST_DONE;
            printf("pmu: boot error counter was %s, reset to 0 (spmi %s reg 0x%x off 0x%x)\n", was, g_t.node, g_t.sid, g_t.addr);
            break;
        case PMU_EC_UNVERIFIED:
            g_state = ST_DONE;
            printf("pmu: boot error counter was %s, reset to 0 (write acknowledged, read-back failed; spmi %s reg 0x%x off 0x%x)\n", was, g_t.node, g_t.sid,
                   g_t.addr);
            break;
        case PMU_EC_NOT_ZERO:
            g_state = ST_FAILED;
            printf("pmu: boot error counter was %s, reset to 0 FAILED: it reads %d after the write (spmi %s reg 0x%x off 0x%x)\n", was, r.after, g_t.node,
                   g_t.sid, g_t.addr);
            break;
        default:
            g_state = ST_FAILED;
            printf("pmu: boot error counter was %s, reset to 0 FAILED: no write was acknowledged (spmi %s reg 0x%x off 0x%x)\n", was, g_t.node, g_t.sid,
                   g_t.addr);
            break;
    }
}

int pmu_errcount_clear_boot_stage(int *before, int *after)
{
    struct pmu_ec_result r;

    *before = *after = -1;
    if (!g_have)
        return -1;
    pmu_ec_reset(&g_ops, g_t.scrpad + PMU_BS_REG_OFF, &r); /* read, write 0 (up to three tries), read back: the counter's own routine on the byte next to it */
    *before = r.before;
    *after = r.after;
    return r.outcome == PMU_EC_RESET || r.outcome == PMU_EC_UNVERIFIED ? 0 : -1; /* NOT_ZERO: acknowledged but it reads back non-zero, `after` says what */
}

int pmu_errcount_show(char *buf, size_t max)
{
    static const char *const point[] = {"debug hold up", "guest kernel running"};
    u8 v;
    int n;

    if (!g_have) {
        snprintf(buf, max, "pmu: boot error counter unavailable: %s\n", g_why);
        return -1;
    }
    if (hw_read8(NULL, g_t.addr, &v)) {
        snprintf(buf, max, "pmu: boot error counter read failed (spmi %s reg 0x%x off 0x%x)\n", g_t.node, g_t.sid, g_t.addr);
        return -1;
    }
    n = snprintf(buf, max, "pmu: boot error counter %u (spmi %s reg 0x%x off 0x%x); this boot: ", v, g_t.node, g_t.sid, g_t.addr);
    if (n < 0 || (size_t)n >= max)
        return 0;
    switch (g_state) {
        case ST_DONE:
            snprintf(buf + n, max - n, "reset at %s\n", point[g_point ? 1 : 0]);
            break;
        case ST_REFUSED:
            snprintf(buf + n, max - n, "reset refused\n");
            break;
        case ST_FAILED:
            snprintf(buf + n, max - n, "reset failed at %s\n", point[g_point ? 1 : 0]);
            break;
        default:
            snprintf(buf + n, max - n, "not reset yet (waits for the debug hold or the guest kernel)\n");
            break;
    }
    return 0;
}
