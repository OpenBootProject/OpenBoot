/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* dp_seq.h: DisplayPort-over-CIO source-side sequences of the Apple ATC (dpxbar, dpin, connectTo word,
 * SetDisplayHints reply, DP bandwidth allocation arithmetic, asymmetric-link threshold).
 *
 * Sources: observed behaviour of the reference system (macOS); names and values are facts, no code is copied.
 * Labels: PROVEN / INFERRED / UNKNOWN; an INFERRED item says so at its constant.
 *
 * Design facts:
 *  - the dpxbar has no power / clock / reset / tunable step; its FIRST writer is connect, which macOS runs only
 *    after the PHY is in CIO mode and the DPIN tunnel is open (incrementTunnelUse);
 *  - macOS touches DPIN registers only while _tunnelUseCount != 0 (registersAccessible);
 *    here every dpxbar and dpin access is refused with TB_DP_ERR_NOTUNNEL until that count is > 0.
 *
 * Safety: ATC 0 is the debug link; no object can be created for it. ATC 3 has no ACIO and no dpin.
 *
 * Performance: nothing here polls in steady state. dpin IRQ handling is event driven and bounded.
 * The only waits are inside one bring-up / mode-set step: the DPTX_INACTIVE ACK (alternative event: none, the ACK
 * has no interrupt) and the DPCD bandwidth-request status (alternative event: DP_TUNNELING_IRQ,
 * DPCD 0x2005 bit 5, not enabled by macOS); both have a timeout and run once per link change.
 * The dpxbar / dpin power: the pclk domain (ATCn_COMMON_DP_k) is the PHY's job and goes off with the tunnel.
 */
#ifndef TBCORE_DP_SEQ_H
#define TBCORE_DP_SEQ_H

#include "tbcore_ops.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Result codes added by dp_seq (tbcore_ops.h owns -1..-3). */
enum {
	TB_DP_ERR_NOTUNNEL = -100, /* tunnel-use count is 0: registers inaccessible (registersAccessible) */
	TB_DP_ERR_NOHPD = -101,    /* activate with HPD level low (the reference system rejects it) */
	TB_DP_ERR_NOPCLK = -102,   /* pclk domain not reported running by the PHY engine */
	TB_DP_ERR_BWFAIL = -103,   /* BW request: nothing allocated after the retries */
	TB_DP_ERR_NOACK = -104,    /* DPTX_INACTIVE_ACK never followed (the reference system times out) */
	TB_DP_ERR_BUSY = -105      /* count would overflow / object in a wrong state */
};

/* ------------------------------------------------------------------ platform addresses */
#define TB_DP_NATC 4 /* atc0..3 exist on this SoC; only atc1 and atc2 may carry a tunnel) */
#define TB_DP_NDPIN 4 /* atcN-dpin0..3 */
#define TB_DP_NUFP 4  /* dispext0..3 */

/* PA of the dpxbar window of an ATC and of the dpin K window; 0 when the pair is not usable.
 * Derived from the ADT listing: window = atc base + 0x324c000 (dpxbar, 16 KiB) and
 * atc base + {0x1e50000, 0x1e58000, 0x1e68000, 0x1e70000} (dpin, 16 KiB); atc base 0x2a0000000, 0x2a8000000,
 * 0x380000000 (INFERRED from the PAs: the formula reproduces every PA in the ADT list). Callers should prefer the
 * ADT `reg` value; this is for tests and cross-checks. ATC 0 returns 0. */
uint64_t tb_dp_dpxbar_pa(unsigned atc);
uint64_t tb_dp_dpin_pa(unsigned atc, unsigned k);

