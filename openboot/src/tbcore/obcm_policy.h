/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obcm_policy.h: libobcm link policy.
 *
 * TMU mode 4 with Apple's numbers, CLx per the recovered macOS policy, USB4 v2 asymmetric link switching,
 * the CM side of DP bandwidth allocation and the cable-word hook. Builds on the router model of obcm_enum
 * and, for the bandwidth counters, on the tunnels of obcm_tunnel (the caller reports allocations).
 *
 * Evidence: observed behaviour of the reference system (macOS). Labels PROVEN / INFERRED / UNKNOWN / GUESS as in
 * the other libobcm files. Nothing is taken from Linux; where a note quotes a Linux register name the name is
 * only a label and the value comes from the observed behaviour.
 *
 * PERFORMANCE:
 *  - CLx and TMU low-power / timing states are ON BY DEFAULT exactly as macOS does it (opts default: CLx
 *    supported = 7, options = 0, TMU mode 4 for a v2 parent); they are part of the power budget.
 *  - Nothing here runs in steady state: TMU setup runs once per router bring-up (router hook), CLx runs once
 *    per cable event (done hook), the asym transition and the DP bandwidth service run once per allocation
 *    change / DPTX request. No timer, no thread, no global; one allocation (the context) through ops.
 *  - The bounded polls inside a transition are the macOS ones (CL0 1000 x 200 us, START_ASYM / TIP / width
 *    10000 us x 200); their alternative event is UNKNOWN (no interrupt documented). The ops delay must sleep.
 */
#ifndef OBCM_POLICY_H
#define OBCM_POLICY_H

#include <stddef.h>
#include <stdint.h>
#include "obcm_enum.h"
#include "cable_word.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- result codes (negative, next to OBCM_ERR_* -32..-37 and OBCM_TUN_ERR_* -48..-52) ---- */
enum {
	OBCM_POL_ERR_UNSUP = -64,   /* mode / feature not implemented or not supported by the far end */
	OBCM_POL_ERR_BUSY = -65,    /* an asymmetric transition is already running */
	OBCM_POL_ERR_STATE = -66,   /* the router / adapter is not in a state the step needs (not a lane, not CL0...) */
	OBCM_POL_ERR_WIDTH = -67    /* the negotiated width did not reach the expected value after a transition */
};

/* ---- TMU (PROVEN SwitchOS2::enableTMU etc.) ---- */
#define OBCM_TMU_MODE_OFF 0u
#define OBCM_TMU_MODE_ENH_UNI 4u        /* enhanced uni-directional */
#define OBCM_SPEC_USB4_V2 0x40u         /* "parent downstream port spec version >= 0x40" => mode 4 */
/* Router TMU capability (router space, id 3) register offsets relative to the capability: the register NAMES
 * and field positions are PROVEN (modify masks 0x7ff0000 / 0xffffff / 0xff0000 in setTMUParameters); that the dword index equals the name's number (CS_0 = +0, CS_15 = +15, CS_18 = +18)
 * is INFERRED (register-file convention). */
