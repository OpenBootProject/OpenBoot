/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Hardware binding of the PSC sequencer (design D§5.4; ). The only file that can store to a PSC word, and only in an image
 * built with CPUPERF_PSC_WRITE=1 CPUPERF_PSC_GATE=<gate name> (openboot/Makefile). Every other build binds the dry-run store of
 * cpuperf_psc.h: it counts and refuses, nothing reaches hardware.
 *
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers), later a native
 * Windows driver. */
#ifndef CPUPERF_PSC_HW_H
#define CPUPERF_PSC_HW_H

#include "cpuperf_psc.h"
#include "types.h"

/* Binding for psc_begin/psc_check: rd64 reads the word with read64; wr64 is the gated hardware store in a CPUPERF_PSC_WRITE build and
 * psc_dry_wr64 on `dry` (NULL allowed: nothing is counted) otherwise. The returned pointer is to one static object that this call
 * re-fills; call it from one core (the service core) only. */
const struct psc_io *cpuperf_psc_hw_io(struct psc_dry *dry);

/* "cpuperf: build PSC_WRITE=0" or "cpuperf: build PSC_WRITE=1 gate=<CPUPERF_PSC_GATE_ID>". */
const char *cpuperf_build_banner(void);

/* Stores the allowlist refused in the hardware binding (always 0 in a build without CPUPERF_PSC_WRITE). */
u32 cpuperf_psc_hw_refused(void);

#endif