/* ------------------------------------------------------------------ dpxbar register layout */
enum {
	TB_XBAR_UFP_EN = 0x00,     /* |= ufpBit (bring-up) */
	TB_XBAR_RST_UFP_A = 0x04,  /* per-UFP reset bits: bring-up clears, take-down sets */
	TB_XBAR_UFP_B = 0x08,      /* |= ufpBit (step 4) */
	TB_XBAR_RST_UFP_B = 0x1c,  /* per-UFP reset bits, same story */
	TB_XBAR_PCLK_SEL_UFP = 0x20, /* 3-bit field per UFP index at 3*(2N+p) */
	TB_XBAR_RST_DFP = 0x34,    /* per-DFP reset bits */
	TB_XBAR_PCLK_SEL_DFP = 0x38, /* 3-bit field at dfpShift[P] */
	TB_XBAR_UFP_C = 0x3c,      /* |= ufpBit (step 10) */
	TB_XBAR_MUX1 = 0x40,       /* mux nibbles, DFP port 4 */
	TB_XBAR_MUX0 = 0x44,       /* mux nibbles, DFP ports 0..3 */
	TB_XBAR_UHBR = 0x48,       /* bit (pclk-1) = link rate is UHBR */
	TB_XBAR_DFP_EN = 0x4c,     /* |= dfpBit (step 10) */
	TB_XBAR_STATUS_A = 0x804,  /* read-only check in bring-up (warn only) */
	TB_XBAR_STATUS_B = 0x818,
	TB_XBAR_STATUS_C = 0x82c,
	TB_XBAR_STATUS_DOWN = 0x800 /* take-down status read; meaning of its bits UNKNOWN */
};
#define TB_XBAR_PCLK_A(pclk) (0x0cu + 4u * ((pclk) - 1u)) /* 0x0c,0x10,0x14,0x18 */
#define TB_XBAR_PCLK_B(pclk) (0x24u + 4u * ((pclk) - 1u)) /* 0x24,0x28,0x2c,0x30 */

/* DPIN register layout */
enum {
	TB_DPIN_HPD_STATUS = 0x00,  /* b0 plug, b1 unplug (INFERRED from the log order), b2 HPD level; W1C by write-back */
	TB_DPIN_IRQ_STATUS = 0x04,  /* b0 level change, b1 IRQ_HPD; W1C */
	TB_DPIN_IRQ_ENABLE = 0x08,  /* |= 3 at tunnel use 0 -> 1 */
	TB_DPIN_INACTIVE = 0x0c,    /* b0 DPTX_INACTIVE (1 = inactive) */
	TB_DPIN_INACTIVE_ACK = 0x10 /* b0 DPTX_INACTIVE_ACK */
};
#define TB_DPIN_HPD_PLUG 0x1u
#define TB_DPIN_HPD_UNPLUG 0x2u
#define TB_DPIN_HPD_LEVEL 0x4u
#define TB_DPIN_IRQ_LVLCHG 0x1u
#define TB_DPIN_IRQ_IRQHPD 0x2u
#define TB_DPIN_ACK_TIMEOUT_US 1000000u /* macOS deadline 1 s */

/* pclk number (1..4) for a DFP port P (0 = PHY, 1..4 = dpin0..3); 0xff = none (PROVEN: table {1,1,2,3,4}) */
unsigned tb_dp_pclk_for_dfp(unsigned dfp_port);
/* link-rate code -> UHBR flag. 0x81 / 0x82 / 0x84 = UHBR10 / UHBR20 / UHBR13.5;
 * "IODPLinkRateIsUHBR" body not read: INFERRED that these three are exactly its true set. */
int tb_dp_rate_is_uhbr(unsigned rate_code);

/* ------------------------------------------------------------------ dpin adapter object */
/* Platform hooks that the CM / PHY owner supplies; they are the macOS calls inside incrementTunnelUse
 * startUsingTunnel on the tunnel client, then the PHY openTunnel(option). All four are required. */
struct tb_dpin_hooks {
	void *ctx;
	int (*start_using_tunnel)(void *ctx);        /* tunnel client; the CM reports the DP tunnel active; 0 = ok */
	int (*open_phy_tunnel)(void *ctx, unsigned option); /* PHY openTunnel; option 1 for dpin0, 2 otherwise */
	void (*stop_using_tunnel)(void *ctx);
	void (*close_phy_tunnel)(void *ctx);
};

struct tb_dpin {
	const struct tb_ops *ops;
	const struct tb_dpin_hooks *hooks;
	uint64_t base; /* dpin window (ADT reg) */
	uint8_t atc;   /* 1 or 2 */
	uint8_t k;     /* dpin index 0..3 */
	uint8_t hpd;   /* cached HPD level  */
	uint8_t active; /* last requested DPTX active state */
	uint32_t tunnel_use; /* mirror of the tunnel use count: registers accessible iff != 0 */
};