#define OBCM_TMU_RTR_CS_0 0u
#define OBCM_TMU_RTR_CS_15 15u
#define OBCM_TMU_RTR_CS_18 18u
#define OBCM_TMU_RTR_FREQ_WINDOW_SHIFT 16u      /* TMU_RTR_CS_0 bits 26:16 */
#define OBCM_TMU_RTR_FREQ_WINDOW_MASK 0x7ff0000u
#define OBCM_TMU_FREQ_WINDOW 800u               /* PROVEN value */
#define OBCM_TMU_RTR_AVG_MASK 0xffffffu         /* TMU_RTR_CS_15 bits 23:0, four averages of 8 */
#define OBCM_TMU_RTR_AVG_VAL 0x208208u          /* PROVEN value (= 8 | 8 << 6 | 8 << 12 | 8 << 18: INFERRED split) */
#define OBCM_TMU_RTR_DELTA_SHIFT 16u            /* TMU_RTR_CS_18 bits 23:16 */
#define OBCM_TMU_RTR_DELTA_MASK 0xff0000u
#define OBCM_TMU_DELTA 8u                       /* PROVEN value */
/* Adapter TMU capability (adapter space, id 3): TMU_ADP_CS_8 / CS_9 at +8 / +9 (INFERRED index = name number). */
#define OBCM_TMU_ADP_CS_8 8u
#define OBCM_TMU_ADP_CS_9 9u
#define OBCM_TMU_ADP_REPL_TIMEOUT_MASK 0x7fffu  /* TMU_ADP_CS_8 bits 14:0 */
#define OBCM_TMU_ADP_REPL_THRESH_MASK 0x3ff0000u /* TMU_ADP_CS_8 bits 25:16 */
#define OBCM_TMU_ADP_EUDM (1u << 15)            /* TMU_ADP_CS_8 bit 15, enhanced uni mode enable */
#define OBCM_TMU_REPL_TIMEOUT 1875u             /* 0x753, PROVEN */
#define OBCM_TMU_REPL_THRESHOLD 0u              /* PROVEN */
#define OBCM_TMU_ADP_REPL_N_MASK 0xffu          /* TMU_ADP_CS_9 bits 7:0 */
#define OBCM_TMU_REPL_N 222u                    /* 0xde, PROVEN */
#define OBCM_TMU_ADP_TS_MASK 0xffffff00u        /* TMU_ADP_CS_9 enable word mask: TS interval bits 23:16, dirswitch 15:8 */
#define OBCM_TMU_TS_INTERVAL 16u                /* PROVEN */
#define OBCM_TMU_DIRSWITCH 0xffu                /* PROVEN */
/* Time Sync disable, TMU_ADP_CS_6 bit 1 (PROVEN Port::enableTimeSync af2c3fc: modify cap+6, mask 2, value 0 = enable,
 * 2 = disable; the capability is found by id 3). finishTMUSetup sets it on the DFP then the UFP before the time post;
 * enableTMU(4) clears it on the UFP then the DFP as its last step. */
#define OBCM_TMU_ADP_CS_6 6u
#define OBCM_TMU_ADP_DTS (1u << 1)
/* Router local time and time post (PROVEN Switch::getLocalTime aef9020 / postLocalTime aef92f8, IOThunderboltFamily
 * of the M5 KDK). getLocalTime reads the ROOT router's TMU cap +1, +2, +3: the time in ns is
 * CS_3[15:0] : CS_2[31:0] : CS_1[31:16] (48 bits), CS_1[15:0] is a fraction. postLocalTime, for a router whose
 * TMU_RTR_CS_3 TS packet interval (bits 31:16) is 0: CS_22 = time bits 31:0, CS_23 = time bits 63:32, CS_24 = 1,
 * CS_25 = 0xffffffff, CS_25 = 0, then poll CS_24 == 0 (configPollDWordWithMask, 100 x 100: interval and count,
 * units INFERRED ms, ceiling 10 s). Routers of vendor 0x05ac / 0x0a27 are skipped (PROVEN). */
