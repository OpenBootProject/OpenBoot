/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obcm_enum.h: libobcm router enumeration and link bring-up.
 *
 * Builds the host router from ADT static data, discovers child routers, runs the per-router
 * bring-up in the macOS order, bonds lanes, enables Gen4 link recovery and finishes the router
 * configuration. Tunnels (obcm_tunnel), TMU / CLx / asymmetric policy (obcm_policy) are NOT here; obcm_enum leaves hooks.
 *
 * Evidence: observed behaviour of the reference system (macOS). Labels PROVEN / INFERRED / UNKNOWN / GUESS
 * as in the other libobcm files. Nothing is taken from Linux.
 *
 * PERFORMANCE: enumeration is event driven: it runs once per cable event
 * (obcm_enum_run on a plug, obcm_enum_plug on a plug event). Every wait in here is a bounded
 * bring-up wait made of config reads separated by ops->delay_us; none runs in steady state, and
 * after the enumeration returns the module does nothing until the next event. No globals, no
 * allocation except the one context object created by obcm_enum_create.
 */
#ifndef OBCM_ENUM_H
#define OBCM_ENUM_H

#include <stddef.h>
#include <stdint.h>
#include "obcm_pkt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- limits (our own sizing, not hardware facts) ---- */
#define OBCM_ENUM_MAX_ROUTERS 12u
#define OBCM_ENUM_MAX_ADAPTERS 32u   /* adapter numbers 1..31; the host has 11 (PROVEN, ADT portmap) */
#define OBCM_DROM_MAX 512u           /* the Apple host DROM is 108 bytes (PROVEN, ADT) */

/* ---- adapter types (low 24 bits of the type word) ---- */
/* PROVEN for the host: ADT portmap values. The device-side placement at ADP_CS_2 bits 23:0 is
 * INFERRED (USB4 spec convention, not established). */
#define OBCM_ADP_TYPE_MASK 0xffffffu
#define OBCM_ADP_LANE 0x000001u
#define OBCM_ADP_NHI 0x000002u
#define OBCM_ADP_PCIE_DOWN 0x100101u
#define OBCM_ADP_PCIE_UP 0x100102u   /* observed on the reference system (macOS, 2026-12), dock and display; the host never has one */
#define OBCM_ADP_USB3_DOWN 0x200101u
#define OBCM_ADP_USB3_UP 0x200102u   /* observed on the reference system (macOS, 2026-12) */
#define OBCM_ADP_DP_IN 0x0e0101u
#define OBCM_ADP_DP_OUT 0x0e0102u
#define OBCM_ADP_GENT_DOWN 0x210101u

/* ---- adapter config space ---- */
#define OBCM_ADP_CS_0 0u        /* vendor 15:0, product 31:16 (HW tb5-w6a-2: host adapter 1 reads 0x201205ac) */
#define OBCM_ADP_CS_1 1u        /* bits 7:0 = pointer to the first capability (HW tb5-w6a-2: host adapter 1 reads 0x00180709) */
#define OBCM_ADP_CS_2 2u        /* adapter type, bits 23:0 (INFERRED location) */
#define OBCM_ADP_CS_4 4u
#define OBCM_ADP_CS_4_LCK (1u << 31)   /* PROVEN: unlockPort clears ADP_CS_4 bit 31 */
#define OBCM_ADP_HDR_DW 5u      /* port scan reads ADP_CS_0..4: the size macOS reads is UNKNOWN (GUESS) */

/* ---- capability chain ---- */
/* The cap header dword: ID bits 15:8 PROVEN (findCapability mask 0xff00, ids 1 lane / 3 TMU / 6 USB4
 * port); next pointer bits 7:0 INFERRED (USB4 spec convention). A zero pointer ends the chain. */
#define OBCM_CAP_NEXT_MASK 0xffu
#define OBCM_CAP_ID_SHIFT 8u
#define OBCM_CAP_ID_MASK 0xffu
#define OBCM_CAPID_LANE 1u
#define OBCM_CAPID_TMU 3u
#define OBCM_CAPID_VSE 5u       /* Apple VSE: mask 0xffff00 value 0x500, vsec id 0; id in bits 23:16 INFERRED */
#define OBCM_CAPID_USB4_PORT 6u
#define OBCM_CAP_CHAIN_MAX 16u  /* our own loop bound */
/* Router config space: the first capability pointer is ROUTER_CS_1 bits 7:0 (INFERRED: macOS keeps those
 * bits when it rewrites CS_1 with `old & 0xff8fc0ff`, which implies they are not CM fields). */
#define OBCM_ROUTER_CS_0 0u
#define OBCM_ROUTER_CS_1 1u
#define OBCM_ROUTER_CS_2 2u
#define OBCM_ROUTER_CS_3 3u

