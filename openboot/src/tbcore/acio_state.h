/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* acio_state.h: ACIO (NHI + M3) cable state machine and boot / teardown order of tbcore
 * (port of the observed macOS NHIGenericACIO behaviour, facts only, no code copied).
 *
 * Sources: observed behaviour of the reference system (macOS):
 *  - cable state machine: the cable transitions (checkForCableStateChange, powerStateChangeDone).
 *  - bring-up order: the macOS bring-up order, steps 1..4, and the tunables.
 *  - teardown order: the "Off" hardware state and teardown.
 *  - port 0 is the debug link and is refused; a full stop between two cables, PHY before M3;
 *    the MXWrap +0x28 register is never written (the CPU start is a hook owned by the RTKit layer);
 *    boot-arg hard-coded pokes are never copied; only top_tunables are applied.
 *
 * PERFORMANCE: the state machine is pure event logic: it runs only when a
 * cable event, an enumerator-idle event, a sleep / wake event or a power-down request arrives,
 * and it never schedules itself. After a failed power-up it latches and does NOT retry until a
 * different cable event arrives (no retry loop). The only waits are inside one bring-up or
 * teardown step, each a bounded ops->poll32 or a fixed settle that macOS also takes:
 *  - FW ready (rc+0xa8): macOS polls every 5 ms too; an event alternative would be the RTKit
 *    HELLO on the acio-cpu mailbox (rtkit_lite), but nothing proves that HELLO implies FW-ready
 *    (UNKNOWN), so the bounded poll stays;
 *  - 400 ms (connection type < 3, debug boot-arg path only; default connection type 4 skips it);
 *  - 50 ms after teardown, 100 ms after a wake power-up.
 * Unused power domains go back to off: gates not needed in steady state are released right
 * after FW-ready (release_after_up_mask) and every remaining gate on teardown.
 *
 * Concurrency: one acio object is driven from one serialising context (a work item); no locks.
 * No globals; no allocation.
 */
#ifndef TBCORE_ACIO_STATE_H
#define TBCORE_ACIO_STATE_H

#include <stdint.h>
#include "tbcore_ops.h"
#include "tb_pmgr_ps.h"