#define OBCM_TMU_RTR_CS_1 1u
#define OBCM_TMU_RTR_CS_3 3u
#define OBCM_TMU_RTR_TSPI_MASK 0xffff0000u      /* TMU_RTR_CS_3 bits 31:16, TS packet interval (setTSPacketInterval) */
#define OBCM_TMU_RTR_CS_22 0x16u
#define OBCM_TMU_RTR_CS_23 0x17u
#define OBCM_TMU_RTR_CS_24 0x18u
#define OBCM_TMU_RTR_CS_25 0x19u
#define OBCM_TMU_POST_POLL_US 1000u             /* ceiling 10 s as macOS; 1 ms steps instead of 100 ms (event = CS_24 reads 0) */
#define OBCM_TMU_POST_POLL_TRIES 10000u
#define OBCM_VENDOR_APPLE 0x05acu
#define OBCM_VENDOR_NOPOST 0x0a27u
/* result of the time post per router (obcm_policy.tmu_post) */
enum {
	OBCM_TMU_POST_NONE = 0,     /* not tried */
	OBCM_TMU_POST_DONE,         /* CS_24 read 0 after the post */
	OBCM_TMU_POST_VENDOR,       /* skipped: Apple vendor (as macOS) */
	OBCM_TMU_POST_NOHOST,       /* skipped: no host router TMU capability known (no root time to read) */
	OBCM_TMU_POST_TSPI,         /* skipped: TS packet interval set; the macOS path for it is not implemented */
	OBCM_TMU_POST_TIMEOUT       /* CS_24 never read 0: TMU left with Time Sync disabled, as macOS */
};
/* Read-back of one link's TMU (pure check, obcm_policy_tmu_check): snapshot of the registers it looks at. */
struct obcm_tmu_snap {
	uint32_t rtr_cs0, rtr_cs15, rtr_cs18;   /* device router TMU cap +0, +15, +18 */
	uint32_t up_cs6, up_cs8, up_cs9;        /* its upstream lane adapter (UFP) TMU cap +6, +8, +9 */
	uint32_t dn_cs6, dn_cs8, dn_cs9;        /* the parent's downstream lane adapter (DFP) */
};
#define OBCM_TMUCHK_FREQ (1u << 0)      /* router CS_0 frequency window != 800 */
#define OBCM_TMUCHK_AVG (1u << 1)       /* router CS_15 averages != 0x208208 */
#define OBCM_TMUCHK_DELTA (1u << 2)     /* router CS_18 delta != 8: INFORMATION only, see OBCM_TMUCHK_INFO */
#define OBCM_TMUCHK_DN_REPL (1u << 3)   /* DFP CS_8 replenish timeout / threshold */
#define OBCM_TMUCHK_DN_EUDM (1u << 4)
#define OBCM_TMUCHK_DN_REPLN (1u << 5)  /* DFP CS_9 replenish N */
#define OBCM_TMUCHK_DN_TS (1u << 6)     /* DFP CS_9 TS interval / dirswitch */
#define OBCM_TMUCHK_UP_EUDM (1u << 7)
#define OBCM_TMUCHK_UP_TS (1u << 8)
#define OBCM_TMUCHK_UP_DTS (1u << 9)    /* UFP Time Sync still disabled */
#define OBCM_TMUCHK_DN_DTS (1u << 10)   /* DFP Time Sync still disabled */
/* Fields that do not fail the check: the three JHL9580 routers of run tb5dp-s1 read CS_18 = 0 right after the
 * write of 0x00080000 (rc 0), so the field does not keep the value on that router (the write is the macOS one). */
#define OBCM_TMUCHK_INFO OBCM_TMUCHK_DELTA

/* ---- CLx (PROVEN, macOS Switch::configureCLx and friends) ---- */
#define OBCM_CLX_CL0S 1u
#define OBCM_CLX_CL1 2u
#define OBCM_CLX_CL2 4u
#define OBCM_CLX_ALL 7u
#define OBCM_LANE1_PMS (1u << 30)               /* LANE_ADP_CS_1 bit 30, written by configureCLx on child1 (set) / parent1 (clear) */
#define OBCM_LANE1_CLX_SHIFT 10u                /* LANE_ADP_CS_1 bits 12:10 = enabled CLx states, mask 0x1c00 */
#define OBCM_LANE1_CLX_MASK 0x1c00u
#define OBCM_LANE0_CLX_SUPPORT_SHIFT 26u        /* LANE_ADP_CS_0 bits 28:26 = supported CLx states (getSupportedCLxStates) */
/* PORT_CS_18 inputs of getSupportedCLxStates (PROVEN: v & 0x600 == 0x400, byte 2 bit 7 for spec >= 0x40) */
#define OBCM_PORT_CS18_CLX_MASK 0x600u
#define OBCM_PORT_CS18_CLX_OK 0x400u            /* bit 10 set, bit 9 clear */
#define OBCM_PORT_CS18_CLX_V2 (1u << 23)        /* required for a spec >= 0x40 port; meaning UNKNOWN */
/* tb_clx_options bits (bit meanings PROVEN from the call sites; the word has no default store: 0 INFERRED) */
#define OBCM_CLXOPT_FORCE_ALL (1u << 0)         /* result = controller supported (force) */
#define OBCM_CLXOPT_ACIO_FORCE7 (1u << 2)       /* host-router hook starts from 7 */
#define OBCM_CLXOPT_ACIO_SKIP_GEN2 (1u << 3)    /* host-router hook: skip the Gen2 rule */
#define OBCM_CLXOPT_KEEP_CL12 (1u << 4)         /* no pruning (Gen2/3), Gen2 keeps CL1 / CL2 */
#define OBCM_CLXOPT_ASYM_OFF (1u << 5)          /* CLx off on an asymmetric link */
#define OBCM_CLXOPT_JHL_REV_OFF (1u << 6)       /* JHL9580 revision rule off */
#define OBCM_JHL9580_MIN_REV_GEN4 0x85u         /* revision < 0x85 at Gen4 => CLx 0; revision = ROUTER_CS_1 bits 31:24 (PROVEN, processDeviceScanResults) */
/* calculateUpstreamCLxTiming (Gen4 only) exit-time numbers, stored not written (PROVEN no write) */
#define OBCM_CLX_EXIT_CL0S_BASE 0x47u
#define OBCM_CLX_EXIT_CL1_BASE 0x3bu
#define OBCM_CLX_EXIT_CL2_BASE 0x95u
#define OBCM_CLX_EXIT_PER_RETIMER 10u