/* ROUTER_CS_1 / CS_3 fields (PROVEN, macOS updateTopologyID) */
#define OBCM_CS1_KEEP_MASK 0xff8fc0ffu          /* bits kept from the old value */
#define OBCM_CS1_UPSTREAM_SHIFT 8u
#define OBCM_CS1_MAXADP_SHIFT 14u
#define OBCM_CS1_DEPTH_SHIFT 20u
#define OBCM_CS3_VALID (1u << 31)
#define OBCM_ROUTE_BITS_MASK 0x003fffffffffffffull   /* child route is masked to 54 bits */
/* ROUTER_CS_4: USB4 version bits 31:24, ROUTER_CS_4 bits 31:30 != 0 means USB4 v2 */
#define OBCM_CS4_USB4V2_MASK 0xc0000000u
/* CS_6 */
#define OBCM_CS6_CONFIG_READY (1u << 25)   /* CR */
#define OBCM_CS5_BIT28_HSGT (1u << 28)     /* Apple's "HSGT" (Gen-T) enable; spec name UNKNOWN */
#define OBCM_CM_VERSION 0x20u              /* getCMVersion */
#define OBCM_CM_VERSION_V1 0x10u           /* written when the router reports USB4 v1 */
#define OBCM_DID_JHL9580 0x5786u           /* special-cased by macOS */

/* ---- lane adapter registers (relative to the lane capability) ---- */
#define OBCM_LANE_CS_0 0u
#define OBCM_LANE_CS_1 1u
#define OBCM_LANE0_SUPPORTED_WIDTH_SHIFT 20u   /* LANE_ADP_CS_0 bits 25:20 */
#define OBCM_LANE0_SUPPORTED_WIDTH_MASK 0x3fu
#define OBCM_LANE1_TARGET_MASK_KEEP 0xfffffc0fu /* setTargetLinkWidthToMax keeps these bits */
#define OBCM_LANE1_TARGET_SHIFT 4u
#define OBCM_LANE1_TARGET_DUAL 0x30u
#define OBCM_LANE1_LB (1u << 15)               /* lane bonding, written on the entry port */
#define OBCM_LANE1_SPEED_SHIFT 16u             /* current link speed bits 19:16 */
#define OBCM_LANE1_SPEED_MASK 0xfu
#define OBCM_LANE1_WIDTH_SHIFT 20u             /* negotiated width bits 25:20 */
#define OBCM_LANE1_WIDTH_MASK 0x3fu
#define OBCM_LANE1_STATE_SHIFT 26u             /* adapter state bits 29:26; 2..6 = CL0..CL2 = up */
#define OBCM_LANE1_STATE_MASK 0xfu
#define OBCM_LANE_STATE_TRAINING 1u            /* PROVEN: "in state 1 (training)" */
#define OBCM_LANE_STATE_CL0 2u
#define OBCM_LANE_STATE_UP_MAX 6u
#define OBCM_LANE_SPEED_GEN4 2u                /* speed codes are one-hot: 8 Gen2, 4 Gen3, 2 Gen4 */
#define OBCM_LANE_SPEED_GEN3 4u
#define OBCM_LANE_SPEED_GEN2 8u
#define OBCM_LANE_WIDTH_DUAL 2u
/* Bonding poll: LANE_ADP_CS_1 & 0x3f00000 == 0x200000, interval 1000, count 500. The interval
 * unit is UNKNOWN: the reference system appears to read it as ms from the log "bonding took %llu ms"; we use microseconds, like the
 * router-op poll (500 us delay) - 500 ms total instead of 500 s. Bring-up only. */
#define OBCM_BOND_POLL_MASK 0x3f00000u
#define OBCM_BOND_POLL_WANT 0x200000u
#define OBCM_BOND_POLL_INTERVAL_US 1000u
#define OBCM_BOND_POLL_TRIES 500u
/* Link-training wait: 2000 ms. Bring-up only; the event alternative
 * is the lane state change plug event. */
#define OBCM_LINK_TRAIN_TIMEOUT_MS 2000u
/* PORT_CS_18 / PORT_CS_19 offsets inside the USB4 port capability: CS_19 = cap + 0x13 (PROVEN) */
#define OBCM_PORTCAP_CS18 0x12u    /* INFERRED from CS_19 = +0x13 and the USB4 specification numbering */
#define OBCM_PORTCAP_CS19 0x13u
#define OBCM_PORT_CS19_PID (1u << 4)    /* bits 4:3 = PID, PC, mask 0x18 */
#define OBCM_PORT_CS19_CFG_MASK 0x18u
/* RR / CR polls: ROUTER_CS_6 bit 24, 1000 x 1000 (interval us INFERRED); CR bit 25 1000 x 1000
 * (from the observed finishConfigureRouter sequence). */