/* TB_OK, or TB_ERR_INVAL: atc not 1 or 2 : atc0 is the debug link; atc3 has no dpin), k >= 4, bad pointers. */
int tb_dpin_init(struct tb_dpin *d, const struct tb_ops *ops, const struct tb_dpin_hooks *hooks,
		 uint64_t base, unsigned atc, unsigned k);
/* registersAccessible: tunnel_use != 0 */
int tb_dpin_registers_accessible(const struct tb_dpin *d);
/* incrementTunnelUse: count += 1 first; on 0 -> 1: start_using_tunnel, open_phy_tunnel(option),
 * then IRQ enable (0x08 |= 3). On failure the count is decremented again and the hook error is returned. */
int tb_dpin_tunnel_acquire(struct tb_dpin *d);
/* decrementTunnelUse: at count 1 clear 0x08 bits 1:0, stop_using_tunnel, close_phy_tunnel, count -= 1.
 * Returns TB_DP_ERR_BUSY if the count is already 0. */
int tb_dpin_tunnel_release(struct tb_dpin *d);

/* makeDPINAdapterPortActive: 0x0c b0 = !active, wait 0x10 b0 == !active (bounded, 1 s).
 * Refused with NOTUNNEL (no register access) while the count is 0. Activating needs HPD level high
 * (0x00 b2), else TB_DP_ERR_NOHPD. Deviation: macOS checks HPD at every poll step; poll32 is one op, so HPD is
 * checked before the write and again on timeout (reported as NOHPD if it dropped). */
int tb_dpin_make_active(struct tb_dpin *d, int active);

/* Decoded dpin interrupt. */
struct tb_dpin_event {
	uint8_t hpd;         /* level, 0x00 b2 */
	uint8_t hpd_changed; /* level differs from the cached one: forward DCP message 0x08 (INFERRED) */
	uint8_t lvlchg;      /* 0x04 b0 */
	uint8_t irq_hpd;     /* 0x04 b1: forward DCP message 0x09 (INFERRED) */
	uint8_t plug, unplug; /* 0x00 b0 / b1 (INFERRED order) */
};
/* interruptOccurred: read 0x04, 0x00, 0x04 until the two 0x04 reads agree (bounded to 8 rounds, then
 * TB_ERR_TIMEOUT: macOS is unbounded, an IRQ handler must not spin), write 0x04 back (W1C), if 0x04 b0 write 0x00
 * back. Refused with NOTUNNEL while the count is 0 (an IRQ cannot arrive before 0x08 is enabled anyway). */
int tb_dpin_irq(struct tb_dpin *d, struct tb_dpin_event *ev);

/* ------------------------------------------------------------------ dpxbar object */
struct tb_dpxbar {
	const struct tb_ops *ops;
	uint64_t base; /* dpxbar window (ADT atcN-dpxbar reg) */
	uint8_t atc;
	uint8_t cycle_slip_wa; /* boot-arg dpxbar-use-cycle-slip-wa; 0 on this SoC by default (PROVEN) */
	uint8_t pclk_ready;    /* bit (pclk-1): the PHY engine reports ATCn_COMMON_DP_(pclk-1) running */
	uint32_t warnings;     /* status checks that were not zero (warn only, macOS continues) */
	uint32_t last_down_status; /* 0x800 read in take-down; bits UNKNOWN */
};

int tb_dpxbar_init(struct tb_dpxbar *x, const struct tb_ops *ops, uint64_t base, unsigned atc);
/* The PHY engine calls these when it switches the pclk domain on / off (setLinkRate path). */
void tb_dpxbar_pclk_ready(struct tb_dpxbar *x, unsigned pclk, int on);

/* getMuxSelector: N <= 3: (N << 1) | (p & 1); otherwise N + 4. Callers use N < 4 (dispext0..3). */
unsigned tb_dpxbar_mux_select(unsigned ufp_n, unsigned ufp_p);

