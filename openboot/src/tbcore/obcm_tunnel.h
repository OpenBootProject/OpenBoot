/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obcm_tunnel.h: libobcm tunnel path programming.
 *
 * Creates and tears down the paths of PCIe, USB3 and DP tunnels on top of the router model built by
 * obcm_enum: HopID and counter allocation (first-fit), initial / NFC credits, the hop table
 * packets, the activation order NFC -> counter clear -> hops last to first, and the teardown.
 *
 * Evidence: observed behaviour of the reference system (macOS); the path profiles below (PCU / USU / DPF =
 * the PCIe, USB3 and DP tunnel drivers, TBF = the Thunderbolt family driver) are its per-tunnel settings.
 * Labels PROVEN / INFERRED / UNKNOWN / GUESS as in the other libobcm files. Nothing is taken from Linux.
 *
 * What is NOT here: enabling the PCIe / USB3 / DP adapter itself (ADP_PCIE_CS_0 / USB3 CS /
 * ADP_DP_CS_0..1 HopID registers, which take the end HopIDs this module reports), TMU, CLx, bandwidth
 * (obcm_policy), plug event handling and power-down (obcm_event).
 *
 * PERFORMANCE: everything here runs once per tunnel create / destroy, driven by the
 * CM state machine. There is no steady-state work, no timer and no poll. The only waits are the 10 ms
 * pause per hop after an NFC deactivation (macOS 10 ms sleep, teardown only) and the optional QNE poll
 * hook (teardown only, bounded by the hook). No globals; one allocation (the context) through ops.
 */
#ifndef OBCM_TUNNEL_H
#define OBCM_TUNNEL_H

#include <stddef.h>
#include <stdint.h>
#include "obcm_enum.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- limits (our own sizing, not hardware facts) ---- */
#define OBCM_TUN_MAX 8u             /* concurrent tunnels: 1 PCIe + 1 USB3 + up to 4 DP + spare */
#define OBCM_TUN_PATHS 3u           /* DP: video, AUX Tx, AUX Rx */
#define OBCM_PATH_MAX_HOPS 8u       /* routers on a path (host + up to 7 levels) */
#define OBCM_TUN_USE_MAX 256u       /* HopID / counter records in use */

/* ---- tunnel kinds and path types ---- */
enum obcm_tun_kind {
	OBCM_TUN_PCIE = 1,
	OBCM_TUN_USB3 = 2,
	OBCM_TUN_DP = 3
};

/* "Tx" = the path whose source is on the host side (host adapter -> device adapter), "Rx" = the opposite
 * direction. DP: video and AUX Tx go host -> device, AUX Rx device -> host (the DP-IN adapter is the host side). */
enum obcm_ptype {
	OBCM_PT_NONE = 0,
	OBCM_PT_PCIE_TX = 1,
	OBCM_PT_PCIE_RX,
	OBCM_PT_USB3_TX,
	OBCM_PT_USB3_RX,
	OBCM_PT_DP_VIDEO,
	OBCM_PT_DP_AUX_TX,
	OBCM_PT_DP_AUX_RX
};

/* ---- hop table register layout (PROVEN, TBF getPacketForPath) ---- */
#define OBCM_HOP_DW0_NEXT_MASK 0x7ffu        /* next HopID bits 10:0 */
#define OBCM_HOP_DW0_OUT_SHIFT 11u           /* out adapter bits 16:11 */
#define OBCM_HOP_DW0_OUT_MASK 0x3fu
#define OBCM_HOP_DW0_CREDITS_SHIFT 17u       /* initial credits bits 24:17 */
#define OBCM_HOP_DW0_CREDITS_MASK 0xffu
#define OBCM_HOP_DW0_PMPS (1u << 24)         /* set on v2 lane hops when the path flag asks for it: flag UNKNOWN */
#define OBCM_HOP_DW0_VALID (1u << 31)
#define OBCM_HOP_DW1_WEIGHT_MASK 0xfu        /* bits 3:0 (macOS stores a byte; all values used are <= 3) */
#define OBCM_HOP_DW1_PRIO_SHIFT 8u           /* bits 10:8 */
#define OBCM_HOP_DW1_PRIO_MASK 0x7u
#define OBCM_HOP_DW1_DROP (1u << 11)
#define OBCM_HOP_DW1_CTR_SHIFT 12u           /* counter id bits 22:12 */
#define OBCM_HOP_DW1_CTR_MASK 0x7ffu
#define OBCM_HOP_DW1_CTR_EN (1u << 23)
#define OBCM_HOP_DW1_ING_FC (1u << 24)
#define OBCM_HOP_DW1_EG_FC (1u << 25)
#define OBCM_HOP_DW1_ING_SB (1u << 26)
#define OBCM_HOP_DW1_EG_SB (1u << 27)
/* Config spaces and offsets (PROVEN: doActivationWrite = space 0, 2 dwords, offset HopID << 1,
 * adapter = the in adapter; beginNextCounterClearWrite = space 3, 3 dwords of zero, offset
 * counter id * 3, adapter = the in adapter; NFC = adapter space dword 4, beginNextNFCActivation). */