#define OBCM_CS_POLL_INTERVAL_US 1000u
#define OBCM_CS_POLL_TRIES 1000u

/* ---- host static data (ADT acio node), supplied by UEFI / the platform ---- */
struct obcm_host_static {
	uint16_t vid, did;               /* ADT vid-did, decoded: VID 0x05AC DID 0x2012 (PROVEN, M5 ADT) */
	uint32_t spec_version;           /* ADT spec-version: 0x40 = USB4 v2 */
	uint32_t link_width_default;     /* supported 23:16 / target 15:8 / current 7:0 (PROVEN split, staticLinkAll) */
	uint32_t link_speed_default;
	unsigned nports;                 /* number of portmap entries, adapter numbers 1..nports */
	const uint32_t *portmap;         /* adapter types, entry i = adapter i + 1 */
	const uint32_t *port_defaults;   /* A = max in HopID [10:0], B = max out HopID [21:11], C = credits [31:22] */
	const uint8_t *drom;             /* ADT thunderbolt-drom (108 bytes) */
	size_t drom_len;
	int have_uid;                    /* when set, uid replaces the template UID (INFERRED fill, see obcm_drom_set_uid) */
	uint64_t uid;
};

/* ---- parsed model ---- */
struct obcm_adapter {
	uint8_t present;
	uint8_t disabled;       /* CM-side flag only: disablePort is a flag plus a republish, no register write */
	uint8_t unused;         /* set when a bond failed (disableUnusedLinks); rule UNKNOWN, no register write */
	uint8_t lane;           /* 1 or 2: DROM link_nr + 1, default 1 (assignLanes) */
	uint8_t dual;           /* dual-link partner adapter number, 0 = none (assignDualLinkPorts) */
	uint8_t cap_lane;       /* offset of the lane capability, 0 = none */
	uint8_t cap_usb4;       /* offset of the USB4 port capability, 0 = none */
	uint8_t child;          /* router index + 1 of the router below this adapter, 0 = none */
	uint8_t link_up;        /* lane state CL0..CL2 seen at the last read (CM state) */
	uint8_t last_width;     /* last negotiated link width (CM state, default 0) */
	uint32_t type;          /* adapter type word */
	uint32_t hop_defaults;  /* host only: port-defaults word */
};

struct obcm_router {
	uint8_t used;
	uint8_t is_host;
	uint8_t depth;          /* 0 = host */
	uint8_t upstream;       /* upstream adapter number (host: the NHI) */
	uint8_t max_adapter;
	uint8_t parent;         /* index of the parent router (device routers) */
	uint8_t parent_adapter; /* adapter on the parent that leads here */
	uint8_t restored;       /* ROUTER_CS_3 V was already set */
	uint8_t v2;             /* USB4 v2 router: CS_4 bits 31:30 != 0 */
	uint8_t legacy;         /* Thunderbolt 1/2/3 router (ROUTER_CS_4 USB4 version 0): no CM version, no USB4 port capability, no CV, no DROM read, no TMU (UNTESTED: no such device on the bench) */
	uint8_t jhl9580;        /* DID 0x5786, class IntelJHL9580 */
	uint8_t tcm;            /* upstream PORT_CS_18 bit 9 */
	uint8_t drom_ok;        /* DROM read and CRC32 matched */
	uint8_t drom_crc8_ok;
	uint8_t tmu_cap;        /* router TMU capability offset (id 3), 0 = none; consumed by obcm_policy */
	uint8_t vse_cap;        /* Apple VSE offset (host only), 0 = none */
	uint8_t configured;     /* ROUTER_CS_5 CV written and CR seen */
	uint16_t vid, did;
	uint32_t cs4;
	uint32_t cs5_written;
	uint32_t link_width_default, link_speed_default; /* host: published from the ADT */
	uint64_t route;
	uint64_t uid;
	uint16_t vendor_id, model_id;  /* from the DROM */
	uint16_t drom_len;
	uint8_t drom[OBCM_DROM_MAX];
	struct obcm_adapter ad[OBCM_ENUM_MAX_ADAPTERS];
};

