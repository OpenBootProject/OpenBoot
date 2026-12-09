/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* fabsim.h: parametric USB4 / Thunderbolt fabric simulator for libobcm host tests.
 *
 * A router graph with adapter lists that answers ring-0 control frames (config read / write,
 * router operations) and queues plug events. Host test code only; not part of any shipped binary.
 *
 * INDEPENDENCE): fabsim parses and builds frames with its own bit extraction and its
 * own table-driven CRC32C, never with obcm_pkt.c, so a codec bug does not cancel itself out.
 * It uses obcm_pkt.h only for opcode / register NAMES.
 *
 * LABELS: every behaviour that is not PROVEN is marked GUESS in fabsim.c. Presets:
 *   fabsim_preset_host       host router adapter map from the ADT portmap (PROVEN),
 *                              router behaviour GUESS
 *   fabsim_preset_ts5        TS5 Plus: observed on the reference system (macOS, 2026-12)
 *   fabsim_preset_xdr        Studio Display XDR router: observed on the reference system (macOS, 2026-12)
 */
#ifndef FABSIM_H
#define FABSIM_H

#include <stddef.h>
#include <stdint.h>
#include "tbcore_ops.h"
#include "obcm_pkt.h"

#define FABSIM_MAX_ROUTERS 8
#define FABSIM_MAX_ADAPTERS 24   /* adapter numbers 1..23 (JHL9580 class: max adapter 23, observed) */
#define FABSIM_CS_DW 64          /* modelled dwords per config space (GUESS) */
#define FABSIM_EVQ 8             /* queued event frames */

struct fabsim_adapter {
	uint32_t type;           /* ADP_CS_2 low 24 bits, 0 = absent. Placement at ADP_CS_2: GUESS */
	int peer_router;         /* -1 = no link */
	int peer_adapter;
	int disabled;
	uint32_t cs[FABSIM_CS_DW];
	/* obcm_enum additions (appended; zero = old behaviour) */
	int dual;                /* dual-link partner adapter (lane 2 of the pair), 0 = none */
	unsigned lane_cap;       /* offset of the lane capability in cs[], 0 = none; LANE_ADP_CS_1 = lane_cap + 1 */
	uint32_t train_reads;    /* the next N reads of LANE_ADP_CS_1 show state 1 (training) */
	int bond_reads_left;     /* -1 none; bonding completes when it reaches 0 (counts reads of LANE_ADP_CS_1) */
	int saved_peer_router, saved_peer_adapter, saved_valid;  /* remembered by fabsim_unplug for fabsim_replug */
	/* obcm_tunnel additions: path space (hop table, 2 dwords per HopID, offset HopID << 1) and counter space (3 dwords per
	 * counter). Allocated on first access; reads of an untouched entry return 0. Space layout GUESS (the offsets
	 * the CM uses are PROVEN). */
	uint32_t *hop;
	uint32_t *ctr;
	int not_impl;            /* adapter number not implemented: any access answers with the address error (code 2) */
	int hop_deact_err;       /* path-space write with DW0 valid clear answers the address error: 1 = after it took the words (HW tb5-w7e-3, TS5 PCIe up
				  * adapter 9: ERR_ADDR, readback valid 0), 2 = without taking them */
	/* obtb_dp additions: DP adapter capability offset (fabsim_add_dp_cap); a write of the DP status dword (cap + 6) with CMHS (bit 25) set
	 * completes the CM handshake at once (the router clears CMHS) unless cmhs_hang. GUESS: how fast a router answers. */
	unsigned dp_cap;
	int cmhs_hang;
};

struct fabsim_router {
	int used;
	int parent_router;       /* -1 for the host router */
	int parent_adapter;      /* adapter on the parent that leads here */
	unsigned max_adapter;
	uint32_t cs[FABSIM_CS_DW];
	struct fabsim_adapter ad[FABSIM_MAX_ADAPTERS];
	uint8_t *drom; size_t drom_len;
	uint32_t cap_supported;  /* bit n = capability n supported (GUESS) */
	uint32_t cap_enabled;
	int op_pending;          /* an op accepted, completion visible after op_reads_left reads of CS_26 */
	uint32_t op_reads_left;
	uint32_t op_result;      /* value CS_26 takes on completion */
	/* obcm_enum additions */
	uint32_t rr_delay_reads; /* the first N reads of CS_6 do not show RouterReady */
	int rr_hang;             /* RouterReady never shows */
	int cr_armed;            /* ROUTER_CS_5.CV was written */
	uint32_t cr_delay_reads; /* after CV: the first N reads of CS_6 do not show ConfigReady (bit 25) */
	int cr_hang;
	/* obcm_tunnel additions */
	int bar_valid;           /* router op 0x33 answers with bar[] (7 dwords: id in the low byte, value in 31:16) instead of "not supported" */
	uint32_t bar[7];
	/* obcm_event additions: sleep. ROUTER_CS_5 bit 0 (SLP) written -> ROUTER_CS_6 bit 0 (SLPR) shows after slp_delay_reads reads
	 * of CS_6 (GUESS: whether a router shows it late), never when slp_hang. slp_armed / sleeping are sim state. */
	uint32_t slp_delay_reads;
	int slp_hang;
	int slp_armed;
};