/* ---- asymmetric link (PROVEN, SwitchOS2::configureUpstreamAsymmetricModeInternal) ---- */
#define OBCM_ASYM_THRESHOLD_100MBPS 450u        /* 0x1c2 = 45 Gb/s, boot-arg tb_asymmetric_bw_threshold_100_mbps default */
#define OBCM_LANE1_ASYM_MASK 0xc0u              /* LANE_ADP_CS_1 bits 7:6 */
#define OBCM_LANE1_ASYM_TX 0x40u
#define OBCM_LANE1_ASYM_RX 0x80u
#define OBCM_ASYM_CL0_POLL_US 1000u             /* 1000 x 200 */
#define OBCM_ASYM_CL0_POLL_TRIES 200u
#define OBCM_ASYM_POLL_US 10000u                /* 10000 x 200 = 2 s, PROVEN */
#define OBCM_ASYM_POLL_TRIES 200u
#define OBCM_LANE1_STATE_FIELD_MASK 0x3c000000u /* CL0 poll: (v & 0x3c000000) == 0x08000000 */
#define OBCM_LANE1_STATE_CL0_FIELD 0x08000000u
/* modes: 0 symmetric, 1 = x3 towards the host (DFP RX), 2 = x3 towards the device (the display direction) */
#define OBCM_ASYM_SYM 0u
#define OBCM_ASYM_RX3 1u
#define OBCM_ASYM_TX3 2u
#define OBCM_BW_PER_LANE_GEN4_MBPS 40000u       /* getPerLaneBandwidth 400 / 200 / 100 (unit 100 Mb/s INFERRED) */
#define OBCM_BW_PER_LANE_GEN3_MBPS 20000u
#define OBCM_BW_PER_LANE_OTHER_MBPS 10000u

/* ---- DP bandwidth allocation, CM side ---- */
/* Field layout of ADP_DP_CS_2 (bit positions as in
 * the USB4 specification and a Linux header: treated as a LABEL, to be confirmed on hardware (UNKNOWN until then)). */
#define OBCM_DPCS2_NRD_MLC_MASK 0x7u
#define OBCM_DPCS2_NRD_MLR_SHIFT 7u
#define OBCM_DPCS2_NRD_MLR_MASK 0x380u
#define OBCM_DPCS2_CA (1u << 10)                /* CM Ack */
#define OBCM_DPCS2_GRAN_SHIFT 11u               /* granularity code: 0 = 0.25, 1 = 0.5, 2 = 1 Gb/s */
#define OBCM_DPCS2_GRAN_MASK 0x1800u
#define OBCM_DPCS2_GROUP_MASK 0xe000u
#define OBCM_DPCS2_CM_ID_SHIFT 16u
#define OBCM_DPCS2_CM_ID_MASK 0xf0000u
#define OBCM_DPCS2_CMMS (1u << 20)              /* CM BW allocation mode support */
#define OBCM_DPCS2_EST_SHIFT 24u                /* estimated BW, units of the granularity */
#define OBCM_DPCS2_EST_MASK 0xff000000u
#define OBCM_DP_STATUS_ALLOC_SHIFT 24u          /* DP_STATUS bits 31:24 = allocated BW */
#define OBCM_DP_STATUS_ALLOC_MASK 0xff000000u
#define OBCM_DPCS8_REQ_MASK 0xffu               /* ADP_DP_CS_8 requested BW [7:0] */
#define OBCM_DPCS8_DR (1u << 31)                /* DPTX request pending */
#define OBCM_DPCAP_BW_MODE (1u << 28)           /* DP_LOCAL_CAP / DP_REMOTE_CAP bit 28: BW allocation mode (PROVEN: shrl $0x1c; andl $1) */
#define OBCM_DPREG_LOCAL_CAP 4u                 /* offsets relative to params.base (UNKNOWN placement, see struct) */
#define OBCM_DPREG_REMOTE_CAP 5u
#define OBCM_DPREG_STATUS 6u
#define OBCM_DPREG_CS_2 2u
#define OBCM_DPREG_CS_8 8u
#define OBCM_DPBW_MAX 4u
#define OBCM_DPBW_ACK_POLL_US 10000u            /* DPTX Req clear: macOS polls up to 10 s; 10 ms x 1000 (split INFERRED) */
#define OBCM_DPBW_ACK_POLL_TRIES 1000u