#define OBCM_HOP_DW 2u
#define OBCM_COUNTER_DW 3u
#define OBCM_ADP_NFC_DW 4u                   /* ADP_CS_4 */
#define OBCM_ADP_NFC_MASK 0xfffffu           /* macOS compares (nfc + old) & 0xfffff with the total buffers (PROVEN); the field boundary itself INFERRED */
#define OBCM_HOP_ID_MAX 0x7ffu               /* min(port max, 0x7ff) */
#define OBCM_HOP_ID_LO 8u                    /* default range low end: 8 except for the local NHI adapter (1) */
#define OBCM_HOP_ID_FALLBACK 2u              /* a failed middle hop retries [2,2] */
#define OBCM_PORT_NOMAX_HOP 7u               /* a port whose max HopID <= 7 gets [2,2] */
/* Counter sets of an adapter: ADP_CS_1 bits 18:8. HW tb5-w6d-4: host lane adapters read 7, host PCIe / USB3 / DP IN 1, TS5 PCIe up 2,
 * TS5 USB3 up 1, XDR DP OUT 2; the counter clear of set 1 on the host DP IN got ERR_ADDR (tb5-w6d-2/3). Field placement INFERRED from
 * that match. A hop whose in adapter has no free set runs without a counter (no clear, no CTR_EN): GUESS, what macOS does there is
 * UNKNOWN. Value 0 = no limit known (the 11-bit field / opt.max_counters bound it). */
#define OBCM_ADP_CS1_CTR_SHIFT 8u
#define OBCM_ADP_CS1_CTR_MASK 0x7ffu
#define OBCM_NO_COUNTER 0xffffu              /* hop runs without a counter */

/* NFC deactivation pause: 10 ms sleep after every NFC write, teardown only (PROVEN). */
#define OBCM_NFC_DEACT_PAUSE_US 10000u

/* Buffer allocation request, router op 0x33, 7 result dwords: low byte = parameter id, bits 31:16 = value
 * (PROVEN code). Whether any device answers: UNKNOWN. */
#define OBCM_BAR_DWORDS 7u
#define OBCM_BAR_ID_MAX_USB3 1u
#define OBCM_BAR_ID_MIN_DP_AUX 2u
#define OBCM_BAR_ID_MIN_DP_MAIN 3u
#define OBCM_BAR_ID_MAX_PCIE 4u
#define OBCM_BAR_ID_MAX_HI 5u
#define OBCM_BAR_ID_MAX_USB_T2 6u
#define OBCM_BAR_NONE 0xffffu                /* "no recommendation" (getRecommendedCreditAllocation returns 0xffff) */

/* PCIe far-end credits by hardware bandwidth of the device upstream lane adapter, unit 100 Mb/s
 * (PROVEN code: > 0x18f -> 32, > 0xc7 -> 24, > 0x63 -> 16, else 7; the unit is INFERRED-strong). */
#define OBCM_PCIE_CR_T0 7u
#define OBCM_PCIE_CR_T1 16u
#define OBCM_PCIE_CR_T2 24u
#define OBCM_PCIE_CR_T3 32u
unsigned obcm_tun_far_credits(unsigned bw_100mbps);

