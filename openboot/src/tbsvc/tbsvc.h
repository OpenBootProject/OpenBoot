/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc.h: the EL2 Thunderbolt service dispatcher. Handlers are registered by the platform code; none is registered yet.
 *
 * PERFORMANCE: the dispatcher runs only when the guest issues one of its HVCs. It owns no timer, no thread, no poll and no
 * interrupt; an idle dock costs zero wake-ups. It never waits: any bounded bring-up wait belongs to a handler and goes
 * through the ops table. Port 1 (the debug link) is refused before any handler is reached.
 *
 * Switch: TB_SVC (Makefile, default off, refused with RELEASE=1). With it off none of these files is compiled or linked and
 * the image is byte-identical to a build without them.
 *
 * ABI (proposed; the ids are reserved in uefi/OpenBootPkg/Include/ABI-NUMBERS.md as a RESERVED hvc block 0xC6000100..0xC6000106;
 * the defines are spelled without HVC_FID so the ABI check does not see them until the rows are flipped to defined):
 *   x0 = FID, x1..x4 = arguments, return x0 = status (TBSVC_OK, TBSVC_PENDING for TB_PWR, or a negative TBSVC_E_*), x1..x3 = results.
 * x1 is the port for every call except TB_MON.
 */
#ifndef TBSVC_H
#define TBSVC_H

#include <stdint.h>
#include "../tbcore/tbcore_ops.h"
#include "tbsvc_allow.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TBSVC_FID_BASE 0xC6000100U
enum tbsvc_call {
	TBSVC_CALL_PWR = 0,  /* TB_PWR: x1 port, x2 op, x3 arg (tbsvc_pwr.h) */
	TBSVC_CALL_HPM_GET,  /* TB_HPM_GET: x1 port (tbsvc_hpm.h): x1 flags (byte 4 in bits 8..15), x3 bytes 0..3 */
	TBSVC_CALL_HPM_ACK,  /* TB_HPM_ACK: x1 port, x2 seq */
	TBSVC_CALL_HPM_CMD,  /* TB_HPM_CMD: x1 port, x2 4CC, x3/x4 payload (defined by the handler) */
	TBSVC_CALL_DART,     /* TB_DART: x1 port, x2 op */
	TBSVC_CALL_RC,       /* TB_RC: x1 port, x2 op */
	TBSVC_CALL_MON,      /* TB_MON: x1 command (monitor build only, switch TB_MON; no port) */
	TBSVC_CALL_DPCLK,    /* DP_CLK (W2, OB_DCPX + TB_SVC_PWR): x1 port (2, 3), x2 op QUERY 0 / SET 1 / STATUS 2, x3 pclk (bits 0..7) | rate << 8 */
	TBSVC_NCALLS
};
#define TBSVC_FID(call) (TBSVC_FID_BASE + (uint32_t)(call))

struct tbsvc_req {
	uint32_t call; /* enum tbsvc_call */
	uint32_t port; /* decoded from x1 for every call but TB_MON (0 there) */
	uint64_t a[4]; /* x1..x4 as received */
};
struct tbsvc_res {
	uint64_t r[3]; /* x1..x3 back */
};

struct tbsvc;
/* A handler returns TBSVC_OK, TBSVC_PENDING (TB_PWR) or a negative TBSVC_E_*. It is called with the lock held (if any); it may use s->ops for a
 * bounded bring-up wait and must update the port state with tbsvc_state_set when a domain changes. */
typedef int (*tbsvc_handler_fn)(struct tbsvc *s, void *hctx, const struct tbsvc_req *req, struct tbsvc_res *res);

struct tbsvc_plat { /* optional serialisation between guest vCPUs; both may be NULL (host tests) */
	void *ctx;
	void (*lock)(void *ctx);
	void (*unlock)(void *ctx);
};

struct tbsvc {
	const struct tb_ops *ops;     /* for the handlers; the dispatcher itself never uses it */
	const struct tbsvc_tabs *tabs; 
	struct tbsvc_plat plat;
	tbsvc_handler_fn handler[TBSVC_NCALLS];
	void *hctx[TBSVC_NCALLS];
	uint16_t state[TBSVC_NPORTS + 1]; /* TBSVC_PRE_* bits per port, slot 0 unused */
	uint32_t count[TBSVC_NCALLS];     /* calls that reached the handler */
	uint32_t refused;                 /* calls refused before a handler (port 1, bad port, no handler, bad FID) */
	uint32_t refused_port1;           /* subset of refused: port 1 */
};

void tbsvc_init(struct tbsvc *s, const struct tb_ops *ops, const struct tbsvc_tabs *tabs, const struct tbsvc_plat *plat);
/* Register (h != NULL) or clear (h == NULL) the handler of one call. TB_MON is registered only by a TB_MON build. */
int tbsvc_register(struct tbsvc *s, enum tbsvc_call call, tbsvc_handler_fn h, void *hctx);

/* 1 when `fid` belongs to the TB block. Constant-time, no state: the only thing EL2 does for a TB_SVC image on a foreign HVC. */
static inline int tbsvc_fid_is_ours(uint64_t fid)
{
	return fid >= TBSVC_FID_BASE && fid < TBSVC_FID_BASE + TBSVC_NCALLS;
}

/* Dispatch one call. `a` = x1..x4. `r[0]` = status as a signed value, r[1..3] = results. Always returns the status too. */
int64_t tbsvc_dispatch(struct tbsvc *s, uint64_t fid, const uint64_t a[4], uint64_t r[4]);

/* Port state, for the handlers that own a domain (and for the tests). Port outside 2..3 is ignored. */
void tbsvc_state_set(struct tbsvc *s, unsigned port, uint16_t set, uint16_t clear);
uint16_t tbsvc_state_get(const struct tbsvc *s, unsigned port);

/* The guarded-access check of a monitor / stage-2 handler: tbsvc_allow_check with this service's tables and state. */
int tbsvc_access_check(const struct tbsvc *s, unsigned who, uint64_t pa, uint64_t len, unsigned acc,
		       const struct tbsvc_win **hit);

#ifdef __cplusplus
}
#endif

#endif /* TBSVC_H */
