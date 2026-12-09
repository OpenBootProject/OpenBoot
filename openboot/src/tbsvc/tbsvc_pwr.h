/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_pwr.h: TB_PWR (0xC6000100), the EL2 Thunderbolt power / reconfig-edge / LSTX service for the Windows obtb / obatc
 * drivers. Pure ABI core and order rules; the EL2 glue (tbsvc_pwr_el2.c, switch TB_SVC_PWR) supplies the register access, the
 * clock and the lock, and builds the per-port tables (tb_pwr_table.h) before the guest starts.
 *
 * PERFORMANCE (owner constraints): the handler runs synchronously on the vCPU that issued the HVC, only then. No core, thread,
 * timer, interrupt, trap or poll of its own; zero cost while no driver calls. Every call is bounded: a CNTPCT deadline of
 * TBPWR_CALL_BUDGET_US from entry is checked before every register access, with that access's worst-case cost added (tbe_hw.cost:
 * an access starts only while now + cost < deadline), so the EL2 time of a call stays within the budget as long as no access
 * outlasts its stated cost (QUERY and the launch re-check included: out of budget they answer TBSVC_E_BUSY and the driver calls
 * again; the re-check keeps its progress across calls). The guest sees up to ~8 us more than EL2 counts (exception entry / exit,
 * tb5-p2f-1), hence 16 us EL2 for the owner's 25 us per hypercall. A spin of at most TBPWR_SPIN_US only right after this call's own
 * write, and only for ACIO off (P0: every off word settles in <= 1.5 us). ACIO on (its roots take 8-13 us), EDGE (~590 us),
 * SETTLE, EDGE_STATUS and RELEASE_PORT never spin. Anything slower answers TBSVC_PENDING and the driver waits (preemptible)
 * and calls again. The lock is a trylock: contended -> TBSVC_E_BUSY at once, nothing done. No print, no allocation.
 *
 * Call: x0 FID, x1 port (2 or 3; the dispatcher refuses 1 and the rest), x2 op, x3 arg.
 * Return: x0 status (0 OK, 1 PENDING, negative TBSVC_E_*), x1 port state bits (TBPWR_ST_*), x2 QUERY: major << 48 | minor << 32 | caps, other ops:
 * EL2 ticks of this call (from after the lock to before the trace write: exception entry / exit are not in it, the driver measures
 * the whole call); x3 QUERY: PS summary (low byte of COMMON, PHYMXWRAP, CIO, CIO_PCIE, CIO_USB, CIO_AUSS, the first other
 * closure device, spare; 0xff = virtual / absent), other ops 0. Only the two PHY bytes are read by QUERY; the others are the last
 * value this port's engine read, possibly stale (a word the engine is done with is not read again, a written word shows its value
 * before the write, and the shared AUSS word shows this port's last read, not the other port's change). Log only.
 *
 * Ops (arg):
 *   0 QUERY (0)          version, caps, state, PS summary; no write. Reads the two PHY gates only (COMMON, PHYMXWRAP: PHY_ON), plus the
 *                        launch re-check's was-on words at the first call of a port (the PHY words it read are not read again);
 *                        the LSTX pin is not read (x1 has EL2's LSTX state). On a refused port nothing is read (x3 all 0xff, PHY_ON 0).
 *                        Trace entry: raw = reads of the call, the slowest read in ticks, its address (low 32 bits).
 *   1 ACIO (1 on, 0 off) sets the ACIO group request and runs the settle engine (tb_pwr_engine.h) within the budget. On needs the
 *                        PHY gates COMMON and PHYMXWRAP reading ACTUAL f; off is refused while the LSTX pin is FUNC1. Off answers
 *                        OK only when every ACIO word is at ACTUAL 0 (a word the engine may not lower -> E_HW).
 *   2 EDGE (0)           the CIO reconfig edge: needs ACIO ON (settled) and no edge in this epoch; busy before -> E_BUSY, no
 *                        write; else write and PENDING (no spin; EDGE_STATUS completes it). Port 3 -> E_NOSYS (its bits are
 *                        INFERRED; one switch, edge_port3).
 *   3 EDGE_STATUS (0)    busy clear -> OK; busy -> PENDING; past TBPWR_EDGE_CEIL_US from the write -> E_TIMEOUT.
 *   4 LSTX (1 FUNC1, 2 HOLD_HIGH, 3 HOLD_LOW) one read-modify-write of the pin word. FUNC1 needs the edge done and ACIO ON with
 *                        the ON request standing (not while an OFF / RELEASE_PORT is still PENDING); HOLD needs FUNC1
 *                        (EL2's own write) and the pin's function bits reading FUNC1, else E_HW; lock bit 21 -> E_HW.
 *   5 SETTLE (0)         runs the engine, no spin; OK when nothing is pending.
 *   6 RELEASE_PORT (2 HOLD_HIGH, 3 HOLD_LOW) LSTX to the hold level if FUNC1, then ACIO off, no spin; PENDING until settled (SETTLE),
 *                        OK only with every ACIO word at ACTUAL 0.
 * Epoch: the edge flags (written, done) clear only when every ACIO word reads ACTUAL 0.
 * Launch re-check: the first call of a port re-reads its was-on words; one no longer on -> the port is unavailable (E_HW).
 * Shared parent (AUSS, owner decision 2026-12-06; tb_pwr_table.h TBP_F_SHARED): both available ports' engines share one reference
 * count (struct tbe_share). A port's ACIO on raises AUSS when it is off; a port's ACIO off / RELEASE_PORT / park leaves it on while
 * the other port holds it and still answers OK (the port's own four ACIO words are what OFF reports); the last holder lowers it,
 * and only when EL2 raised it. A refused port holds nothing.
 * Park (guest gone): a port never used in the boot (no PS write, LSTX untouched, no edge) is left alone; each parked port leaves one
 * trace entry (op TBPWR_TRACE_PARK).
 */
#ifndef TBSVC_PWR_H
#define TBSVC_PWR_H

#include <stdint.h>
#include "tbsvc.h"
#include "tb_pwr_table.h"  /* the SoC directory is on the include path of these objects (Makefile, TB_SVC_PWR block) */
#include "tb_pwr_engine.h"

#ifdef __cplusplus
extern "C" {
#endif

enum tbpwr_op {
	TBPWR_OP_QUERY = 0,
	TBPWR_OP_ACIO = 1,
	TBPWR_OP_EDGE = 2,
	TBPWR_OP_EDGE_STATUS = 3,
	TBPWR_OP_LSTX = 4,
	TBPWR_OP_SETTLE = 5,
	TBPWR_OP_RELEASE_PORT = 6,
	TBPWR_NOPS
};

#define TBPWR_ABI_MAJOR 1u
#define TBPWR_ABI_MINOR 0u
#define TBPWR_CAP_ACIO (1u << 0)
#define TBPWR_CAP_EDGE_P2 (1u << 1)
#define TBPWR_CAP_EDGE_P3 (1u << 2)
#define TBPWR_CAP_LSTX (1u << 3)
#define TBPWR_CAP_RELEASE (1u << 4)

#define TBPWR_LSTX_UNTOUCHED 0u
#define TBPWR_LSTX_FUNC1 1u
#define TBPWR_LSTX_HOLD_HIGH 2u
#define TBPWR_LSTX_HOLD_LOW 3u

/* x1 state bits */
#define TBPWR_ST_ACIO_MASK 0x3u       /* 0 OFF, 1 RISING, 2 ON, 3 FALLING */
#define TBPWR_ST_EDGE_WRITTEN (1u << 2)
#define TBPWR_ST_EDGE_DONE (1u << 3)
#define TBPWR_ST_LSTX_SHIFT 4u        /* 2 bits, TBPWR_LSTX_* */
#define TBPWR_ST_PENDING (1u << 8)    /* a PS write of the port has not settled */
#define TBPWR_ST_AVAIL (1u << 9)      /* init passed and the launch re-check passed */
#define TBPWR_ST_PHY_ON (1u << 10)    /* COMMON and PHYMXWRAP read ACTUAL f at the last check */
#define TBPWR_ST_ERR_SHIFT 16u        /* 8 bits: last error of the port, positive */
#define TBPWR_ST_WHY_SHIFT 24u        /* 8 bits: init refusal (enum tbp_why), 0 = none */

#define TBPWR_CALL_BUDGET_US 16u
#define TBPWR_SPIN_US 5u
/* worst-case cost of one access, for the deadline check (the EL2 glue maps an address to one of them). tb5-p2f-1 QUERY trace: reads in
 * the PMGR block at 0x2883xxxxx (PHYMXWRAP, USB_AON) take 4.8 us, 8.8 us cold; the other PS words and the reconfig register ~0.7 us;
 * the LSTX op (one read + one write of the AOP GPIO pin) 1.6 to 6.2 us. Slow: the 0x2883 block and the AOP GPIO block. */
#define TBPWR_ACCESS_SLOW_US 9u
#define TBPWR_ACCESS_FAST_US 4u
#define TBPWR_EDGE_CEIL_US 200000u

/* LSTX pin words (macOS on-leg / off-leg, plan 3.3) */
#define TBPWR_LSTX_FUNC_MASK 0x270u
#define TBPWR_LSTX_FUNC1_BITS 0x210u
#define TBPWR_LSTX_HOLD_MASK 0x27fu
#define TBPWR_LSTX_HOLD_HIGH_BITS 0x203u
#define TBPWR_LSTX_HOLD_LOW_BITS 0x202u
#define TBPWR_LSTX_LOCK (1u << 21)

struct tbsvc_pwr_hw {
	struct tbe_hw io;             /* read, write, clock (ticks per microsecond in io.tpu); also the engine's interface */
	int (*trylock)(void *ctx);    /* io.ctx; 1 = taken; never waits */
	void (*unlock)(void *ctx);
	/* optional (NULL in tests that do not care): the port's forwarded interrupt rows may be unmasked (on = 1, after a call that leaves ACIO on) or
	 * must be masked (on = 0, before ACIO off / RELEASE_PORT / park writes anything, and after a call that leaves ACIO off); tbsvc_irq_el2_gate */
	void (*irq_gate)(void *ctx, unsigned port, int on);
};

#define TBPWR_NTRACE 32u
#define TBPWR_TRACE_PARK 0xfeu /* trace op of a park entry: raw = acio state, lstx, last engine result */
struct tbsvc_pwr_trace {
	uint8_t op, port, arg;
	int8_t st;
	uint32_t ticks;     /* entry -> exit */
	uint64_t t0;        /* CNTPCT at entry */
	uint32_t raw[3];    /* EDGE: before, first read after the write, done; LSTX: before, written, 0; QUERY: reads, slowest read, its pa; others 0 */
	uint16_t state;     /* x1 low bits at exit */
	uint16_t writes;    /* PS writes of the engine in this call */
};

struct tbsvc_pwr_port {
	struct tbp_port tab;
	struct tbe eng;
	uint8_t avail, rechecked, edge_written, edge_done, lstx, phy_on;
	uint8_t recheck_next; /* launch re-check: the next device to read (a re-check out of budget goes on from here at the next call) */
	uint8_t last_err;
	uint64_t edge_t;
	uint32_t edge_raw[3];
	uint32_t edge_ticks;  /* write -> busy clear seen */
	uint32_t edge_reads;  /* EDGE_STATUS reads since the write */
	uint32_t calls;
};

struct tbsvc_pwr {
	const struct tbsvc_pwr_hw *hw;
	uint64_t reconfig_pa;
	int edge_port3;            /* 0: port 3 EDGE answers E_NOSYS until a port-3 run proves its bits */
	struct tbsvc_pwr_port p[2]; /* ports 2 and 3 */
	struct tbe_share share;    /* reference count of the shared parent (AUSS) over the available ports */
	struct tbsvc_pwr_trace ring[TBPWR_NTRACE];
	uint32_t ring_n;           /* entries ever written; the newest is ring[(ring_n - 1) % TBPWR_NTRACE] */
	uint32_t max_ticks[TBPWR_NOPS];
	uint32_t calls, busy;
	uint32_t seq;              /* odd while a call changes the state (snapshot counter) */
};

/* Copy the two tables in and reset the state. A table with why != TBP_OK leaves its port unavailable for good. The available ports'
 * engines are attached to pw->share (a failed attach leaves the port unavailable, why table-full). */
void tbsvc_pwr_init(struct tbsvc_pwr *pw, const struct tbsvc_pwr_hw *hw, uint64_t reconfig_pa, const struct tbp_port *t2,
		    const struct tbp_port *t3);
/* The TB_PWR handler (tbsvc_register(s, TBSVC_CALL_PWR, tbsvc_pwr_handler, pw)); the dispatcher has checked the port. */
int tbsvc_pwr_handler(struct tbsvc *s, void *hctx, const struct tbsvc_req *req, struct tbsvc_res *res);
uint32_t tbsvc_pwr_state(const struct tbsvc_pwr *pw, unsigned port);
/* Guest gone (park paths): per port, LSTX HOLD_LOW if FUNC1, then ACIO off, children first, waiting up to `wait_us` in total per
 * port (the guest is gone, so a wait is allowed here). Returns -1 when the lock is held (nothing done), else a bit per port (bit 0
 * port 2, bit 1 port 3) that is not fully off afterwards. */
int tbsvc_pwr_park_all(struct tbsvc_pwr *pw, uint32_t wait_us);
/* A consistent copy for the read-only monitor command: 0 = copied, -1 = a call kept changing the state. */
int tbsvc_pwr_snapshot(const struct tbsvc_pwr *pw, struct tbsvc_pwr *out);

#ifdef __cplusplus
}
#endif
#endif
