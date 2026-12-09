/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tb_pwr_engine.h: the non-blocking PS settle engine of the EL2 TB power service (TB_SVC_PWR). Drives the PS words of one port's
 * ACIO group (tb_pwr_table.h) towards the requested level a step at a time, inside a caller-given deadline, and never waits for a
 * hardware condition: a word that has not settled is left PENDING for the next call.
 *
 * Rules (plan section 4; the PS word rule itself is pmgr_ps_step, tb_ps_word.h):
 *   - reference pass: one group request (ACIO on / off) sets the requested level of every device of the group's closure at once;
 *   - only "writable" devices are ever written: in the ACIO closure, with a PS word, not one of the three PHY gates, and not was-on
 *     (a device that read on when the table was built is critical, read-only, and counts as settled at RUN);
 *   - power-up in topological order: a device is written only when every parent is settled at RUN; power-down in reverse: only
 *     when no child is settled above OFF;
 *   - per device the sub-states of one level change: bit-28 first write -> wait ACTUAL f -> level write -> wait ACTUAL want ->
 *     (RUN only) clear bit 30 -> clear bit 10, each its own step, which may span calls;
 *   - an untrusted word (bit 28 with TARGET != f) is never written: the device is marked bad (out of the pending set until the next
 *     group request) and the pass goes on with the rest of the closure. An OFF request never writes a device EL2 never wrote: it
 *     reads it, and a word that is not at 0x00 (someone else raised it) is marked bad, not lowered. Result order: TBE_E_TIMEOUT
 *     (late), then for an ON request TBE_E_HW before TBE_PENDING (the closure cannot come up), for an OFF request TBE_PENDING before
 *     TBE_E_HW (everything else still goes down first). A device whose order check waits on a bad device (a parent that cannot go
 *     down under it, a child that cannot come up over it) is out of the pending set too, so the call ends instead of polling on;
 *   - a writable device whose word read neither 0x00 nor 0xff at init is not pending until a request comes (the table refuses such
 *     a port anyway, tb_pwr_table.h TBP_W_MOVING);
 *   - every register access is preceded by a deadline check (the caller's call budget): a call takes at most its budget plus one
 *     access; a call spins (re-reads) only when it wrote in this call, and only up to spin_us;
 *   - each level change keeps the tick of its last write; past ceiling_us without ACTUAL the call returns TBE_E_TIMEOUT and the
 *     request is kept (the next call goes on polling);
 *   - a shared parent (TBP_F_SHARED, AUSS; owner decision 2026-12-06) sits in the closure of both ports' engines, which register it
 *     in one struct tbe_share (tbe_share_attach). Reference count: another port holds it while that port's request for it is RUN and
 *     its engine has taken that request up, or while one of that port's children of it is not settled off. Up: as any device (a
 *     word another port already raised needs no write). Down, at the point where this engine would lower it (its own children
 *     off, or while its own lowering is still settling): another port holds it -> no write, this engine lets go of it (settled
 *     unknown, not pending, no timeout), and the last holder to come through lowers it; no other holder -> lowered only when EL2
 *     raised it (any port's write towards RUN, cleared when it settles off), else the OFF rule above (read, not at 0x00 -> bad).
 *     An engine without a share attached is the only holder (the single-port behaviour).
 * The hardware interface has a read, a write and a clock only: no poll, no delay, no SMC, no log, no allocation.
 * Pure C99, no globals.
 */
#ifndef TB_PWR_ENGINE_H
#define TB_PWR_ENGINE_H

#include <stdint.h>
#include "tb_pwr_table.h"

#ifdef __cplusplus
extern "C" {
#endif

struct tbe_hw {
	void *ctx;
	uint32_t (*rd)(void *ctx, uint64_t pa);
	void (*wr)(void *ctx, uint64_t pa, uint32_t v);
	uint64_t (*now)(void *ctx); /* monotonic ticks */
	uint32_t tpu;               /* ticks per microsecond, >= 1 */
	/* worst-case ticks of one access to pa (NULL = 0): an access starts only while now + cost(pa) < deadline, so a call ends within its
	 * deadline as long as no access outlasts its stated cost (P2a follow-up review: the deadline alone allowed budget + one access) */
	uint32_t (*cost)(void *ctx, uint64_t pa);
};

enum tbe_sub { TBE_S_IDLE = 0, TBE_S_B28, TBE_S_LEVEL, TBE_S_CLR30, TBE_S_CLR10, TBE_S_DONE };

#define TBE_LVL_OFF 0x0u
#define TBE_LVL_RUN 0xfu
#define TBE_UNSETTLED 0xffu

struct tbe_dev {
	uint8_t req;      /* TBE_LVL_OFF / TBE_LVL_RUN */
	uint8_t tgt;      /* level the sub-states drive towards */
	uint8_t sub;      /* enum tbe_sub */
	uint8_t settled;  /* TBE_LVL_OFF / TBE_LVL_RUN / TBE_UNSETTLED */
	uint8_t own;      /* written in the current call */
	uint8_t late;     /* past the ceiling */
	uint32_t last;    /* last value read */
	uint64_t t_write; /* tick of the last write of this level change */
	uint32_t settle_ticks, max_settle; /* last write -> ACTUAL want */
	uint32_t writes;
	uint8_t bad;      /* 1 untrusted word, 2 an OFF request found a word EL2 never wrote above 0x00; cleared by tbe_request */
	uint8_t rel;      /* shared parent: let go of on an OFF request while another port holds it (settled unknown) */
};

struct tbe;

#define TBE_NSHARE 2u /* shared parents (one today: AUSS) */
#define TBE_NHOLD 2u  /* holders per shared parent: ports 2 and 3 */

/* the reference count of the shared parents over the ports' engines; one per service, guarded by the caller's lock */
struct tbe_share {
	unsigned n;
	struct tbe_share_ent {
		uint64_t ps;          /* the PS word (identifies the device across the port tables) */
		uint8_t el2_on;       /* EL2 wrote it towards RUN and it has not settled off since */
		uint8_t nh;
		struct tbe *h[TBE_NHOLD];
		uint8_t ix[TBE_NHOLD]; /* its index in h[k]'s table */
	} s[TBE_NSHARE];
};

struct tbe {
	const struct tbp_port *t;
	struct tbe_share *sh; /* NULL: no other holder exists */
	struct tbe_dev d[TBP_MAXDEV];
	uint32_t writable; /* bit per device */
	uint32_t stuck;    /* bit per device: bad, or waiting on a bad device's order check (out of the pending set) */
	uint8_t acio_on;   /* the group request */
	uint32_t ceiling_us;
	uint32_t writes;
};

#define TBE_OK 0
#define TBE_PENDING 1
#define TBE_E_HW (-9)
#define TBE_E_TIMEOUT (-8)

#define TBE_CEILING_US 8000u /* PMGR_PS_WAIT_US, the macOS PS wait */

void tbe_init(struct tbe *e, const struct tbp_port *t);
void tbe_share_init(struct tbe_share *sh);
/* Register every shared device of e's table (after tbe_init). 0, or -1 when an entry or a holder slot is missing (nothing changed). */
int tbe_share_attach(struct tbe_share *sh, struct tbe *e);
/* Set the group request (1 on, 0 off) for the whole closure. */
void tbe_request(struct tbe *e, int on);
/* One budgeted run. deadline in ticks (absolute); spin_us = 0: no re-read pass. *bad (may be NULL) = index of an untrusted word. */
int tbe_run(struct tbe *e, const struct tbe_hw *hw, uint64_t deadline, uint32_t spin_us, int *bad);
/* ACIO state from the settled levels: 0 OFF (all four at 0), 2 ON (all four at RUN, step 5 done), else 1 RISING / 3 FALLING by the
 * request. */
int tbe_acio_state(const struct tbe *e);
int tbe_all_acio_off(const struct tbe *e);
/* 1 while any writable device is not settled at its request. */
int tbe_pending(const struct tbe *e);
int tbe_writable(const struct tbe *e, unsigned i);
/* A read of a device the engine does not write (the PHY gates): its settled level follows the word, for the order checks of its
 * children. No effect on a writable, was-on or virtual device. */
void tbe_note(struct tbe *e, unsigned i, uint32_t v);
/* 1 when a device of the closure is marked bad (see above); *ix (may be NULL) = the first one. */
int tbe_bad(const struct tbe *e, int *ix);

#ifdef __cplusplus
}
#endif
#endif
