/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_dpl: the DP link executor of obtb (W2b). Runs the actions the DCP's port calls ask for (Activate, Deactivate, WillChange, DidChange,
 * SetLinkRate; EL2 forwards them, obtb_el2_dpx_get) on the dpin / dpxbar of one bound tunnel, over the proven sequences of tbcore/dp_seq.c
 * (the same order the monitor's tbmon_dp.c on_call drives them), and the S9 start (acquire, W1C of the pending dpin IRQ bits, pclk gate).
 * Pure: no globals, no Windows headers; every register access goes through the caller's tb_ops, the PHY pixel clock through the dpclk
 * callback (DP_CLK, TB_SVC call 7: obtb_el2_dpclk in the driver), time through now_us. Host-tested by tests/tb_host/test_obtb_dpl.c, which
 * compares the register write log of every action with dp_seq driven directly in the monitor's order.
 *
 * Gates (nothing checks a guest access against the allow rows at run time, so the executor enforces the rows' preconditions itself):
 *   - no dpin access unless the tunnel is up (DPTUN PASS: `tunnel_ok` at init) and dp_seq's tunnel-use count is > 0;
 *   - no dpxbar access unless the ATC power gate was seen (a DP_CLK QUERY that answered ok in this bind: obtb_dpl_ps_gate; the EL2 service
 *     answers E_PRECOND without ATC_PS);
 *   - port 2 or 3 only (atc 1 / 2); every address of dp-regs must equal the dp_seq table address of that port, else init refuses.
 * No blind delay: dp_seq's fixed 5 ms after the dpxbar bring-up (macOS IOSleep(5), no known readiness signal) is NOT used. obtb waits on
 * dpxbar +0x800 bit (1 << 2 * ufp) with a 20 ms ceiling (LOW confidence that this bit is "ready": the HW run is the timing probe) and logs
 * `TBV DPXBAR READY us=<t> 800=<v> 804=<v> 818=<v> 82c=<v> 808=<v> 81c=<v>`; on timeout the action fails and undoes the bring-up
 * (`TBV DPXBAR FAIL stage=ready us=<t> ...`, same words). The dpin DPTX ACK wait is dp_seq's bounded poll (tb_ops.poll32, 1 s ceiling) on
 * the real status bit 0x10 b0.
 */
#ifndef OBTB_DPL_H
#define OBTB_DPL_H

#include <stdint.h>
#include "tbcore_ops.h"
#include "dp_seq.h"

#ifdef __cplusplus
extern "C" {
#endif

/* port-call ids (dcpx_proto.h DCPX_PC_*; the host test compares) */
#define OBTB_DPL_PC_ACTIVATE 0u
#define OBTB_DPL_PC_DEACTIVATE 1u
#define OBTB_DPL_PC_WILL_CHANGE 5u
#define OBTB_DPL_PC_DID_CHANGE 6u
#define OBTB_DPL_PC_SET_RATE 9u

/* DP_CLK ops of the dpclk callback (obtb_el2.h OBTB_EL2_DPCLK_*; the host test compares) */
#define OBTB_DPL_CLK_QUERY 0u
#define OBTB_DPL_CLK_SET 1u

#define OBTB_DPL_NREGS 5u            /* dp-regs: dpxbar, dpin0..3 */
/* the pixel clock of dpin k is PCLK k + 1 (H0 capture: setLinkRate ... pclk 1 / 2; tb_dp_pclk_for_dfp(k + 1) for k 0 / 1) */
#define OBTB_DPL_READY_CEIL_US 20000u /* dpxbar readiness wait: failure bound */
#define OBTB_DPL_READY_MAX_READS (1u << 20) /* and a read bound for a clock that does not advance */
#define OBTB_DPL_XBAR_READY 0x800u   /* dpxbar status word waited on: bit (1 << 2 * ufp) */
#define OBTB_DPL_XBAR_FIFO_RD1 0x808u
#define OBTB_DPL_XBAR_STAT_OUT1 0x81cu

/* results beyond tbcore_ops.h (TB_*) and dp_seq.h (TB_DP_ERR_*) */
enum {
	OBTB_DPL_E_TUNNEL = -200, /* the DP tunnel is not up (no DPTUN PASS): no dpin / dpxbar access */
	OBTB_DPL_E_PSGATE = -201, /* no DP_CLK QUERY answered ok in this bind: no dpxbar access */
	OBTB_DPL_E_PSOFF = -202,  /* the pclk PS word does not show ACTUAL 0xf */
	OBTB_DPL_E_CLK = -203,    /* the DP_CLK call failed */
	OBTB_DPL_E_READY = -204,  /* dpxbar 0x800 bit did not rise within the ceiling (the bring-up is undone) */
	OBTB_DPL_E_STATE = -205,  /* the call does not fit the state (S9 twice, Activate twice, DidChange before S9) */
	OBTB_DPL_E_RATE = -206,   /* a link rate outside 0, 6, 0x0a, 0x14, 0x1e */
	OBTB_DPL_E_ID = -207,     /* a port call EL2 never forwards */
	OBTB_DPL_E_ADDR = -208    /* init: a dp-regs address is not the table's */
};

struct obtb_dpl_cb {
	void *ctx;
	/* One DP_CLK call (op OBTB_DPL_CLK_*) for this port; pclk / rate are used by SET only. r[0..2] = x1..x3 of the answer (QUERY: r[0] = PS word of
	 * COMMON_DP_0 | ClkGenSOC word << 32). 0 = ok, anything else = failed. */
	int (*dpclk)(void *ctx, unsigned op, unsigned pclk, unsigned rate, uint64_t r[3]);
	uint64_t (*now_us)(void *ctx); /* monotonic microseconds (the glue: KeQueryInterruptTime / 10) */
};

/* One bound tunnel. The object must not move after obtb_dpl_init (the dpin keeps a pointer to its hooks). */
struct obtb_dpl {
	const struct tb_ops *ops;
	const struct obtb_dpl_cb *cb;
	struct tb_dpin dpin;
	struct tb_dpxbar xbar;
	struct tb_dpin_hooks hk;
	unsigned port, k, ufp; /* ufp = display - 1 (INFERRED: dp_seq ufp_n < 4 = dispext0..3) */
	unsigned rate;         /* the link rate set by an accepted SetLinkRate (0 = off) */
	uint64_t ps;           /* PS word of the last ok DP_CLK QUERY */
	uint32_t ready_us;     /* elapsed time of the last readiness wait */
	uint8_t inited, tunnel_ok, atc_ps_ok, acquired_s9, act_use, up;
};

/* One S9 run's values for the log. */
struct obtb_dpl_s9 {
	uint32_t hpd00, irq04; /* dpin 0x00 and 0x04 as read after the acquire (irq04 was written back when nonzero) */
	uint32_t use;          /* dp_seq tunnel-use count after the run */
	uint64_t ps;           /* the PS word the pclk gate looked at */
};

/* 0 or OBTB_DPL_E_ADDR / TB_ERR_INVAL: port not 2 / 3, k >= 4, ufp >= 4, a missing op or callback, a dp-regs address (dpxbar, dpin0..3, in this
 * order) that is not the dp_seq table address of that port. tunnel_ok = DPTUN PASS of this tunnel. No register access. */
int obtb_dpl_init(struct obtb_dpl *p, const struct tb_ops *ops, const struct obtb_dpl_cb *cb, unsigned port, unsigned k, unsigned ufp,
		  const uint64_t regs[OBTB_DPL_NREGS], int tunnel_ok);
/* The ATC power gate: a DP_CLK QUERY; ok sets atc_ps_ok and p->ps. Returns 0 or OBTB_DPL_E_CLK. No register access. */
int obtb_dpl_ps_gate(struct obtb_dpl *p);
/* S9: start hook (dpin 0x00 b2 HPD must be 1, else TB_DP_ERR_NOHPD and nothing written), open hook (DP_CLK SET pclk 1 rate 0), acquire (0x08 |= 3),
 * W1C of 0x04 with the value read (when nonzero and not all ones), pclk gate (QUERY, PS ACTUAL nibble bits 4..7 == 0xf, else OBTB_DPL_E_PSOFF).
 * A failure after the acquire releases it again. *s may be NULL. Returns 0 or the code. */
int obtb_dpl_s9(struct obtb_dpl *p, struct obtb_dpl_s9 *s);
/* One forwarded port call. Returns 0 (rc ok) or 1 (rc refused: reply retcode 1); *hw (may be NULL) gets the first failing dp_seq / OBTB_DPL_E_
 * code (0 when rc is 0). *answer (may be NULL) is the value for the reply: the rate for SetLinkRate (EL2 ignores it), else 0. `drive` is unused
 * (EL2 forwards no call that carries it). Activate = acquire + connect + make active; Deactivate = make inactive, take down if up, release if
 * the count > 1; WillChange = take down if up; SetLinkRate r = DP_CLK SET + pclk_ready; DidChange at a rate = bring-up (no delay), wait on the
 * dpxbar readiness bit, make active; at rate 0 nothing. Every failure leaves the state for obtb_dpl_down. */
int obtb_dpl_call(struct obtb_dpl *p, unsigned id, uint64_t value, uint64_t drive, uint64_t *answer, int *hw);
/* Teardown: make inactive if active, take down if up, release every use (the last release closes the PHY tunnel: DP_CLK SET rate 0), DP_CLK SET
 * rate 0 if a rate is still set. Safe to repeat. Returns 0 or the first failing code. */
int obtb_dpl_down(struct obtb_dpl *p);

#ifdef __cplusplus
}
#endif
#endif