struct fabsim {
	const struct tb_ops *ops;
	struct fabsim_router r[FABSIM_MAX_ROUTERS];
	int nrouters;
	/* fault injection (test knobs) */
	int drop_next;           /* swallow the next request: no response */
	int corrupt_next;        /* flip one CRC bit in the next response */
	int truncate_next;       /* cut the next response by 4 bytes */
	int wrong_seq_next;      /* answer the next request with the sequence number + 1 */
	uint32_t op_busy_reads;  /* the Nth read of CS_26 after an op was accepted sees completion (N-1 reads show OV) */
	int op_hang;             /* router ops never complete */
	uint32_t bond_delay_reads; /* obcm_enum: LB completes after N reads of the entry port's LANE_ADP_CS_1 */
	int bond_never;            /* obcm_enum: LB never completes */
	/* counters */
	unsigned frames, reads, writes, errors_sent, ops_done;
	/* event queue */
	uint8_t evq[FABSIM_EVQ][16];
	unsigned ev_head, ev_count;
};

struct fabsim *fabsim_create(const struct tb_ops *ops);
void fabsim_destroy(struct fabsim *s);

int fabsim_add_router(struct fabsim *s, int parent_router, int parent_adapter, uint16_t vid, uint16_t did,
		      unsigned max_adapter, unsigned upstream_adapter);
int fabsim_set_adapter(struct fabsim *s, int r, unsigned a, uint32_t type);
int fabsim_set_drom(struct fabsim *s, int r, const uint8_t *drom, size_t len);
void fabsim_set_caps(struct fabsim *s, int r, uint32_t supported);

int fabsim_preset_host(struct fabsim *s);                 /* returns router index 0 */
int fabsim_preset_ts5(struct fabsim *s, int host);        /* TS5 behind host adapter 1 (observed shape, lane caps, DROM); returns router index */
int fabsim_preset_xdr(struct fabsim *s, int parent, unsigned parent_adapter); /* XDR router (observed shape, lane caps, DROM) */
/* Link host adp1 <-> ts5 adp1, ts5 adp3 <-> xdr1 adp1, xdr1 adp3 <-> xdr2 adp1 (and the second lane of each pair) at Gen4 with the
 * observed widths (two asymmetric links, one symmetric dual). */
int fabsim_link_h0_chain(struct fabsim *s, int host, int ts5, int xdr1, int xdr2);

/* ---- obcm_enum additions: lane adapters, capability chains, link state (all positions GUESS unless noted) ----
 * Lane capability at adapter dword 8 (id 1), USB4 port capability at 0x10 (id 6): the PLACEMENT is a GUESS, the
 * ids and the field positions inside (LANE_ADP_CS_0 widths 25:20, LANE_ADP_CS_1 target 9:4, LB 15, speed 19:16,
 * width 25:20, state 29:26; PORT_CS_19 = port cap + 0x13) are PROVEN by the observed behaviour of the reference system. */
void fabsim_add_lane_caps(struct fabsim *s, int r, unsigned a, unsigned widths, unsigned speeds);
void fabsim_set_dual(struct fabsim *s, int r, unsigned a, unsigned b);
/* Link two lane adapters: peers, state CL0 (2), speed code (8 Gen2 / 4 Gen3 / 2 Gen4), negotiated width 1. */
int fabsim_link_lanes(struct fabsim *s, int r1, unsigned a1, int r2, unsigned a2, unsigned speed);
void fabsim_lock_adapter(struct fabsim *s, int r, unsigned a);   /* ADP_CS_4 bit 31 set */
void fabsim_add_router_cap(struct fabsim *s, int r, unsigned id, unsigned off);
void fabsim_add_adapter_cap(struct fabsim *s, int r, unsigned a, unsigned id, unsigned off); /* adapter capability: ADP_CS_1 pointer chain */
void fabsim_add_dp_cap(struct fabsim *s, int r, unsigned a, unsigned off); /* DP adapter capability (id 4) with the CMHS behaviour above */
/* Re-link what fabsim_unplug broke at (r, a) and its dual, and queue a plug event (unplug bit clear). */
int fabsim_replug(struct fabsim *s, int r, unsigned a);

/* obcm_tunnel: answer router op 0x33 (Buffer Allocation Request) with these 7 dwords. GUESS: whether any real router does. */
void fabsim_set_bar(struct fabsim *s, int r, const uint32_t *dw7);

/* Route string (host format of obcm_pkt.h) to a router, computed from the links; 0 on failure. */
int fabsim_route_of(const struct fabsim *s, int router, uint64_t *route);

/* Hot unplug: break the link at (r, a), queue a plug event; the far router becomes unreachable. */
int fabsim_unplug(struct fabsim *s, int r, unsigned a);
/* Pop one queued event frame (plug event). Returns TB_OK or TB_ERR_TIMEOUT when none. */
int fabsim_pop_event(struct fabsim *s, uint8_t *buf, size_t cap, size_t *len, uint8_t *pdf);

/* Process one request frame. *rlen = 0 and TB_OK when no response is generated. */
int fabsim_handle(struct fabsim *s, const uint8_t *req, size_t len, uint8_t pdf,
		  uint8_t *resp, size_t cap, size_t *rlen, uint8_t *rpdf);

/* obcm_xport glue: xfer = fabsim_handle, TB_ERR_TIMEOUT when there is no response. */
int fabsim_xfer(void *ctx, const uint8_t *req, size_t reqlen, uint8_t pdf, uint8_t *resp, size_t cap,
		size_t *resplen, uint8_t *resp_pdf, uint32_t timeout_us);

#endif