/* ---- options (all defaults are the macOS behaviour; each deviation is a named flag) ---- */
struct obcm_enum;
struct obcm_enum_opts {
	uint32_t link_train_ms;     /* 0 = OBCM_LINK_TRAIN_TIMEOUT_MS */
	uint8_t max_link_width;     /* controller +0x9c8 in macOS; value not read. 0 = 2 (host supported width, PROVEN ADT) */
	uint8_t bond_entry_lane0;   /* variant: LB on the parent's lane-1 adapter (the Linux choice) instead of the macOS lane-2 adapter */
	uint8_t no_gen4_recovery;   /* default off: Gen4 link recovery on */
	uint8_t cable_word_enable;  /* cable word is a branch decided by hardware testing: default off */
	uint32_t cable_word;        /* value for host VSE+1 when enabled */
	uint8_t no_pcie, no_usb3, no_gent;  /* paths disabled by policy (checkPathsDisabledByPortType): INFERRED meaning */
	uint8_t no_legacy;          /* skip Thunderbolt 1/2/3 routers (the old behaviour) instead of adding them to the model */
	uint8_t no_usb_parents;     /* allParentsSupportUSBTunnels = 0: UNKNOWN derivation, default parents ok */
	/* obcm_policy additions (backward compatible: NULL = old behaviour). router_hook runs for every device router
	 * between the lane steps and finishConfigureRouter (the TMU place in the macOS order); a
	 * non-zero return drops the router like any other bring-up failure. done_hook runs once at the end of
	 * obcm_enum_run / obcm_enum_plug (macOS controller->updateCLxMode(1)); its result is ignored. */
	int (*router_hook)(void *ctx, struct obcm_enum *e, unsigned idx);
	void (*done_hook)(void *ctx, struct obcm_enum *e);
	void *hook_ctx;
};

struct obcm_enum {
	struct obcm_cfg *cfg;
	struct obcm_enum_opts opt;
	struct obcm_router rt[OBCM_ENUM_MAX_ROUTERS];
	unsigned nrt;
	unsigned lost;          /* routers dropped because a transaction failed or the link went away */
	unsigned unsupported;   /* routers skipped: not a USB4 router and opt.no_legacy set */
	unsigned legacy_routers; /* Thunderbolt 1/2/3 routers taken into the model */
	unsigned bonded;        /* links bonded by this CM */
	int last_error;         /* last failing result code */
};

/* Create / free the context (one allocation through ops). */
struct obcm_enum *obcm_enum_create(struct obcm_cfg *cfg, const struct obcm_enum_opts *opt);
void obcm_enum_destroy(struct obcm_enum *e);

/* Full enumeration after a cable event: host from static data (writes: unlock of host lane adapters
 * only), child discovery depth first, then link bring-up top down. Returns TB_OK even when some child
 * dropped out (see e->lost); a failure on the host itself is returned. Idempotent: it resets the model. */
int obcm_enum_run(struct obcm_enum *e, const struct obcm_host_static *hs);

/* One plug event : `route` is the router that stays, `adapter` the lane port. unplug: the
 * subtree below is dropped (CM state only; tunnel teardown is obcm_tunnel). plug: that port is scanned and the
 * new subtree is brought up. Returns TB_OK or a negative code. */
int obcm_enum_plug(struct obcm_enum *e, uint64_t route, uint8_t adapter, int unplug);

/* Lookup by route; NULL if unknown. */
struct obcm_router *obcm_enum_find(struct obcm_enum *e, uint64_t route);

/* ---- helpers exposed for tests ---- */
/* DROM CRC8: polynomial 0x07, init 0xff, MSB first, no output xor, over the 8 UID bytes. PROVEN by the
 * three Apple DROMs of the M5 ADT (all three CRC8 bytes match; other polynomials do not). */
uint8_t obcm_drom_crc8(const uint8_t *uid8);
/* DROM layout (INFERRED from decoding the device-tree thunderbolt-drom bytes; test vectors in tests/tb_host/drom_vectors.inc; CRC32C range PROVEN on all three ADT DROMs): byte 0 CRC8, 1..8 UID (LE), 9..12 CRC32C (LE) over bytes 13 .. 13 +
 * data_len, 14..15 bits 11:0 = data_len (92 for Apple), 16..17 vendor, 18..19 model, entries from 22. */
#define OBCM_DROM_HDR 22u
#define OBCM_DROM_CRC_START 13u
/* Check CRC8 and CRC32C; returns TB_OK, or OBCM_ERR_CRC (which sub-check in *which: 1 = crc8, 2 = crc32). */
int obcm_drom_check(const uint8_t *drom, size_t len, int *which);
/* Replace the UID and recompute CRC8 (the CRC32C does not cover the UID: the live Apple DROM keeps the template
 * CRC32, PROVEN by comparing the live registry with the ADT); INFERRED to be what getRootDROM does. */
int obcm_drom_set_uid(uint8_t *drom, size_t len, uint64_t uid);

#ifdef __cplusplus
}
#endif

#endif /* OBCM_ENUM_H */
