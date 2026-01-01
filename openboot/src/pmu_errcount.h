/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * iBoot's boot-error ("panic") counter: a byte in the primary PMU's scratchpad that iBoot raises on an abnormal reset (SError, watchdog
 * reboot, VDM reset) and that the OS clears once it is up. After enough of them iBoot boots recoveryOS and calls the OS corrupted. m1n1's
 * proxyclient cleared it at every session (hw/pmu.py reset_panic_counter, setup.py); with OpenBoot installed in 1TR nobody does, so OpenBoot
 * does it, once per boot and only at a stable point (an object that crash-loops must still reach iBoot's recovery fallback):
 *   - PMU_EC_HOLD_UP: the debug hold is up (host present, debug core and KIS running) and the main loop has run once, or
 *   - PMU_EC_GUEST_KERNEL: the guest installed a vector table in kernel space (the `vbar_tracked` that `ms` reports as kernel=1),
 * whichever comes first. This is a persistent PMU write, approved by the maintainer (docs/debug-channel.md, docs/hw-runs-standard.md).
 *
 * The primary PMU is the ADT node under /arm-io/nub-spmi*|spmi* whose compatible[0] is pmu,spmi / pmu,d2422 / pmu,d2449 and whose is-primary is 1
 * (m1n1 PMU.find_primary_pmu); the counter is the byte at info-leg_scrpad[0] + 2, written with one SPMI extended-write-long of 0 to slave
 * reg[0]. On the M5 Pro (Mac17,8, J716sAP): nub-spmi0/spmi-abbeyL1, SID 0xe, info-leg_scrpad 0xf800, so the byte is 0xf802. An i2c PMU, a
 * missing is-primary node or a missing info-leg_scrpad is refused with the reason, and nothing is written.
 *
 * pmu_errcount_core.c is pure (host tests: the node selection over a synthetic and the real ADT, the read/write/verify sequence over a fake bus);
 * pmu_errcount.c is the glue to the SPMI driver and the stable points.
 */
#ifndef PMU_ERRCOUNT_H
#define PMU_ERRCOUNT_H

#include "stdbool.h"
#include "types.h"

#define PMU_EC_REG_OFF 2 /* the counter is the byte at info-leg_scrpad + 2 */
#define PMU_BS_REG_OFF 1 /* the boot stage is the byte at info-leg_scrpad + 1 (boot_crumbs_core.h; Linux macsmc-reboot's boot_stage cell) */

struct pmu_ec_target {
    char bus[32];  /* the SPMI bus node under /arm-io */
    char node[32]; /* the PMU node under the bus */
    u32 sid;       /* the node's reg[0]: the SPMI slave id */
    u32 scrpad;    /* info-leg_scrpad[0] */
    u32 addr;      /* the counter's register: scrpad + PMU_EC_REG_OFF */
};

/* Reads the ADT only. 0 and *t, or -1 and the reason in why (always set, at most whylen bytes). */
int pmu_ec_select(const void *adt, struct pmu_ec_target *t, char *why, size_t whylen);

/* The tracked VBAR is in kernel space (TTBR1 half): the firmware and the boot loader run from low addresses. The test `ms` uses for kernel=1. */
bool pmu_ec_kernel_vbar(u64 vbar);

struct pmu_ec_ops {
    int (*read8)(void *ctx, u32 addr, u8 *v);  /* 0 or -1 */
    int (*write8)(void *ctx, u32 addr, u8 v);  /* 0 or -1 */
    void (*pause)(void *ctx);                  /* between two attempts of the same access */
    void *ctx;
};

enum pmu_ec_outcome {
    PMU_EC_RESET,        /* written and read back as 0 */
    PMU_EC_UNVERIFIED,   /* written (acknowledged), the read-back failed */
    PMU_EC_NOT_ZERO,     /* written (acknowledged), read back as something else */
    PMU_EC_WRITE_FAILED, /* no attempt of the write was acknowledged */
};

struct pmu_ec_result {
    enum pmu_ec_outcome outcome;
    int before; /* the counter before: 0..255, -1 when it could not be read (the write goes on) */
    int after;  /* the read-back: 0..255, -1 when not read */
};

#define PMU_EC_TRIES 3

/* Reads the old value, writes 0 (the write is not skipped when the counter reads 0: m1n1 wrote it every session, and it proves the path on every boot), reads it back. */
void pmu_ec_reset(const struct pmu_ec_ops *ops, u32 addr, struct pmu_ec_result *r);

enum pmu_ec_point { PMU_EC_HOLD_UP, PMU_EC_GUEST_KERNEL };

/* Main core, once the ADT is final and the heap is up: selects the PMU and opens its SPMI bus object. No hardware access, nothing printed. Without it every
 * later call refuses. */
void pmu_errcount_prepare(void);

/* The stable point `why` was reached: resets the counter the first time any caller gets here (one claim, callable from any core, including a
 * guest vCPU's EL2 exit path: no allocation, no lock), prints the one console line. Later calls do nothing. */
void pmu_errcount_stable(enum pmu_ec_point why);

/* The platform restart's one PMU write (smc_restart_core.h, maintainer approval 2026-11-18): the boot_stage byte (info-leg_scrpad + 1) := 0, read back, as Linux's
 * macsmc-reboot does before a restart ("a clean shutdown/reboot"). Any core, any time after pmu_errcount_prepare: no allocation, no lock; it does not touch the
 * error counter or the claim of pmu_errcount_stable. 0: written (the read-back may have failed); -1: refused (no PMU target), no write was acknowledged, or the read-back is not 0.
 * *before and *after: the byte as read, -1 unread. */
int pmu_errcount_clear_boot_stage(int *before, int *after);

/* `pmu errcount`: one line with the counter as it reads now and whether this boot reset it. Read only. Main core, while it is in its main loop
 * (the debug mailbox is refused once a guest runs). 0, or -1 when there is no PMU target or the read failed (the line says why). */
int pmu_errcount_show(char *buf, size_t max);

#endif