/* ---- options (all defaults are the macOS behaviour; each deviation is a named flag) ---- */
struct obcm_policy_opts {
	uint32_t host_spec_version;      /* ADT spec-version of the host router (0x40 on the M5, PROVEN) */
	uint32_t clx_supported;          /* tb_clx_enable; default 7 (PROVEN, Controller::start) */
	uint32_t clx_options;            /* tb_clx_options; default 0 (INFERRED: no default store, zeroed object) */
	uint32_t asym_threshold_100mbps; /* default 450 (PROVEN) */
	uint32_t tmu_default_mode;       /* controller default when the parent is not v2: 0 = dynamic / off (INFERRED reading of useDynamicTMU) */
	uint8_t tmu_disable;             /* flag of the reference system: required mode 0 */
	uint8_t no_clx;                  /* policy off switch (opt-in deviation; default off = CLx on) */
	uint8_t no_asym;                 /* default off = the 45 Gb/s policy is active */
	uint8_t cable_word_enable;       /* the cable word is a branch decided by hardware testing: default off */
	uint32_t cable_cfg;              /* delegate configuration word of the cable word (boot-arg origin UNKNOWN), default 0 */
};
void obcm_policy_opts_default(struct obcm_policy_opts *o);

/* ---- DP bandwidth allocation instance ---- */
struct obcm_dpbw_params {
	unsigned router;        /* router index of the DP-IN adapter (the host, 0) */
	unsigned adapter;       /* DP-IN adapter number */
	unsigned dev_router;    /* router index of the device router the DP tunnel ends on (bandwidth is accounted on its link) */
	/* Offset of ADP_DP_CS_0 in the adapter config space. The register NAMES and bit positions are known;
	 * where the DP block starts inside the adapter space is UNKNOWN (the host DP-IN caps in the registry
	 * were never read). The caller supplies it (from the capability search or from a hardware capture). */
	unsigned base;
	unsigned cm_id;         /* ADP_DP_CS_2 CM_ID: the value is UNKNOWN (Windows DPCDCmID); caller supplies it */
	unsigned gran_code;     /* 0 = 0.25, 1 = 0.5, 2 = 1 Gb/s; macOS's choice UNKNOWN; caller supplies it */
	unsigned max_rate;      /* NRD_MLR code */
	unsigned max_lanes;     /* NRD_MLC code */
	uint32_t avail_mbps;    /* bandwidth the CM can offer to this tunnel (link capacity minus other reservations): input */
};

struct obcm_dpbw {
	uint8_t used, open;
	struct obcm_dpbw_params par;
	uint32_t est_units, alloc_units;
	unsigned requests, granted, denied, workaround;
};

/* ---- context ---- */
struct obcm_policy {
	struct obcm_enum *e;
	struct obcm_policy_opts opt;
	uint8_t tmu_mode[OBCM_ENUM_MAX_ROUTERS];     /* mode set on each router, 0 = none */
	uint8_t asym_mode[OBCM_ENUM_MAX_ROUTERS];    /* OBCM_ASYM_* of the link above each router */
	uint8_t sw_obj[OBCM_ENUM_MAX_ROUTERS];       /* getSWObjectionCLxStates per router (CLx state mask to keep off) */
	uint8_t clx_off[OBCM_ENUM_MAX_ROUTERS];      /* CLx refused on this link (single lane or parent without CLx) */
	uint8_t retimers[OBCM_ENUM_MAX_ROUTERS];     /* determineUpstreamRetimerCount result; not discovered here (UNKNOWN), caller may set */
	uint8_t clx_en[OBCM_ENUM_MAX_ROUTERS];       /* enabled CLx states last applied on the upstream link */
	uint32_t clx_exit_us[OBCM_ENUM_MAX_ROUTERS][3];  /* CL0s / CL1 / CL2 exit numbers, stored only (never written) */
	uint32_t req_ufp[OBCM_ENUM_MAX_ROUTERS];     /* required bandwidth allocated on the upstream port, Mb/s (host -> device direction) */
	uint32_t req_dfp[OBCM_ENUM_MAX_ROUTERS];     /* the opposite direction */
	uint8_t fsw_obj;                             /* controller-wide OR of the objections (fSWObjectionCLxStates) */
	uint8_t busy;                                /* an asymmetric transition is running */
	uint8_t cable_asym;                          /* last cable state: isCableAsymmetric */
	uint8_t tmu_post[OBCM_ENUM_MAX_ROUTERS];     /* OBCM_TMU_POST_* of the last setup of each router */
	uint64_t tmu_post_ns[OBCM_ENUM_MAX_ROUTERS]; /* root time posted (48-bit ns), 0 = none */
	unsigned tmu_nocap, tmu_unsup, tmu_failed, asym_done, clx_runs;
	struct obcm_dpbw dp[OBCM_DPBW_MAX];
};