/* Result codes of this module (negative, next to the OBCM_ERR_* of obcm_pkt.h) */
enum {
	OBCM_TUN_ERR_NOHOP = -48,     /* no free HopID in the range (also: a path would exceed the port limits) */
	OBCM_TUN_ERR_NOCOUNTER = -49, /* no free counter id */
	OBCM_TUN_ERR_TOPO = -50,      /* router / adapter does not fit the tunnel kind, or the path is too deep */
	OBCM_TUN_ERR_BUFFERS = -51,   /* NFC credits would exceed the adapter's total buffers (macOS: total buffers exceeded) */
	OBCM_TUN_ERR_FULL = -52       /* no free tunnel slot */
};

/* ---- model ---- */
struct obcm_hop {
	uint8_t router;      /* index into obcm_enum.rt */
	uint8_t in_adp, out_adp;
	uint8_t credits;     /* initial credits written in DW0 */
	uint8_t nfc;         /* NFC credits taken from the in adapter (0 = none) */
	uint8_t nfc_done;    /* the NFC credits were added (so teardown subtracts them) */
	uint8_t wr;          /* the hop table entry was written (valid) */
	uint16_t in_hop;     /* in HopID at the in adapter = hop table index */
	uint16_t out_hop;    /* next HopID */
	uint16_t counter;    /* counter id at the in adapter */
};

struct obcm_path {
	uint8_t type;        /* enum obcm_ptype */
	uint8_t nhops;
	uint8_t active;      /* all hops written */
	struct obcm_hop hop[OBCM_PATH_MAX_HOPS];
};

struct obcm_tunnel {
	uint8_t used;
	uint8_t kind;
	uint8_t src_router;  /* index of the router that holds host_adp: the host (0) for DP and for a tunnel to a router below the host, the parent for a deeper PCIe / USB3 link */
	uint8_t dev_router;  /* index of the device router */
	uint8_t host_adp;    /* adapter on src_router (PCIe down / USB3 down / DP-IN) */
	uint8_t dev_adp;     /* adapter on the device router (PCIe up / USB3 up / DP-OUT) */
	uint8_t npaths;
	uint8_t active;
	struct obcm_path path[OBCM_TUN_PATHS];
	/* DP: the end HopIDs the DP-IN adapter registers (ADP_DP_CS_0 / CS_1) must carry; 0 for other kinds */
	uint16_t dp_video_hop, dp_aux_tx_hop, dp_aux_rx_hop;
};

struct obcm_tun_use {
	uint8_t used;
	uint8_t router, adapter;
	uint8_t dir;         /* 0 = in set (hop table index at the adapter), 1 = out set */
	uint8_t owner;       /* tunnel slot + 1 */
	uint16_t hop;        /* HopID; 0xffff = record holds a counter only */
	uint16_t counter;    /* counter id; 0xffff = none */
};

struct obcm_tun_opts {
	/* Device adapter limits are read from the router in macOS; where they live is UNKNOWN. 0 = no limit beyond
	 * the 11-bit field. The host adapters take theirs from the ADT port-defaults (PROVEN). */
	uint16_t dev_max_hopid;
	uint16_t max_counters;   /* counter ids per adapter; 0 = bounded only by the 11-bit field */
	uint8_t no_alloc_request;/* skip router op 0x33 (macOS boot arg tb-port-disable-usb4-allocation) */
	uint8_t pmps;            /* path flag: value UNKNOWN, default off */
	/* Optional hook called after every hop deactivation write (macOS pollForQNE, TBF via
	 * slot 0x548; the register is UNKNOWN). May be NULL. Teardown only, the hook must be bounded. */
	int (*qne_poll)(void *ctx, uint64_t route, unsigned adapter);
	void *qne_ctx;
	uint32_t nfc_pause_us;   /* 0 = OBCM_NFC_DEACT_PAUSE_US */
};

struct obcm_tun_alloc {
	uint8_t tried;           /* op 0x33 was attempted */
	uint8_t have;            /* answered */
	uint16_t val[8];         /* by parameter id; OBCM_BAR_NONE when absent */
};

