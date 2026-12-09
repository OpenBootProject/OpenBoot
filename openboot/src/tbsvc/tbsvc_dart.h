/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_dart.h: TB_DART (0xC6000104) for the DART of a TB root (dart-apciec1 = port 2, dart-apciec2 = port 3; dart-apciec0 = port 1 never),
 * P2c plan 5.3 with the facts of P2C-CHECKS measured on dart-apciec1 (S_i2a = SID 255, version 0x204, 354/372 ns per DART access). dart-apciec2: the
 * ADT node is the same as dart-apciec1's apart from its address, dart-id and line (INFERRED same layout); INSTALL reads PARAMS and refuses another
 * version before any write. Pure logic: the DART registers go through an ops table (EL2 passes MMIO, the host test a fake register file);
 * no timer, no wait, no print, no global.
 *
 * Containment (the DART honours TCR only; the stream-enable bits do not contain anything, F18):
 *   - every SID that is neither bound nor the INTR2AXI stream gets TCR = 1 (translate) with TTBR = 0 (no table): a write is dropped and latched;
 *   - the bound SIDs (cfg.owned: SID 0 = the stream of a RID without a RID2SID entry, 1 and 2 = the dock endpoints) get the identity table of the
 *     guest window minus the EL2 holes (usbpt's table, the same TTBR value);
 *   - S_i2a (255) gets a one-page table of the AIC doorbell page (Form A) and its enable bit set (Form A delivers only with it, P2C-CHECKS exp 28/29).
 * Ops (x1 port 2 or 3, one instance per DART, tbdart_set picks it; x2 op, x3 unused):
 *   QUERY  (0): x1 = capability bits (TBDART_CAP_*), x2 = phase, x3 = accesses made by all calls so far.
 *   INSTALL(1): resumable. TBSVC_PENDING while it has more to do (call again), TBSVC_OK when every SID is audited; x1 = flags (TBDART_F_*).
 *   REMOVE (2): the bound SIDs and S_i2a go back to TCR = 1 / TTBR = 0, their enable bits are cleared, one flush per SID. PENDING / OK as INSTALL.
 *   STATUS (3): x1 = flags (flush busy read once), x2 = phase, x3 = accesses.
 * One call makes at most TBDART_CALL_ACCESSES register accesses (40 x ~0.37 us: the owner's 25 us per call).
 */
#ifndef TBSVC_DART_H
#define TBSVC_DART_H

#include <stdint.h>
#include "tbsvc.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TBDART_OP_QUERY 0u
#define TBDART_OP_INSTALL 1u
#define TBDART_OP_REMOVE 2u
#define TBDART_OP_STATUS 3u

#define TBDART_CAP_APCIEC1 (1u << 0) /* the port's root DART is served (name kept from the port-2-only ABI) */

#define TBDART_F_FLUSH_PENDING (1u << 0) /* the TLB command register still reads busy (read once, never waited for) */
#define TBDART_F_AUDITED (1u << 1)       /* every SID read back as installed */

#define TBDART_NSID 256u
#define TBDART_CALL_ACCESSES 40u /* per call, reads and writes together */
#define TBDART_VERSION 0x0204u   /* PARAMS p3 low 16 bits on dart-apciec1 (P2C-CHECKS: p3 = 0x2a2a0204) */

#define TBDART_OFF_PARAMS3 0x08u
#define TBDART_OFF_TLBCMD 0x80u
#define TBDART_OFF_ENSTREAM 0xc00u /* + 4 * (sid / 32), set only */
#define TBDART_OFF_DISSTREAM 0xc20u
#define TBDART_OFF_PROTECT 0x200u
#define TBDART_OFF_TCR 0x1000u  /* + 4 * sid */
#define TBDART_OFF_TTBR 0x1400u /* + 4 * sid */
#define TBDART_TCR_CLOSED 0x1u  /* translate, no bypass */
#define TBDART_TCR_TABLE 0x9u   /* translate + four-level, as usbpt_dart.h */
#define TBDART_TLB_BUSY 0x80000000u

enum tbdart_phase {
	TBDART_IDLE = 0,
	TBDART_SWEEP,  /* closing every SID that is not bound */
	TBDART_BIND,   /* the doorbell stream first, then the bound SIDs */
	TBDART_AUDIT,
	TBDART_UP,
	TBDART_FAILED, /* the audit failed: nothing is claimed; REMOVE is the way out */
	TBDART_UNBIND, /* REMOVE in progress: closing the bound SIDs */
	TBDART_UNBIND_AUDIT /* REMOVE: reading the bound SIDs back */
};

struct tbdart_ops {
	void *ctx;
	uint32_t (*rd)(void *ctx, uint32_t off);
	void (*wr)(void *ctx, uint32_t off, uint32_t val);
};

struct tbdart_cfg {
	unsigned port;        /* 2 or 3: the TB port of this DART; TBSVC_PRE_DART_UP is set in s->state[port] */
	uint32_t ttbr_guest;  /* TTBR register value of the identity table (valid bit set) */
	uint32_t ttbr_door;   /* TTBR register value of the one-page doorbell table (valid bit set) */
	uint32_t owned[8];    /* bitmap of the SIDs that carry ttbr_guest */
	uint32_t s_i2a;       /* the INTR2AXI stream (255) */
	int isolated;         /* the DART register page and the tables are out of the guest's reach (launch check) */
};

struct tbsvc_dart {
	struct tbdart_ops ops;
	struct tbdart_cfg cfg;
	uint8_t phase;
	uint8_t sub;          /* position inside the sid being bound */
	uint16_t cursor;
	uint32_t accesses;    /* all calls */
	uint32_t call_max;    /* most accesses of one call (never above TBDART_CALL_ACCESSES) */
	int ready;
};

/* 0 or TBSVC_E_INVAL: the config is rejected (port not 2 / 3, guest table or door table without a valid bit, S_i2a >= 256, S_i2a bound, nothing bound,
 * an unaligned or foreign table) */
int tbdart_init(struct tbsvc_dart *d, const struct tbdart_ops *ops, const struct tbdart_cfg *cfg);
int tbdart_sid_bound(const struct tbdart_cfg *c, unsigned sid);
/* the bound SIDs a guest RID2SID entry may name: cfg.owned without SID 0 and without S_i2a (the tbp0_ctx owned_sid bitmap) */
void tbdart_bindable(const struct tbdart_cfg *c, uint32_t out[8]);
/* handler of TBSVC_CALL_DART; hctx = struct tbsvc_dart. State bit TBSVC_PRE_DART_UP of cfg.port follows INSTALL / REMOVE. */
int tbdart_handler(struct tbsvc *s, void *hctx, const struct tbsvc_req *req, struct tbsvc_res *res);
/* the DARTs of all TB ports behind one TB_DART registration: dart[port] (NULL = not served, E_DENIED with nothing touched) */
struct tbdart_set {
	struct tbsvc_dart *dart[TBSVC_NPORTS + 1];
};
int tbdart_set_handler(struct tbsvc *s, void *hctx, const struct tbsvc_req *req, struct tbsvc_res *res);

#ifdef __cplusplus
}
#endif
#endif
