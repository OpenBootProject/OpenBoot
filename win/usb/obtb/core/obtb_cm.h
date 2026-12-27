/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_cm: the connection manager on ring 0 after the router-0 read (obtb step ENUM): the ring transport for libobcm and the
 * enumeration sequence of tbmon `tb enum <port>` (openboot/src/soc/t6050/tbmon_w.c cmd_enum, HW PASS tb5-w6a-8 and tb5-w9f-6:
 * TBV H7 PASS route=0x1 vid=8087 did=5786; TBV H8 PASS routers=3, the TS5 Plus and both Studio Display XDR routers). Pure logic,
 * host-tested by tests/tb_host/test_obtb_cm.c (a fake NHI ring over fabsim).
 *
 * Transport: the ring-0 page of obtb_ring0 (identity DART, 8 entries, 256-byte frames). Ring indices go on from where the router-0
 * read left them (TX producer 1, RX descriptor 0 consumed, 0..3 posted); every RX descriptor gets a buffer at RXB + 256 * i, TX slot
 * buffers sit at OBTB_CM_TXB + 256 * slot. Plug events are acknowledged WITHOUT the CM bit (HW tb5-w6a-7: an ack that kept the bit came
 * back to us and the router repeated the event every notification timeout); a notification (event code >= 0x20) gets a notification
 * ack (pdf 4, route header only); an error notification (code < 0x20, not 7) that arrives for a pending request is that request's
 * error (HW tb5-w6a-3: route 0x1 read answered by route 0 with ERR_CONN). Adapters that answer ERR_ADDR are skipped inside obcm_enum.
 *
 * Sequence (cmd_enum, flags 0): host router CS 0..7; ROUTER_CS_3 V and the CM version 0x20 in CS_4 when V is clear (HW tb5-w6a-2: until
 * V is set the host answers router space only and sends no plug event); the Apple VSE cable word (host router VSE + 1) from the port
 * controller's data status word (tbcore/cable_word.h); host lane adapters 1 and 2 logged and unlocked; link wait on host adapter 1
 * (lane state CL0..up, or a plug event for it; ceiling 5 s, poll interval 1 ms); route 0x1 CS 0..4 = H7; obcm_enum_run = H8 (PASS
 * when the router at the port is configured: obtb_cm_topo_ok; a display plugged in directly is one router, the TS5 chain three). Every wait is bounded; the event alternative is the ring-0 RX interrupt, not armed yet. Config space
 * writes are volatile.
 */
#ifndef OBTB_CM_H
#define OBTB_CM_H

#include <stddef.h>
#include <stdint.h>
#include "tbcore_ops.h"
#include "obcm_pkt.h"
#include "obcm_enum.h"
#include "obcm_policy.h"
#include "obcm_event.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OBTB_CM_NENT 8u
#define OBTB_CM_TXB 0xc00u      /* TX slot buffers, 256 bytes each (the router-0 read used TXB 0x200 for slot 0) */
#define OBTB_CM_NPLUG 16u
#define OBTB_CM_TX_US 100000u   /* TX completion ceiling */
#define OBTB_CM_LINK_US 5000000u /* link wait ceiling (macOS: Gen4 training about 1 s) */
#define OBTB_CM_XFER_US 50000u  /* per config transaction */

struct obtb_cm_io {
	void *ctx;
	uint32_t (*rd)(void *ctx, uint32_t off);          /* NHI row register at off */
	void (*wr)(void *ctx, uint32_t off, uint32_t v);
	uint64_t (*now_us)(void *ctx);                    /* monotonic */
	void (*pause_us)(void *ctx, uint32_t us);         /* the poll interval of a bounded wait */
	void (*sync)(void *ctx);                          /* order DMA memory against the doorbell write (barrier) */
	void (*log)(void *ctx, const char *fmt, ...);     /* one line, no newline */
	/* optional (NULL = poll with pause_us): wait at most us for the next RX ring-0 completion event (the RX0 interrupt); returns early
	 * on the event, the caller re-checks the ring either way. Only the RX wait of a transaction uses it. */
	void (*wait_rx)(void *ctx, uint32_t us);
};

struct obtb_cm_plug {
	uint64_t route;
	uint8_t adapter, unplug;
};

