/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Hardware binding of the PSC sequencer; see cpuperf_psc_hw.h. Shim reason: Windows has no Apple DVFS or SMC driver; exit path:
 * stage 2 (ACPI CPPC with EL2-backed registers), later a native Windows driver.
 *
 * The hardware store call appears only inside the CPUPERF_PSC_WRITE block below (tests/dbg_host/check_cpuperf_nowrite.sh rule 1b); in any other build
 * this object has no store to hardware and no psc_hw_wr64 symbol (rule 1). */

#include "cpuperf_psc_hw.h"
#include "dbg/dbg_config.h"
#include "types.h"
#include "utils.h"

#ifdef CPUPERF_PSC_WRITE
static u32 psc_hw_refused;

/* Allowlist first (the three PSC words, PROVEN design D§2 F1), then the one store. */
static int psc_hw_wr64(void *ctx, u64 pa, u64 v)
{
    (void)ctx;
    if (!psc_addr_allowed(pa)) {
        if (psc_hw_refused != 0xffffffffu)
            psc_hw_refused++;
        return -1;
    }
    write64(pa, v);
    return 0;
}
#endif

static u64 psc_hw_rd64(void *ctx, u64 pa)
{
    (void)ctx;
    return read64(pa);
}

const struct psc_io *cpuperf_psc_hw_io(struct psc_dry *dry)
{
    static struct psc_io io;

    io.rd64 = psc_hw_rd64;
#ifdef CPUPERF_PSC_WRITE
    (void)dry;
    io.wr64 = psc_hw_wr64;
    io.ctx = NULL;
#else
    io.wr64 = psc_dry_wr64;
    io.ctx = dry;
#endif
    return &io;
}

const char *cpuperf_build_banner(void)
{
#ifdef CPUPERF_PSC_WRITE
    return "cpuperf: build PSC_WRITE=1 gate=" CPUPERF_PSC_GATE_ID;
#else
    return "cpuperf: build PSC_WRITE=0";
#endif
}

u32 cpuperf_psc_hw_refused(void)
{
#ifdef CPUPERF_PSC_WRITE
    return psc_hw_refused;
#else
    return 0;
#endif
}
