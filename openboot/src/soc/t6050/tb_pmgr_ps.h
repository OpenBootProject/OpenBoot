/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tb_pmgr_ps.h: PMGR power-state (PS) service of tbcore (port of the observed macOS
 * PMGR power-state level and device-status rules; behaviour facts only).
 *
 * Sources: observed behaviour of the reference system (macOS):
 *  - PS word rule, busy mask, bit-28 leg.
 *  - per-device run / clock refcounts, parents-first closure, critical devices.
 *  - CIO reconfig handshake, VDD_CIO rail.
 *
 * PERFORMANCE: nothing here polls in steady state. Every wait is one bounded
 * poll32 inside a bring-up / teardown step (acquire / release), with a timeout; the event that
 * is the alternative is "the PMGR does not raise an interrupt for PS completion; macOS polls
 * too (waitReg32 / waitForCioClusterComplete), so no alternative exists". A
 * domain whose last reference is released is powered back to level 0.
 * No globals; all state lives in struct pmgr.
 */
#ifndef TBCORE_PMGR_PS_H
#define TBCORE_PMGR_PS_H

#include <stdint.h>
#include "../../tbcore/tbcore_ops.h"

#ifdef __cplusplus
extern "C" {
#endif

/* PS word field masks. */
#define PMGR_PS_TARGET_MASK   0x0000000fu /* TARGET [3:0] */
#define PMGR_PS_ACTUAL_MASK   0x000000f0u /* ACTUAL [7:4] */
#define PMGR_PS_FLAG_PG_BIT8  0x00000100u /* POWER_GATED indicator) */
#define PMGR_PS_FLAG_CG_BIT9  0x00000200u /* CLOCK_GATED indicator) */
#define PMGR_PS_BIT10         0x00000400u /* bit 10 (device disable), part of the busy mask */
#define PMGR_PS_AUTO_BIT28    0x10000000u /* AUTO_PM_EN) */
#define PMGR_PS_BIT30         0x40000000u /* bit 30, part of the busy mask */
#define PMGR_PS_BUSY_MASK     0x40000400u /* busy mask = bit 30 | bit 10 */
#define PMGR_PS_KEEP_MASK     0xfffffcf0u /* new = (old & KEEP) | want */
#define PMGR_PS_BIT28_FIRST   0xeffffcffu /* bit-28 first write: v & this) */

/* Levels (_enableDevice picks 0xf / 4 / 0). */
#define PMGR_LEVEL_OFF   0x0u
#define PMGR_LEVEL_CLOCK 0x4u /* clock-only hold; reaching TARGET 4 unchanged is INFERRED U2) */
#define PMGR_LEVEL_RUN   0xfu

/* Wait budgets, in microseconds (poll32 takes us, not ticks). */
/* 0x2ee00 ticks of the 24 MHz timebase = 8 ms; the clock is INFERRED; a miss is
 * logged and ignored, as the reference system does unless its strict-timeout flag is set. */
#define PMGR_PS_WAIT_US       8000u
/* CIO cluster complete: the reference system waits 10 s and panics;
 * we return TB_ERR_TIMEOUT instead of panicking. */
#define PMGR_CIO_WAIT_US      10000000u

/* Device flags byte (m1n1 names INFERRED-by-reference, behaviour PROVEN where cited). */
#define PMGR_DEVF_NOTIFY_PMP  0x02u /* PMP notify: NOT implemented here (E1 platform service, out of pmgr_ps scope) */
#define PMGR_DEVF_CRITICAL    0x08u /* computed state forced to 0xf */
#define PMGR_DEVF_NO_PS       0x10u /* virtual record, no PS word, still in refcount / parent graph */

/* Device kind, set by the table generator. */
#define PMGR_KIND_PLAIN       0u
#define PMGR_KIND_USB_AON     1u /* ATCn_USB_AON: gates the VDD_CIO rail (syncVddCioState reads these) */

#define PMGR_MAX_PARENTS 4u /* parent index 0..3 ("recurses into parents (index 0..3)") */

/* One PMGR device record (one row of the SoC PMGR device table, plus the FAB* rows). */
struct pmgr_dev {
	uint16_t id;
	uint8_t flags;
	uint8_t kind;
	uint8_t nparents;
	uint16_t parents[PMGR_MAX_PARENTS];
	uint64_t ps_addr; /* die-0 PS word; ignored when PMGR_DEVF_NO_PS */
};

struct pmgr_cfg {
	const struct pmgr_dev *devs; /* caller owned, must outlive the pmgr */
	unsigned ndevs;
	/* CIO reconfig: register 0x280620060; virtual ids 601..604 = CIO0..3_RECONFIG_V.
	 * reconfig_count = 0 disables the hook. */
	uint64_t reconfig_reg;
	uint16_t reconfig_id_base;
	unsigned reconfig_count;
	/* Dynamic VDD_CIO: true iff ADT vdd-cio-rail-pg != 0 and vdd-cio-rail-always-on == 0
	 * (true on the supported machine). Needs ops->smc_write32. */
	int dynamic_vdd_cio;
};

/* SMC key 'pmVC' packed big-endian (ADT function-toggle_vdd_cio = 'pKW4' 'pmVC'). */
#define PMGR_SMC_KEY_PMVC 0x706d5643u
/* Single-die values: on = 0x101, off = 0x100 (INFERRED arithmetic from the PROVEN formula
 * enableMask | (~(-1 << nDies)) << 8). Multi-die is not modelled (Mac17,8 has one). */
#define PMGR_VDD_CIO_ON  0x101u
#define PMGR_VDD_CIO_OFF 0x100u

#define PMGR_RUN   1 /* run reference: level 0xf, mode 1) */
#define PMGR_CLOCK 2 /* clock-only reference: level 4, mode 2) */

struct pmgr;

/* Pure rule: the word written for a level change. */
uint32_t pmgr_ps_next_word(uint32_t old, uint32_t want);

/* Validates the table (parents exist, ids unique) and allocates the refcount arrays via ops.
 * TB_ERR_INVAL for a bad table or dynamic_vdd_cio without ops->smc_write32. */
int pmgr_create(const struct tb_ops *ops, const struct pmgr_cfg *cfg, struct pmgr **out);
void pmgr_destroy(struct pmgr *p); /* does not touch hardware: release your references first */

/* Take / drop one reference of the given mode on device `id`. Parents are brought up first
 * (and dropped after the child). The first reference of a no_ps CIOn_RECONFIG_V runs the
 * reconfig handshake. Returns TB_OK, TB_ERR_INVAL (unknown id, refcount over/underflow, an
 * untrusted PS word) or TB_ERR_TIMEOUT (CIO cluster did not complete). A missed PS ACTUAL
 * within PMGR_PS_WAIT_US is not an error (see pmgr_nonfatal_timeouts). */
int pmgr_acquire(struct pmgr *p, uint16_t id, int mode);
int pmgr_release(struct pmgr *p, uint16_t id, int mode);

/* The level this pmgr last requested for a device (0, 4 or 0xf); -1 for an unknown id. */
int pmgr_level(const struct pmgr *p, uint16_t id);
/* Number of non-fatal PS waits that timed out (logged and continued). */
unsigned pmgr_nonfatal_timeouts(const struct pmgr *p);

/* Low-level PS-level setter, exposed for tests and the platform glue; normal
 * callers use acquire / release. */
int pmgr_set_ps_level(struct pmgr *p, uint16_t id, uint32_t want);

#ifdef __cplusplus
}
#endif

#endif /* TBCORE_PMGR_PS_H */