/* Create / free (one allocation). `o` NULL = macOS defaults. */
struct obcm_policy *obcm_policy_create(struct obcm_enum *e, const struct obcm_policy_opts *o);
void obcm_policy_destroy(struct obcm_policy *p);
/* Install the TMU router hook and the CLx done hook into the enum options (backward-compatible hooks of obcm_policy).
 * Must be called before obcm_enum_run. */
void obcm_policy_attach(struct obcm_policy *p);
int obcm_policy_router_hook(void *ctx, struct obcm_enum *e, unsigned idx);
void obcm_policy_done_hook(void *ctx, struct obcm_enum *e);

/* ---- TMU ---- */
/* getRequiredTMUMode (SwitchOS2): 4 when the parent's downstream port spec version >= 0x40,
 * 0 with tmu_disable, else the controller default. Spec version of a router: host = ADT, device = ROUTER_CS_4
 * bits 31:24 (INFERRED that the port's spec version equals the router's USB4 version). */
unsigned obcm_policy_tmu_required_mode(const struct obcm_policy *p, unsigned idx);
/* finishTMUSetup + enableTMU(4) of a device router, in the macOS order (PROVEN SwitchOS::finishTMUSetup af5c004,
 * SwitchOS2::enableTMU afbcf4c, IOThunderboltFamily of the M5 KDK; vtable slots read from the binary):
 *  1. Time Sync disabled on the DFP (parent downstream lane adapter), then on the UFP (the router's upstream one);
 *  2. syncLocalTimeToRootSwitch: the host router's local time posted to this router (see OBCM_TMU_RTR_CS_22), the
 *     wait is the router's own completion (CS_24 back to 0); a failed post stops here, as in macOS;
 *  3. setTMUParameters: router CS_0 / CS_15 / CS_18, DFP replenish (CS_8 / CS_9);
 *  4. enhanced uni (CS_9 TS interval and dirswitch, CS_8 EUDM) on the UFP, then on the DFP;
 *  5. Time Sync enabled on the UFP, then on the DFP.
 * macOS then sleeps 50 ms; no event for that settle is known and none is added here.
 * Current mode 4 (the UFP's EUDM set, SwitchOS2::getCurrentTMUMode) = nothing to do, no write (setTMUMode with the
 * current mode). Mode 0 writes nothing. Modes 1..3: OBCM_POL_ERR_UNSUP, counted in tmu_unsup. */
int obcm_policy_tmu_setup(struct obcm_policy *p, unsigned idx);
/* SwitchOS2::getCurrentTMUMode for the decoded part: 4 when the UFP's TMU_ADP_CS_8 has EUDM, else 0 (modes 1..3
 * are decoded by macOS from the TS interval and UDM; not done here). */
unsigned obcm_policy_tmu_current_mode(uint32_t up_cs8);
/* Read-back check of a mode-4 link: OBCM_TMUCHK_* bits of the fields that differ from what tmu_setup writes.
 * A failure is (result & ~OBCM_TMUCHK_INFO) != 0. */
unsigned obcm_policy_tmu_check(const struct obcm_tmu_snap *s);
/* Root (host) router local time in ns from its TMU_RTR_CS_1..3 (getLocalTime layout); *frac gets CS_1[15:0]. */
uint64_t obcm_policy_tmu_time_ns(uint32_t cs1, uint32_t cs2, uint32_t cs3, uint32_t *frac);
/* TMU only, with the macOS linkAll semantics: linkAll ignores the status of finishTMUSetup (PROVEN aef28a8), so a
 * failed TMU setup does not drop the router; the result stays in tmu_mode / tmu_post and the counters.
 * obcm_policy_attach_tmu installs this hook alone (no CLx done hook); call it before obcm_enum_run. */