/* connect: the FIRST dpxbar writer. dpin supplies the DFP port (K+1) and the tunnel gate:
 * TB_DP_ERR_NOTUNNEL (and zero register access) unless dpin->tunnel_use > 0. ufp_n < 4, ufp_p < 2 (tile ports 0/1
 * used by the mux; UFP port >= 2 is INFERRED unusable: only `p & 1` reaches the mux), atc of dpin == atc of xbar. */
int tb_dpxbar_connect(struct tb_dpxbar *x, const struct tb_dpin *dpin, unsigned ufp_n, unsigned ufp_p);
/* bring-up: same gate as connect plus the pclk domain must be ready (NOPCLK). After this
 * the caller does the second makeDPINAdapterPortActive and the CIO client notify. 5 ms sleep. */
int tb_dpxbar_bring_up(struct tb_dpxbar *x, const struct tb_dpin *dpin, unsigned ufp_n, unsigned ufp_p,
		       unsigned link_rate_code);
/* Steps 1-11 of bring_up without the 5 ms settle (same register accesses, same order, same results). For a caller that waits on a
 * real readiness signal instead (obtb_dpl: dpxbar 0x800 bit, bounded). bring_up == this + delay_us(5000). */
int tb_dpxbar_bring_up_nodelay(struct tb_dpxbar *x, const struct tb_dpin *dpin, unsigned ufp_n, unsigned ufp_p,
			       unsigned link_rate_code);
/* takeConnectionDown. Same tunnel gate; not the pclk gate (take-down must work after the PHY dropped it). */
int tb_dpxbar_take_down(struct tb_dpxbar *x, const struct tb_dpin *dpin, unsigned ufp_n, unsigned ufp_p);

/* ------------------------------------------------------------------ DCP wire words */
/* connectTo attribute word for a tunnel display (atc M, dpin K): byte0 = role 1 (DFP_CIO), byte1 b0 =
 * supportsHPD, high word = (K+1) | M<<4 | die<<8 | 1<<15 (bit 47 = connected). die = 0 on this machine (INFERRED
 * from ADT dp-switch-dfp-domain 0); die <= 3 (two bits wide). TB_ERR_INVAL for atc not 1 / 2, k >= 4, die > 3. */
int tb_dp_connect_to_word(unsigned atc, unsigned k, unsigned die, uint64_t *out);
/* Inverse for tests and DCP logging; returns TB_ERR_INVAL when the word is not a tunnel connectTo. */
int tb_dp_connect_to_decode(uint64_t word, unsigned *atc, unsigned *k, unsigned *die);

/* SetDisplayHints reply: the output allocation goes at message +0xb0 (size UNKNOWN, at most 0x20 before the
 * status) and the status at +0xd0. Status width: 32-bit little endian is INFERRED. The body copy 0x40..0xab is the
 * request and is left alone. msg_len must be >= 0xd4. alloc_len <= 0x20. The allocation bytes are policy. */
#define TB_DP_HINTS_ALLOC_OFF 0xb0u
#define TB_DP_HINTS_ALLOC_MAX 0x20u
#define TB_DP_HINTS_STATUS_OFF 0xd0u
int tb_dp_hints_reply(uint8_t *msg, size_t msg_len, const uint8_t *alloc, size_t alloc_len, uint32_t status);

/* ------------------------------------------------------------------ DP bandwidth allocation */
#define TB_DPCD_TUN_GRANULARITY 0xE0022u /* & 3: 0 = 0.25, 1 = 0.5, 2 = 1 Gb/s (LX order, INFERRED mapping), 3 invalid */
#define TB_DPCD_TUN_ESTIMATED 0xE0023u
#define TB_DPCD_TUN_ALLOCATED 0xE0024u
#define TB_DPCD_TUN_STATUS 0xE0025u /* b3 caps changed, b2 estimate changed, b1 request ok, b0 request failed; W1C */
#define TB_DPCD_TUN_CONTROL 0xE0030u
#define TB_DPCD_TUN_REQUEST 0xE0031u
#define TB_DP_BW_RETRIES 10    /* failure retries */
#define TB_DP_BW_STATUS_POLLS 500 /* polls of 0xE0025 per attempt */
#define TB_DP_BW_POLL_SLEEP 10    /* "FUN_0419e264(10)": unit UNKNOWN, ms assumed (INFERRED) */