struct obtb_cm {
	const struct obtb_cm_io *io;
	uint8_t *page;  /* the ring-0 DMA page (OBTB_R0_PAGE bytes), CPU view */
	uint64_t iova;  /* its device address */
	unsigned tx, rx_tail, rx_head;
	unsigned nplug, nnotif, nother, nreqerr;
	struct obtb_cm_plug plug[OBTB_CM_NPLUG];
	struct obcm_xport xp;
	struct obcm_cfg cfg;
	int stuck;      /* a TX did not complete: nothing more is sent */
	int verbose;    /* 1: one line per plug event / notification (else counted only) */
	int no_tmu;     /* lab switch: no TMU setup inside the enumeration (diagnosis, tbmon `tb enum` flag 0x20) */
	struct obcm_policy *pol; /* the TMU policy of the enumeration (obcm_policy_attach_tmu); lives with the enum context */
	struct obcm_ev *ev;      /* optional: plug events and notifications are also queued here (obcm_ev_frame, no I/O); the owner runs obcm_ev_run */
	unsigned ev_frames;      /* frames handed to ev */
};

/* Result of obtb_cm_enum. stage: NULL on H8 PASS, else the first failing stage ("host-read", "host-configure", "device-read",
 * "adt", "alloc", "routers"). */
struct obtb_cm_res {
	int h7, h8;
	uint16_t vid, did;      /* route 0x1 ROUTER_CS_0 */
	unsigned devs;          /* device routers found by obcm_enum_run */
	int r;
	uint32_t last_error;
	unsigned lane_st;
	int plug1;
	const char *stage;
	char ids[96];           /* " <route>=<vid>:<did>" per device router, as the monitor's H8 line */
};

/* Take over the rings after the router-0 read: tx_index_word = the TX descriptor index register (producer in 15:0 of what the read
 * left, as the monitor reads it), RX: descriptor 0 consumed, 0..3 posted; posts the rest and rings the RX doorbell. */
void obtb_cm_init(struct obtb_cm *m, const struct obtb_cm_io *io, const struct tb_ops *ops, uint8_t *page, uint64_t iova,
		  uint32_t tx_index_word);
/* Handle everything that already arrived (plug events, notifications). */
void obtb_cm_drain(struct obtb_cm *m);
/* The sequence above. hs: the host's static data (from the TBN node _DSD); have_hpm / hpm_raw: the port controller's data status
 * word (0x5f) for the cable word (no word: the cable word is not written, as monitor flag 4). *out_e gets the enumeration context on
 * H7 PASS (the caller destroys it with obcm_enum_destroy), NULL otherwise. Returns 0 when H8 passed, else a negative code. */
int obtb_cm_enum(struct obtb_cm *m, const struct obcm_host_static *hs, int have_hpm, uint32_t hpm_raw, struct obcm_enum **out_e,
		 struct obtb_cm_res *res);

/* Destroy the enumeration context and its TMU policy (policy first). e may be NULL. */
void obtb_cm_release(struct obtb_cm *m, struct obcm_enum *e);
/* The capability of id on an adapter: *off = its config offset, 0 when absent; 0 or a negative code. */
int obtb_cm_find_cap(struct obtb_cm *m, uint64_t route, unsigned adp, unsigned id, unsigned *off);

/* The topology is usable: a device router sits directly behind the host and is configured (CV done). Deeper routers are optional: a chain that
 * lost one, or a display or dock alone, still gets its tunnels, and plug events bring what comes later. */
int obtb_cm_topo_ok(const struct obcm_enum *e);

/* Pieces exposed for tests. */
int obtb_cm_xfer(void *ctx, const uint8_t *req, size_t reqlen, uint8_t pdf, uint8_t *resp, size_t cap, size_t *resplen,
		 uint8_t *resp_pdf, uint32_t timeout_us);
int obtb_cm_tx(struct obtb_cm *m, const uint8_t *f, size_t n, unsigned pdf);
/* The cable word from a raw data status word: 0 when written or already equal. */
int obtb_cm_cable_word(struct obtb_cm *m, uint32_t hpm_raw);

#ifdef __cplusplus
}
#endif

#endif
