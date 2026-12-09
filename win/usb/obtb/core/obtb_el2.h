/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_el2: the driver side of TB_PWR (0xC6000100), the EL2 TB power / reconfig-edge / LSTX service (openboot/src/tbsvc/tbsvc_pwr.h).
 * Pure logic, host-tested by tests/tb_host/test_obtb_el2.c: the call encoding, the status mapping, the retry policy and the LSTX level
 * choice. The KMDF glue supplies the hypercall (obhid's ObhidHvcRegs stub), the interrupt-time clock and the wait.
 *
 * Retry policy (plan 2.6): on PENDING or E_BUSY the driver waits on its PnP thread (PASSIVE_LEVEL, no new thread or timer) and calls
 * again: the first OBTB_EL2_STALLS waits are short stalls (10 us each), then one sleep each (at least one clock tick). The ceilings are
 * deadlines on the interrupt-time clock, not retry counts: a 1 ms sleep that lasts 15.6 ms still ends at the deadline. EL2 never waits
 * for the driver: each call costs at most ~25 us of EL2 time and answers PENDING when the hardware is slower.
 * The driver trusts x0 only from an image without the service (x1..x3 come back as sent): status -1 = service absent.
 * QUERY is retried on E_BUSY too (one EL2 lock for both ports and all four drivers; QUERY answers E_BUSY also when its reads do not
 * fit the EL2 budget). Each call is timed around the hypercall when the glue gives a fine clock (now_ns): hvc_ns_max is the whole
 * EL2 exit as the guest sees it (entry, frame save, dispatch, trace, exit), which EL2's own tick count leaves out. With quiet_begin /
 * quiet_end the two clock reads and the hypercall run with the guest's interrupts masked (P2a follow-up: tb5-p2a-own-1 showed
 * hvc_ns_max 44183 ns on a call whose EL2 ticks were <= 6166: a guest interrupt or preemption inside the window, not EL2 time). What
 * stays in the window besides the call: the clock reads themselves and a physical interrupt EL2 takes on the way back (EL2's own).
 */
#ifndef OBTB_EL2_H
#define OBTB_EL2_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OBTB_EL2_FID_PWR 0xC6000100u
#define OBTB_EL2_FID_HPM_GET 0xC6000101u
#define OBTB_EL2_FID_DART 0xC6000104u /* TB_DART (tbsvc_dart.h), P2c: the root DART of the port (dart-apciec1 / dart-apciec2) */
#define OBTB_EL2_FID_RC 0xC6000105u   /* TB_RC (tbsvc_rc.h), P2c: the PCIe gate and the MSI side of the root */
#define OBTB_EL2_FID_DCP_FLIP 0xC6000007u /* EL2_HVC_FID_DCP_FLIP, OB_DCPX images: v2 DPX ops (x1 = op | display << 16; x0..x3 only) */
#define OBTB_EL2_FID_DPCLK 0xC6000107u    /* TBSVC_CALL_DPCLK (tbsvc.h), OB_DCPX + TB_SVC_PWR images: x1 port, x2 op, x3 pclk | rate << 8 */
#define OBTB_EL2_S_NODATA (-10)
#define OBTB_EL2_HPM_F_SNAPSHOT (1u << 0)
#define OBTB_EL2_HPM_F_STALE_POSSIBLE (1u << 1)

/* ops and arguments (tbsvc_pwr.h; the host test checks the numbers against it) */
#define OBTB_EL2_OP_QUERY 0u
#define OBTB_EL2_OP_ACIO 1u
#define OBTB_EL2_OP_EDGE 2u
#define OBTB_EL2_OP_EDGE_STATUS 3u
#define OBTB_EL2_OP_LSTX 4u
#define OBTB_EL2_OP_SETTLE 5u
#define OBTB_EL2_OP_RELEASE_PORT 6u
/* TB_DART ops (x2) */
#define OBTB_EL2_DART_QUERY 0u
#define OBTB_EL2_DART_INSTALL 1u
#define OBTB_EL2_DART_REMOVE 2u
#define OBTB_EL2_DART_STATUS 3u
/* TB_RC ops (x2); arg 1 on / 0 off */
#define OBTB_EL2_RC_QUERY 0u
#define OBTB_EL2_RC_PCIE 1u
#define OBTB_EL2_RC_MSI 2u
#define OBTB_EL2_RC_P0STAT 3u
#define OBTB_EL2_LSTX_FUNC1 1u
#define OBTB_EL2_LSTX_HOLD_HIGH 2u
#define OBTB_EL2_LSTX_HOLD_LOW 3u

/* status (x0) */
#define OBTB_EL2_S_OK 0
#define OBTB_EL2_S_PENDING 1
#define OBTB_EL2_S_NOSYS (-1)
#define OBTB_EL2_S_INVAL (-2)
#define OBTB_EL2_S_PORT1 (-3)
#define OBTB_EL2_S_DENIED (-4)
#define OBTB_EL2_S_PRECOND (-5)
#define OBTB_EL2_S_BUSY (-7)
#define OBTB_EL2_S_TIMEOUT (-8)
#define OBTB_EL2_S_HW (-9)

/* x1 state bits */
#define OBTB_EL2_ST_ACIO(x1) ((unsigned)((x1) & 3u)) /* 0 OFF, 1 RISING, 2 ON, 3 FALLING */
#define OBTB_EL2_ST_EDGE_WRITTEN (1u << 2)
#define OBTB_EL2_ST_EDGE_DONE (1u << 3)
#define OBTB_EL2_ST_LSTX(x1) ((unsigned)(((x1) >> 4) & 3u))
#define OBTB_EL2_ST_PENDING (1u << 8)
#define OBTB_EL2_ST_AVAIL (1u << 9)
#define OBTB_EL2_ST_PHY_ON (1u << 10)
#define OBTB_EL2_ST_ERR(x1) ((unsigned)(((x1) >> 16) & 0xffu))
#define OBTB_EL2_ST_WHY(x1) ((unsigned)(((x1) >> 24) & 0xffu))

/* DPX (display FID 0xC6000007, dcpx_svc_core.h / dcp_flip.h; the host test and check_ob_dcpx.sh check every number against the EL2 header) */
#define OBTB_EL2_DPX_OP_PROBE 0u
#define OBTB_EL2_DPX_OP_TUNNEL 8u
#define OBTB_EL2_DPX_OP_CALL_GET 9u
#define OBTB_EL2_DPX_OP_REPLY 10u
#define OBTB_EL2_DPX_OP_EV_ACK 11u
#define OBTB_EL2_DPX_TUN_FLAG_FWD 1u
#define OBTB_EL2_DPX_LF_TRAIN 6u
#define OBTB_EL2_DPX_DISPLAY_SHIFT 16
#define OBTB_EL2_DPX_CAP_DISPLAYS (1u << 10) /* PROBE(0) x1: the display index in x1 is understood */
#define OBTB_EL2_DPX_PROBE_BOUND (1u << 4)   /* PROBE(d >= 1) x1 */
#define OBTB_EL2_DPX_PROBE_STAGE_SHIFT 8     /* PROBE(d >= 1) x1 bits 8..11 */
#define OBTB_EL2_DPX_TUN_PORT_SHIFT 0
#define OBTB_EL2_DPX_TUN_K_SHIFT 8
#define OBTB_EL2_DPX_TUN_DIR_SHIFT 16
#define OBTB_EL2_DPX_TUN_FLAGS_SHIFT 24
#define OBTB_EL2_DPX_NDISPLAYS 4u
#define OBTB_EL2_DPX_GET_VALID (1u << 31)    /* CALL_GET x1: a call is queued; x1 = tag | id << 16 | this */
#define OBTB_EL2_DPX_GET_TAG_MASK 0xffffu
#define OBTB_EL2_DPX_GET_ID_SHIFT 16
#define OBTB_EL2_DPX_GET_ID_MASK 0x7fffu
#define OBTB_EL2_DPX_REPLY_RC_SHIFT 16       /* REPLY x2 = tag | rc << 16 */
/* DPX status (x0) */
#define OBTB_EL2_DPX_OK 0
#define OBTB_EL2_DPX_E_NOSYS (-1) /* no OB_DCP_FLIP / OB_DCPX in this image */
#define OBTB_EL2_DPX_E_INVALID (-2)
#define OBTB_EL2_DPX_E_BUSY (-4)
#define OBTB_EL2_DPX_E_NO_SESSION (-5)
#define OBTB_EL2_DPX_E_NO_PIPE (-7)
/* PROBE(d >= 1) x2 low byte: the session state (dcpx_svc_core.h DCPX_ST_*) */
#define OBTB_EL2_DPX_ST_ATTACHED 2u
#define OBTB_EL2_DPX_ST_LINKED 3u
#define OBTB_EL2_DPX_ST_MODESET 4u
#define OBTB_EL2_DPX_ST_DEAD 5u
/* link stage (x2 of the tunnel answer, PROBE x1 bits 8..11) */
#define OBTB_EL2_DPX_LK_IDLE 0u
#define OBTB_EL2_DPX_LK_VALIDATE 1u
#define OBTB_EL2_DPX_LK_CONNECT 2u
#define OBTB_EL2_DPX_LK_REQUEST 3u
#define OBTB_EL2_DPX_LK_LINKING 4u
#define OBTB_EL2_DPX_LK_LINKED 5u
#define OBTB_EL2_DPX_LK_RELEASING 6u
#define OBTB_EL2_DPX_LK_FAILED 7u
#define OBTB_EL2_DPX_DEADLINE_US 50000u /* E_BUSY retry of DPX_TUNNEL */
/* DP_CLK ops (x2) and arguments (tbsvc.h / tbsvc_dpclk.h) */
#define OBTB_EL2_DPCLK_QUERY 0u
#define OBTB_EL2_DPCLK_SET 1u
#define OBTB_EL2_DPCLK_STATUS 2u
#define OBTB_EL2_DPCLK_PCLK_MASK 0xffu
#define OBTB_EL2_DPCLK_RATE_SHIFT 8
#define OBTB_EL2_DPCLK_DEADLINE_US 30000u /* SET then STATUS until OK */

/* QUERY x2 */
#define OBTB_EL2_ABI_MAJOR(x2) ((unsigned)((x2) >> 48))
#define OBTB_EL2_CAP_ACIO (1u << 0)
#define OBTB_EL2_CAP_EDGE_P2 (1u << 1)
#define OBTB_EL2_CAP_EDGE_P3 (1u << 2)
#define OBTB_EL2_CAP_LSTX (1u << 3)
#define OBTB_EL2_CAP_RELEASE (1u << 4)

#define OBTB_EL2_PS_DEADLINE_US 50000u   /* PS group */
#define OBTB_EL2_EDGE_DEADLINE_US 200000u
#define OBTB_EL2_STALLS 5u               /* short stalls before the first sleep */
#define OBTB_EL2_STALL_US 10u
#define OBTB_EL2_SLEEP_US 1000u

/* outcome for the glue's NTSTATUS mapping */
enum obtb_el2_out {
	OBTB_EL2_OK = 0,
	OBTB_EL2_ABSENT,   /* -1: no TB_SVC / no power handler in this image */
	OBTB_EL2_ABI,      /* QUERY: major != 1 or a needed capability missing */
	OBTB_EL2_BADARG,   /* -2 / -3 / -4 */
	OBTB_EL2_ORDER,    /* -5: an order rule (the driver's own sequence bug) */
	OBTB_EL2_BUSY,     /* -7 past the deadline */
	OBTB_EL2_TIMEOUT,  /* -8, or PENDING past the driver's deadline */
	OBTB_EL2_HW,       /* -9: untrusted word, pin state, port unavailable */
	OBTB_EL2_UNKNOWN   /* any other status */
};

struct obtb_el2_res {
	int64_t st;
	uint64_t x1, x2, x3;
};

struct obtb_el2 {
	unsigned fid; /* hypercall function id; 0 = TB_PWR (a second instance with OBTB_EL2_FID_DART / _RC shares hvc and clocks) */
	void *ctx;
	void (*hvc)(void *ctx, uint64_t regs[4]); /* x0..x3 in, x0..x3 out */
	uint64_t (*now100ns)(void *ctx);           /* KeQueryInterruptTime */
	void (*wait_us)(void *ctx, uint32_t us);   /* <= 50: stall; else sleep */
	uint64_t (*now_ns)(void *ctx);             /* may be NULL: a fine clock (KeQueryPerformanceCounter) for hvc_ns_max */
	uint64_t (*quiet_begin)(void *ctx);        /* may be NULL (then quiet_end too): mask the guest's interrupts, return the old state */
	void (*quiet_end)(void *ctx, uint64_t saved); /* restore the state quiet_begin returned */
	unsigned port;
	/* statistics of the calls */
	uint32_t calls, pending, busy;
	uint64_t el2_ticks_max; /* x2 of the non-QUERY calls */
	uint64_t hvc_ns_max;    /* slowest hypercall, guest clock, every op (interrupts masked when the glue has quiet_begin) */
	unsigned hvc_max_op;    /* op of that call */
	uint64_t hvc_max_el2;   /* its EL2 ticks (x2), 0 for QUERY (x2 is the caps there) and for a call without the service */
};

/* One call. Returns the status; *r (may be NULL) gets x0..x3. */
int64_t obtb_el2_call(struct obtb_el2 *e, unsigned op, unsigned arg, struct obtb_el2_res *r);
/* TB_HPM_GET (P2c plan 3): the data-status word (register 0x5f, bytes 0..3 little-endian) snapshotted by EL2 before the launch. Returns 1 and
 * sets *word0 (and *byte4, *flags, each may be NULL) when EL2 answered with a word; 0 for no service, NODATA or any error (*st gets the status, may be NULL).
 * One hypercall of register copies, no retry, no wait. */
/* where the HPM word of the bring-up comes from: the EL2 snapshot wins; the registry value is read only when no EL2 word was obtained */
enum obtb_hpm_src { OBTB_HPM_NONE = 0, OBTB_HPM_EL2 = 1, OBTB_HPM_REGISTRY = 2, OBTB_HPM_NOT_CONNECTED = 3 };
int obtb_hpm_want_registry(int el2_ok);
/* el2_ok: TB_HPM_GET answered; connected: that word shows a cable with an orientation. An EL2 word without a cable is NOT_CONNECTED (no PHYUP/ENUM). */
enum obtb_hpm_src obtb_hpm_select(int el2_ok, int connected, int reg_ok);
int obtb_el2_hpm_get(struct obtb_el2 *e, uint32_t *word0, uint32_t *byte4, uint32_t *flags, int64_t *st);
/* QUERY (E_BUSY retried as obtb_el2_until, OBTB_EL2_PS_DEADLINE_US) and the version / capability check for `need` caps. */
enum obtb_el2_out obtb_el2_query(struct obtb_el2 *e, uint32_t need, struct obtb_el2_res *r);
/* op(arg), then while PENDING: wait and call `follow` (SETTLE / EDGE_STATUS); E_BUSY before the op was accepted repeats the op. Ends at
 * OK, an error, or the deadline (deadline_us from the first call, interrupt time). */
enum obtb_el2_out obtb_el2_until(struct obtb_el2 *e, unsigned op, unsigned arg, unsigned follow, uint32_t deadline_us, struct obtb_el2_res *r);
/* P2c (TB_DART, TB_RC): the op is resumable by calling it again with the same arguments. Repeat while PENDING (or E_BUSY) until OK, an error, or the deadline.
 * wait_us 0: the PWR policy (short stalls, then sleeps); wait_us <= 50: always a stall of that length (work-sliced ops with no hardware wait). */
enum obtb_el2_out obtb_el2_until_same(struct obtb_el2 *e, unsigned op, unsigned arg, uint32_t wait_us, uint32_t deadline_us, struct obtb_el2_res *r);

/* ---- DPX (display FID) and DP_CLK; same hvc / clocks / retry policy, own encodings ---- */
/* One DPX hypercall: x0 = OBTB_EL2_FID_DCP_FLIP, x1 = op | display << 16, x2, x3. Returns the status (x0: 0, or a negative DPX code, -1 = no service);
 * *r (may be NULL) gets x0..x3. No retry. */
int64_t obtb_el2_dpx_call(struct obtb_el2 *e, unsigned op, unsigned display, uint64_t x2, uint64_t x3, struct obtb_el2_res *r);
/* PROBE(d): d 0 = the service, 1..4 = dcpext0..3. Status; *x1, *x2, *x3 (each may be NULL) get the answer words. */
int obtb_el2_dpx_probe(struct obtb_el2 *e, unsigned d, uint64_t *x1, uint64_t *x2, uint64_t *x3);
/* Sessions a tunnel can be bound to: PROBE(1..4) attached (state ATTACHED..MODESET) && !bound && !dead. *n = 0 when PROBE(0) lacks
 * OBTB_EL2_DPX_CAP_DISPLAYS or answers an error (-1 = no service). Returns PROBE(0)'s status (0 when it answered). */
int obtb_el2_dpx_free_pipes(struct obtb_el2 *e, unsigned *n);
/* DPX_TUNNEL: up 1 (display 0 = EL2 picks, 1..4 = that session) or 0 (down, display 1..4). E_BUSY is retried (stall, then sleep) until
 * OBTB_EL2_DPX_DEADLINE_US. Status; on 0 *d = display bound, *stage = link stage, *word = connectTo word (each may be NULL). */
int obtb_el2_dpx_tunnel(struct obtb_el2 *e, unsigned port, unsigned k, int up, unsigned display, unsigned flags, uint64_t cookie, unsigned *d, unsigned *stage, uint64_t *word);
/* flags: OBTB_EL2_DPX_TUN_FLAG_* (bit 0 FWD), sent in x2 bits 24..31; 0 is the W2 encoding. */
/* DPX_EV_ACK (display 0, op 11, x2 = port): EL2 lowers the port's DP line and answers the display mask (bit d, d 1..4) and the number of queued
 * forwarded calls on those displays. Lock-free in EL2, never E_BUSY: one hypercall, no retry, no wait (callable at DIRQL). Status; on 0 *mask and *queued
 * (each may be NULL) are set. */
int obtb_el2_dpx_ev_ack(struct obtb_el2 *e, unsigned port, unsigned *mask, unsigned *queued);
/* DPX_CALL_GET (op 9, display d 1..4): the oldest forwarded call. 1 = got one (*tag, *id, *value, *drive set, each may be NULL), 0 = queue empty,
 * < 0 = the status. One hypercall, no retry. */
int obtb_el2_dpx_get(struct obtb_el2 *e, unsigned d, unsigned *tag, unsigned *id, uint64_t *value, uint64_t *drive);
/* DPX_REPLY (op 10, display d): answer the call `tag` with rc (0 ok, 1 refused; 16 bits) and value (SetLinkRate: EL2 ignores it). Status of the hypercall. */
int obtb_el2_dpx_reply(struct obtb_el2 *e, unsigned d, unsigned tag, unsigned rc, uint64_t value);
/* DP_CLK (TB_SVC call 7): op QUERY / SET / STATUS. SET: then STATUS while PENDING, E_BUSY repeats, OBTB_EL2_DPCLK_DEADLINE_US from the first call.
 * QUERY / STATUS: retried while PENDING / E_BUSY. r[0..2] = x1..x3 of the last answer (r may be NULL). pclk / rate are used by SET only. */
enum obtb_el2_out obtb_el2_dpclk(struct obtb_el2 *e, unsigned port, unsigned op, unsigned pclk, unsigned rate, uint64_t r[3]);
enum obtb_el2_out obtb_el2_out_of(int64_t st);
const char *obtb_el2_out_name(enum obtb_el2_out o);

/* LSTX level for RELEASE_PORT from rc+0x0c (macOS off-leg: high when the cable is present and the level != 2, else low; the driver
 * runs with the cable present). */
unsigned obtb_el2_hold_for(uint32_t rc0c);
/* rc+0x0c for the next on-leg from the LSTX state QUERY reports: 2 after HOLD_LOW, else 3 (start | cable, as before). */
uint32_t obtb_el2_m3ctrl_for(unsigned lstx_state);
/* hold level for a stale release (PrepareHardware): the LSTX state QUERY reports if it is a hold, else HOLD_LOW */
unsigned obtb_el2_stale_hold(unsigned lstx_state);
/* Teardown of the domains step. 0: nothing to release (the ACIO on request was never issued: the QUERY before it failed, the port
 * is refused, no service), no call and no register read. 1: RELEASE_PORT with *hold. rc+0x0c (an ACIO register) is read through
 * rd_rc0c only when the LSTX step is done: ACIO is ON then (FUNC1 needs it, and only the driver lowers it), and the hold level
 * matters only with the pin at FUNC1; before that the hold is HOLD_LOW and EL2 ignores it. */
int obtb_el2_release_plan(int acio_requested, int lstx_done, uint32_t (*rd_rc0c)(void *ctx), void *ctx, unsigned *hold);
/* 1 when a RELEASE_PORT answer means EL2 holds nothing for the port: no service (-1), or E_HW with the port unavailable (refused at
 * init or by the launch re-check, before any write). */
int obtb_el2_nothing_held(enum obtb_el2_out o, uint64_t x1);

#ifdef __cplusplus
}
#endif
#endif