/* granularity DPCD value -> Mb/s per unit (250 / 500 / 1000); 0 = invalid (3) */
unsigned tb_dp_bw_granularity_mbps(unsigned dpcd_value);
/* link rate code -> per-lane rate in bit/s: 0x81 = 10G, 0x82 = 20G, 0x84 = 13.5G, 0x15 = 5.688G, 0x1d = 7.992G,
 * else (code & 0x7f) * 270 Mb/s; 0 for code 0. */
uint64_t tb_dp_lane_rate_bps(unsigned rate_code);
/* link payload bandwidth: 8b/10b: rate/10 * lanes * 8; DP2 (128b/132b): lanes * rate * 0x17f000 / 0x18c063. */
uint64_t tb_dp_link_bw_bps(unsigned rate_code, unsigned lanes, int dp2);
/* getVideoTunnelBW: ratio = round(video * 65536 / link); tunnel = video * (0x40000/lanes + 64*ratio) /
 * (64*ratio) * 100 / 98. The formula is as stated; the integer rounding of each step is not known: the rounding
 * here (round-to-nearest on the ratio, floor elsewhere) is INFERRED. Returns 0 if any input is 0. */
uint64_t tb_dp_tunnel_bw_bps(uint64_t video_bps, unsigned rate_code, unsigned lanes, int dp2);
/* units = ceil(tunnel / granularity); macOS truncates to a byte before the min with the estimate. */
unsigned tb_dp_bw_units(uint64_t tunnel_bps, unsigned granularity_mbps);

/* DPCD access for the request loop. read / write return 0 on success. sleep is the only wait. */
struct tb_dpcd_ops {
	void *ctx;
	int (*read)(void *ctx, uint32_t addr, uint8_t *buf, size_t n);
	int (*write)(void *ctx, uint32_t addr, const uint8_t *buf, size_t n);
	void (*sleep)(void *ctx, unsigned units);
};
struct tb_dp_bw_result {
	unsigned granularity_mbps;
	unsigned units_wanted;
	unsigned units_requested; /* last value written to 0xE0031 */
	unsigned units_allocated; /* 0xE0024 on exhaustion, else units_requested on success */
	unsigned attempts;
	uint64_t allocated_bps;   /* granularity * units */
};
/* allocateTunnelBW: gate on granularity != 0 (else TB_ERR_INVAL), loop <= 10 retries: read 0xE0023,
 * req = min(units, estimated), write 0xE0031, poll 0xE0025 <= 500 times (nonzero status is written back, W1C;
 * b1 = done, b0 = failed -> retry). On exhaustion read 0xE0024; 0 -> TB_DP_ERR_BWFAIL ("failed (ignored)" in macOS:
 * the caller decides, cf. DCP property dp2-ignore-bw-alloc-failure). Bring-up / mode-set step only. */
int tb_dp_bw_request(const struct tb_dpcd_ops *d, uint64_t tunnel_bps, unsigned granularity_dpcd,
		     struct tb_dp_bw_result *res);

/* ------------------------------------------------------------------ asymmetric link threshold */
#define TB_DP_ASYM_THRESHOLD_100MBPS 0x1c2u /* boot-arg tb_asymmetric_bw_threshold_100_mbps default = 450 = 45 Gb/s */
enum { TB_LINK_SYM = 0, TB_LINK_ASYM = 1 };
/* One threshold for up and down (macOS configureLinkMode; the 36 Gb/s hysteresis is Linux only and not
 * used). Asymmetric when the required bandwidth of the port EXCEEDS the threshold (strict, INFERRED from "exceeds")
 * and the hardware bandwidth is below the maximum (hw_below_max). Pure function: the 9-step transition is obcm_policy. */
int tb_dp_link_mode_wanted(unsigned required_100mbps, unsigned threshold_100mbps, int hw_below_max);

#ifdef __cplusplus
}
#endif

#endif /* TBCORE_DP_SEQ_H */