int obcm_policy_tmu_hook(void *ctx, struct obcm_enum *e, unsigned idx);
void obcm_policy_attach_tmu(struct obcm_policy *p);

/* ---- CLx ---- */
/* Per-router SW objection (CLx states kept off), 0 = none. Takes effect at the next obcm_policy_clx_update. */
void obcm_policy_set_objection(struct obcm_policy *p, unsigned idx, unsigned mask);
/* updateCLxModeInternal: OR the objections, then configureUpstreamCLx for every device router in breadth-first
 * (depth) order, so a parent link is configured before its child. Returns TB_OK; a link that fails is
 * skipped (and counted in e->last_error). */
int obcm_policy_clx_update(struct obcm_policy *p, int enable);
/* Supported / enabled states of one lane adapter (helpers exposed for tests). */
int obcm_policy_clx_supported(struct obcm_policy *p, unsigned idx, unsigned adapter, unsigned *states);

/* ---- asymmetric link ---- */
/* allocateBandwidth / deallocateBandwidth: add `delta_mbps` (negative = release) to the required-bandwidth
 * counter of the upstream port of device router `idx` and of every ancestor's upstream port; dir 0 =
 * host -> device (UFP counter), 1 = opposite (DFP counter). Then configureLinkMode is evaluated on every
 * affected link. Returns TB_OK or the first transition error. */
int obcm_policy_bw_change(struct obcm_policy *p, unsigned idx, int dir, int32_t delta_mbps);
/* configureLinkMode for the link above router `idx`. */
int obcm_policy_asym_evaluate(struct obcm_policy *p, unsigned idx);
/* configureUpstreamAsymmetricMode(mode) for the link above router `idx`. */
int obcm_policy_asym_set(struct obcm_policy *p, unsigned idx, unsigned mode);
/* Hardware bandwidth of the upstream link of `idx` (Mb/s, host -> device) and the maximum it could reach. */
uint32_t obcm_policy_hw_bw(struct obcm_policy *p, unsigned idx, uint32_t *max_mbps);
/* Does the link above `idx` support x3 (both ends USB4 v2 and the cable reported asymmetric)? INFERRED rule: the
 * exact checkCanEnterLinkModeForPort inputs are not recovered (x3 transmitter bits UNKNOWN). */
int obcm_policy_asym_capable(const struct obcm_policy *p, unsigned idx);

/* ---- cable word hook ---- */
/* Cable state changed (HPM event): remember isCableAsymmetric and, only when opts.cable_word_enable, write the
 * host VSE+1 word if it differs (cfg bit 12 skips the write). Never writes VSE+0x15. *wrote = 1 when a
 * config write was made. */
int obcm_policy_cable_update(struct obcm_policy *p, const struct cable_state *cs, int *wrote);

/* ---- DP bandwidth allocation, CM side ---- */
/* doOpenSpecBandwidthAllocationMode: needs BW_MODE in the local and remote DP caps (else OBCM_POL_ERR_UNSUP and
 * nothing written), then CM_ID + CMMS, NRD max link rate / lanes, granularity + estimated BW, and clears
 * DP_STATUS allocated BW and the CM Ack. The group-id field is left unchanged (rule UNKNOWN). */
int obcm_policy_dpbw_open(struct obcm_policy *p, const struct obcm_dpbw_params *par, unsigned *id);
/* Estimated bandwidth changed (link speed / width / other tunnels): rewrite granularity + estimated (clamped to
 * 255 units; a wider estimate needs a larger granularity). */
int obcm_policy_dpbw_estimate(struct obcm_policy *p, unsigned id, uint32_t avail_mbps);
/* Service one DPTX request (call on the DP-IN adapter's event, never from a timer): spurious call = TB_OK and
 * nothing written. Grants when the request fits the estimate (writes DP_STATUS allocated, sets the CM Ack, waits
 * bounded for DPTX Req to clear, clears the CM Ack) and then reports the change to obcm_policy_bw_change; a
 * refused request is acknowledged without changing the allocation (INFERRED failure signalling). */
int obcm_policy_dpbw_service(struct obcm_policy *p, unsigned id);
int obcm_policy_dpbw_close(struct obcm_policy *p, unsigned id);

#ifdef __cplusplus
}
#endif

#endif /* OBCM_POLICY_H */
