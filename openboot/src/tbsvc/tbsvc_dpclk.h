/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_dpclk.h: the DP_CLK call (TB_SVC call 7, TBSVC_CALL_DPCLK) of the EL2 TB service: the PHY side of pixel clock 1 of a DP tunnel
 * of port 2 (atc1) or port 3 (atc2), as a resumable job (tbcore/dp_phyclk.c) driven by the guest's own calls. Pure: every register
 * access goes through the hw callbacks and, before that, through dpclk_access_check; no global, no wait, no print. The EL2 glue is
 * tbsvc_dpclk_el2.c. Built only into OB_DCPX=1 + TB_SVC_PWR=1 images (a tunnel is bound by the OB_DCPX session).
 *
 * ABI (x1 port 2 or 3, x2 op, x3 for SET; port 1 is refused by the dispatcher before the handler):
 *   QUERY  (0): read only, needs TBSVC_PRE_ATC_PS. x1 = PS word of COMMON_DP_0 | ClkGenSOC DP0 word << 32; x2 = CFG_BLK +0x14 | +0x18 << 32;
 *               x3 = +0x1c | job << 32 (job: 0 no job running, else 1 + TB_PCLK_J_* stage). Five 32-bit reads, one of them PMGR (the slow class).
 *   SET    (1): x3 = pclk (bits 0..7, 1 only) | rate << 8 (0, 0x06, 0x0a, 0x14, 0x1e). Needs TBSVC_PRE_ATC_PS; a nonzero rate also needs a DPX
 *               tunnel bound on (port, dpin pclk-1). Starts the job: TBSVC_PENDING (<= 3 accesses).
 *   STATUS (2): steps the job one stage (<= 2 accesses): TBSVC_PENDING, TBSVC_OK (x1 = rate), or the error of the job (repeated until the next SET).
 * Errors: E_INVAL (op, pclk, rate, extra bits), E_PRECOND, E_BUSY (job running or port lock held), E_HW (PS gate not on, port refused at init),
 * E_TIMEOUT (8 ms source / 5 ms switch ceilings on the caller's clock; nothing written after), E_DENIED (the allow table refused an access: the
 * job ends, the address is kept). One job per port.
 */
#ifndef TBSVC_DPCLK_H
#define TBSVC_DPCLK_H

#include <stdint.h>
#include "tbsvc.h"
#include "../tbcore/dp_phyclk.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { TBSVC_DPCLK_QUERY = 0, TBSVC_DPCLK_SET = 1, TBSVC_DPCLK_STATUS = 2 };

struct tbsvc_dpclk_hw {
	void *ctx;
	uint32_t (*rd)(void *ctx, uint64_t pa);
	void (*wr)(void *ctx, uint64_t pa, uint32_t v);
	uint64_t (*now_us)(void *ctx);
	int (*trylock)(void *ctx, unsigned port); /* 1 = taken; per port; never spun on */
	void (*unlock)(void *ctx, unsigned port);
	int (*pwr_trylock)(void *ctx); /* the TB_PWR lock, which guards the ATC power state this call checks: held for the whole call; 1 = taken; never spun on */
	void (*pwr_unlock)(void *ctx);
	int (*bound)(void *ctx, unsigned port, unsigned k); /* a DPX tunnel is bound on (port, dp-in k) */
};

struct tbsvc_dpclk_port {
	int avail; /* 0: refused at init (ADT row does not match the table) */
	struct tb_pclk_cfg cfg;
	struct tb_pclk_job job;
	int active;     /* a job is running */
	int have_final; /* a job has finished since the last SET */
	int final;      /* its TBSVC_* result */
	unsigned rate;
};

struct tbsvc_dpclk {
	const struct tbsvc_dpclk_hw *hw;
	struct tbsvc_dpclk_port p[2]; /* port 2, port 3 */
	uint32_t calls, pending, ok, err, denied, timeouts, busy;
	uint64_t last_denied_pa;
};

/* The table's addresses of a port (2 or 3): the clock words and PS words of the dpclk table, and the CFG_BLK base the ADT row 39 of
 * atc-phy(port-1) must have. 0 on a bad port. */
int tbsvc_dpclk_cfg(unsigned port, struct tb_pclk_cfg *cfg);

void tbsvc_dpclk_init(struct tbsvc_dpclk *d, const struct tbsvc_dpclk_hw *hw);
/* a port is served only after this (its cfg must come from tbsvc_dpclk_cfg) */
void tbsvc_dpclk_enable(struct tbsvc_dpclk *d, unsigned port, const struct tb_pclk_cfg *cfg);

/* tbsvc_handler_fn of TBSVC_CALL_DPCLK; hctx = struct tbsvc_dpclk */
int tbsvc_dpclk_handler(struct tbsvc *s, void *hctx, const struct tbsvc_req *req, struct tbsvc_res *res);

#ifdef __cplusplus
}
#endif

#endif