#ifdef __cplusplus
extern "C" {
#endif

/* "top"/rc block of the ACIO window (range 2 = reg row 2, 0x2a9ac0000 on acio1). */
#define ACIO_RC_M3_CTRL    0x0cu /* M3 control: macOS stores 2 (START) or 3 (START | LSTX/cable) */
#define ACIO_RC_FW_STATE   0xa8u /* firmware state; ready when (v & 0x7f000000) == 0x01000000 */
#define ACIO_RC_SIZE       0x4000u /* range 2 length, bounds the tunable offsets */

#define ACIO_CTRL_START    (1u << 1) /* INFERRED from LX-APPLE APPLE_CIO_M3_CTRL_START */
#define ACIO_CTRL_LSTX     (1u << 0) /* INFERRED: cable present / LSTX level */

#define ACIO_FW_STATE_MASK  0x7f000000u /* PROVEN, whole masked compare, not "any non-zero" */
#define ACIO_FW_STATE_READY 0x01000000u

/* Timeouts (microseconds). */
/* macOS bound = getter * 500 ms; the getter value is UNKNOWN. 500 ms is the
 * getter == 1 case and equals the LX-APPLE bound: INFERRED, never 15 s (that figure is unverified). */
#define ACIO_FW_READY_TIMEOUT_US 500000u
#define ACIO_CONN_DELAY_US       400000u /* 400 ms sleep when connection type < 3 */
#define ACIO_OFF_SETTLE_US       50000u  /* 50 ms sleep at the end of HWState 0 */
#define ACIO_WAKE_SETTLE_US      100000u /* 100 ms sleep after setHWState(2) on wake */

/* Connection type: 2 / 3 are debug boot-arg values, 4 is the default and skips
 * the 400 ms delay; its physical source on the hot-plug path is UNKNOWN. */
#define ACIO_CONN_TYPE_DEFAULT 4

#define ACIO_MAX_GATES 4u /* acio1 power-gates has 4 entries {0x62, 0x48, 0x60, 0x61} */

/* LSTX GPIO levels handed to the hook. */
#define ACIO_LSTX_LOW  0
#define ACIO_LSTX_HIGH 1

/* One ADT tunable record: 24 bytes {u32 offset, u32 size (== 4), u64 mask, u64 value};
 * write = (read & ~mask) | (value & mask). */
struct acio_tunable {
	uint32_t off;
	uint32_t size;
	uint64_t mask;
	uint64_t val;
};

/* Platform pieces that are not MMIO of this block. All run inside one bring-up / teardown step. */
struct acio_hooks {
	void *ctx;
	/* step 1 setPhyState(2): obatc PhyOpen, CIO mode, completes before the M3 starts. Required. */
	int (*phy_open)(void *ctx);
	/* last teardown step setPhyState(0): PhyClose. Required. Called only after ACIO is fully off. */
	void (*phy_close)(void *ctx);
	/* step 2.2 embedded CPU power state 1: RTKit power-on of the acio-cpu (the +0x28 store lives
	 * behind it; this library never writes MXWrap). Required. */
	int (*cpu_start)(void *ctx);
	/* teardown, power state 3. Required. */
	void (*cpu_stop)(void *ctx);
	/* LSTX GPIO (gpio-lstx on AOP) drive; used only when cfg.has_lstx. ACIO_LSTX_LOW / HIGH. */
	void (*lstx_set)(void *ctx, int level);
	/* step 4 enableDART(1) / teardown enableDART(0): identity tables of E4 (legal only after M3 up). Optional. */
	int (*dart_install)(void *ctx, int on);
};

struct acio_cfg {
	const struct tb_ops *ops;
	struct pmgr *pmgr;                 /* pmgr_ps power service; gates are run references */
	unsigned index;                    /* acio N: 1 or 2. 0 is the debug link and is refused */
	uint64_t rc_base;                  /* PA of range 2 (0x2a9ac0000 on acio1) */
	uint16_t gate_ids[ACIO_MAX_GATES]; /* PMGR device ids in bring-up order. The macOS order is PSD indices
	                                    * 1, 2, 3, 0 of power-gates (the index <-> entry relation is INFERRED);
	                                    * the caller maps them from the ADT. */
	unsigned ngates;
	uint32_t release_after_up_mask;    /* bit i: gate i is dropped right after FW-ready (disableAllPowerDomains(0));
	                                    * the mask-to-entry mapping is UNKNOWN, caller input */
	const struct acio_tunable *top_tunables; /* ONLY top_tunables are applied; fabric ones never */
	unsigned ntop_tunables;
	int has_lstx;                      /* ADT gpio-lstx present (acio1 has it) */
	int conn_type;                     /* 0 = default (4), else 2 or 3 */
	uint32_t fw_ready_timeout_us;      /* 0 = ACIO_FW_READY_TIMEOUT_US */
	struct acio_hooks hooks;
};

/* IOThunderboltCableState as macOS compares it: isConnected, the "Plug Event Count" registry property
 * (connect_count) and "ForceCIOTeardown". Speed / generation fields live in
 * hpm_decode / cable_word, not here. */
struct acio_cable {
	int connected;
	uint32_t plug_count;
	uint32_t force_teardown;
};

enum acio_hw {
	ACIO_HW_OFF = 0,
	ACIO_HW_ON = 2 /* HWState 2; HWState 1 (sleep) is not modelled: doze mapping UNTRACED */
};

struct acio {
	struct acio_cfg cfg;
	enum acio_hw hw;
	struct acio_cable cur;     /* state the hardware was brought up for */
	struct acio_cable des;     /* latest requested state */
	int in_change;             /* change in progress */
	int reeval;
	int asleep;                /* system asleep: cable changes are recorded and deferred */
	int asleep_deferred;       /* a change arrived during sleep */
	int enum_busy;             /* the enumerator / CM is busy */
	int busy_deferred;         /* a power-up waited for enum_busy to clear */
	int powerdown_req;         /* power-down requested */
	int waking;                /* evaluation was started by acio_wake */
	int fail_latched;          /* last power-up failed: no retry until a different event */
	struct acio_cable fail_for;
	/* resources held by a bring-up in progress or complete; teardown releases exactly these */
	int phy_open, cpu_started, dart_on;
	uint32_t held_mask;        /* gates holding a run reference */
	const char *fail_step;     /* name of the step that failed last, or NULL */
	unsigned nstarts, nstops, nfails;
};

/* Validates the config (index 1 or 2, hooks, gates, tunable records) and clears the object. TB_ERR_INVAL otherwise. */
int acio_init(struct acio *a, const struct acio_cfg *cfg);

/* Event: the desired cable state changed (HPM port-change callback, 12vc A1). Runs checkForCableStateChange.
 * Returns TB_OK or the first error of a power transition that this event triggered. */
int acio_cable_event(struct acio *a, const struct acio_cable *desired);
/* Event: enumerator / CM busy flag changed; clearing it re-evaluates a deferred power-up. */
int acio_set_enum_busy(struct acio *a, int busy);
/* Event: power-down request: off, then re-evaluate. */
int acio_request_powerdown(struct acio *a);
/* Events: sleep and wake. A cable change during sleep is deferred to wake. On wake from hibernate with
 * ACIO on, the PHY / ACIO are turned off first ("wake"), then re-evaluated. */
int acio_sleep(struct acio *a);
int acio_wake(struct acio *a, int from_hibernate);

/* The two power sequences, exposed for the tbmon harness and tests. Normal users send events. */
int acio_hw_on(struct acio *a);
int acio_hw_off(struct acio *a);

#ifdef __cplusplus
}
#endif

#endif /* TBCORE_ACIO_STATE_H */