struct obcm_tun {
	struct obcm_enum *e;
	struct obcm_tun_opts opt;
	struct obcm_tunnel tun[OBCM_TUN_MAX];
	struct obcm_tun_use use[OBCM_TUN_USE_MAX];
	struct obcm_tun_alloc alloc[OBCM_ENUM_MAX_ROUTERS];
	/* counter sets per adapter, ADP_CS_1 bits 18:8, read on first use: 0 = not read, else 0x8000 | value (value 0 = no limit known) */
	uint16_t ctr_sets[OBCM_ENUM_MAX_ROUTERS][OBCM_ENUM_MAX_ADAPTERS];
	int last_error;
	unsigned deact_readback; /* hop deactivation writes answered with an error but read back with the valid bit clear (counted as done) */
};

struct obcm_tun *obcm_tun_create(struct obcm_enum *e, const struct obcm_tun_opts *opt);
void obcm_tun_destroy(struct obcm_tun *t);

/* Router op 0x33 on a device router; stores the answers for the credit override. A router that answers
 * "not supported" is recorded as having none (TB_OK). */
int obcm_tun_negotiate(struct obcm_tun *t, unsigned router);

/* Create a tunnel: negotiate (once per router on the path), allocate HopIDs and counters for all paths,
 * then program them in the macOS order. `*id` receives the tunnel slot. All-or-nothing: on failure whatever
 * was written is deactivated again and every HopID / counter is released. Creation order within a tunnel:
 * PCIe / USB3 Tx then Rx (PCU / USU createPaths build fTxPath first: INFERRED order for the writes), DP video,
 * AUX Tx, AUX Rx (type order, INFERRED). Each path: NFC first to last, counter clear last to first, hops last
 * to first (PROVEN). */
int obcm_tun_open(struct obcm_tun *t, unsigned kind, unsigned dev_router, unsigned host_adp, unsigned dev_adp,
		  unsigned *id);

/* Same, with the source router named: the router that holds `src_adp` (PCIe down / USB3 down / DP-IN) is `src_router`, an
 * ancestor of `dev_router` (0 = the host, what obcm_tun_open uses). PCIe and USB3 tunnels are hierarchical (each link
 * has its own tunnel from the parent's down adapter to the child's up adapter: HW H0 capture, "host3 -> TS5 9; TS5 A ->
 * XDR1 9; XDR1 A -> XDR2 9"), so a router at depth >= 2 gets its tunnel with src_router = its parent. */
int obcm_tun_open_between(struct obcm_tun *t, unsigned kind, unsigned src_router, unsigned dev_router, unsigned src_adp,
			  unsigned dev_adp, unsigned *id);

/* The PCIe down / USB3 down adapter of `router` that belongs to the downstream link whose lane adapter is `lane_adp`:
 * USB4 routers map the N-th downstream USB4 port (lane 0 adapters in adapter order, the upstream pair excluded) to the
 * N-th down adapter of the kind (USB4 specification port mapping; HW H0: TS5 port pair 3/4 -> PCIe down 0xA, host
 * pair 1/2 -> PCIe down 3). kind = OBCM_TUN_PCIE or OBCM_TUN_USB3. Returns the adapter number, 0 = no such adapter. */
unsigned obcm_tun_map_down(const struct obcm_enum *e, unsigned router, unsigned lane_adp, unsigned kind);

/* Normal teardown: paths in reverse order; per path hops last to first with the valid bit clear (and after each
 * write the optional QNE poll), then NFC credits subtracted first to last with a 10 ms pause each (PROVEN order:
 * deactivate -> startHopDeactivations -> startNFCDeactivation, TBF). No counter clear on teardown (INFERRED: none
 * in the deactivation chain words it differently). Releases the HopIDs and counters. */
int obcm_tun_close(struct obcm_tun *t, unsigned id);

/* The device router (or one below it) is gone: write nothing to unreachable routers, best-effort deactivate the
 * hops on routers that are still reachable, free everything. Returns the number of tunnels released. */
unsigned obcm_tun_router_lost(struct obcm_tun *t, unsigned router);

struct obcm_tunnel *obcm_tun_get(struct obcm_tun *t, unsigned id);

#ifdef __cplusplus
}
#endif

#endif /* OBCM_TUNNEL_H */
