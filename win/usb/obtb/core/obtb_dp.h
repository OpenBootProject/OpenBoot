/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_dp: the connection manager's half of the DP tunnels (plan WIN-DP section 3, step W2), after the enumeration and the USB3 tunnel:
 * for every DP OUT adapter that shows a sink, a host DP-IN is chosen, the USB4 DP CM handshake and capability exchange run, the obcm_tunnel
 * DP paths (video, AUX Tx, AUX Rx) are opened and the DP adapters are enabled, then HPD is awaited at the DP-IN. The sequence is the one of
 * the monitor's `tb tun <port> 204` (openboot/src/soc/t6050/tbmon_w.c en_dp_caps / en_tun_one / en_tun_enable; HW PASS tb5dp-idle2,
 * tb5dp-5k60: host DP-IN a5 -> XDR1 0x301 a11, HPD at the DP-IN).
 *
 * Register layout (adapter capability id 4, the dword offsets the monitor uses, HW-run there): CS_0 bit 31 VE, bit 30 AE, bits 26:16 the
 * video HopID; CS_1 bits 10:0 AUX Tx HopID, 21:11 AUX Rx HopID; CS_2 bit 6 HPD; +4 local capabilities, +5 remote capabilities, +6 DP status /
 * control (bit 25 CMHS, bit 26 UF). Order: CMHS on the DP OUT (set UF | CMHS, wait until the router clears CMHS, 3 s ceiling), then OUT
 * remote = IN local and IN remote = OUT local, all before the paths are activated; enables: host DP-IN HopIDs, device DP OUT HopIDs, then
 * VE | AE on both.
 *
 * Choice (pure): DP OUTs nearest first (routers by depth, then route, then adapter number: XDR1 before XDR2, the macOS order of the H0
 * capture), host DP-INs in adapter order from the router model (type 0xe0101; host of port 2: 5, 6, 9, 10 - the first two match the H0
 * timestamps, INFERRED for the others). A DP-IN is free when no tunnel of ours uses it and its CS_0 shows neither VE nor AE (INFERRED: in use
 * by someone else). How many tunnels may exist is the caller's limit (the number of free display pipes, from the EL2 display service).
 *
 * Waits: the CMHS and HPD waits are bounded polls with the obtb_cm pause as the poll interval (the ceiling is the failure bound); every
 * failure undoes what was made (adapters off, paths closed) and says where. No globals. Pure logic, host-tested by
 * tests/tb_host/test_obtb_cm.c over fabsim (fabsim's DP behaviour is GUESS). */
#ifndef OBTB_DP_H
#define OBTB_DP_H

#include "obtb_cm.h"
#include "obcm_tunnel.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OBTB_DP_MAX 4u              /* tunnels: the SoC has four display pipes (dcpext0..3) */
#define OBTB_DP_MAX_TUNNELS_DEFAULT 2u /* DpMaxTunnels default: the two XDR of the dock (was 1, the lab value of the first run); the registry value still overrides */
#define OBTB_DP_CAPID 4u
#define OBTB_DP_VE (1u << 31)
#define OBTB_DP_AE (1u << 30)
#define OBTB_DP_VHOP_SHIFT 16u
#define OBTB_DP_VHOP_MASK (0x7ffu << 16)
#define OBTB_DP_AUX_MASK 0x3fffffu
#define OBTB_DP_HPD (1u << 6)       /* CS_2 */
#define OBTB_DP_DW_LCAP 4u
#define OBTB_DP_DW_RCAP 5u
#define OBTB_DP_DW_STATUS 6u
#define OBTB_DP_CMHS (1u << 25)
#define OBTB_DP_UF (1u << 26)
#define OBTB_DP_CMHS_US 3000000u    /* CM handshake ceiling (the monitor's 3 s) */
#define OBTB_DP_HPD_US 2000000u     /* HPD at the DP-IN ceiling (the monitor's 2 s) */
#define OBTB_DP_POLL_US 1000u       /* poll interval of the bounded waits */

/* A DP OUT candidate: router index in the enumeration model and adapter number */
struct obtb_dp_out {
	unsigned idx, adp;
	uint64_t route;
};

struct obtb_dp_tun {
	int used;
	unsigned id;                /* obcm_tunnel slot */
	unsigned dpin;              /* host DP-IN adapter */
	unsigned k;                 /* DP-IN index: position of dpin in obtb_dp_dpins order (the EL2 DPX_TUNNEL k) */
	unsigned display;           /* display pipe (1..4) the EL2 bound this tunnel to; 0 = not bound (the worker sets it after DPX_TUNNEL up) */
	unsigned out_idx, out_adp;
	uint64_t out_route;
	int open, enabled, hpd;
	uint32_t in_cs2, out_cs2, in_lcap, out_lcap;
	const char *stage;          /* NULL = up; else the failing stage of the last attempt */
};

struct obtb_dp {
	struct obcm_tun *t;         /* the tunnel model of the enumeration (shared with USB3 / PCIe: one HopID allocator), borrowed */
	struct obtb_dp_tun tun[OBTB_DP_MAX];
	uint32_t timeout_us[2];     /* 0 = OBTB_DP_CMHS_US / OBTB_DP_HPD_US (tests shorten them) */
};

/* ---- pure choice ---- */
/* Host DP-IN adapters in adapter order; returns how many were written (at most max). */
unsigned obtb_dp_dpins(const struct obcm_router *host, uint8_t *adp, unsigned max);
/* DP OUT adapters of the device routers, nearest first (depth, route, adapter); returns how many were written (at most max). */
unsigned obtb_dp_outs(const struct obcm_enum *e, struct obtb_dp_out *out, unsigned max);
/* The tunnel slot that serves (idx, adp), or -1. */
int obtb_dp_find(const struct obtb_dp *d, unsigned idx, unsigned adp);

/* ---- sequences ---- */
void obtb_dp_init(struct obtb_dp *d, struct obcm_tun *t);
/* One tunnel to the DP OUT (idx, adp): DP-IN choice, CMHS + capabilities, paths, enables, HPD. *slot = the tunnel slot. 0 or a negative code;
 * on failure nothing stays open and d->tun[*slot].stage (when a slot was taken) names the stage: "dpin", "cmhs", "caps", "paths", "enable", "hpd". */
int obtb_dp_open(struct obtb_cm *m, struct obcm_enum *e, struct obtb_dp *d, unsigned idx, unsigned adp, unsigned *slot);
/* Adapters off (host DP-IN first, then the DP OUT), paths closed, slot freed. Safe on a partly opened tunnel. First error or 0. */
int obtb_dp_close(struct obtb_cm *m, struct obtb_dp *d, unsigned slot);
/* Every DP OUT that shows a sink (CS_2 HPD) and has no tunnel gets one, nearest first, while fewer than `limit` tunnels exist. Returns the number
 * opened (a failing one is undone and does not stop the rest). Idempotent: run it on every router attach / DP hot-plug event. */
int obtb_dp_scan(struct obtb_cm *m, struct obcm_enum *e, struct obtb_dp *d, unsigned limit);
/* the limit the scan is given: the tunnels already bound plus the pipes EL2 has free, at most `max` (DpMaxTunnels) and OBTB_DP_MAX */
unsigned obtb_dp_limit(unsigned used, unsigned free_pipes, unsigned max);
/* The router at index `root` and everything below it are going away (obcm_event invalidate hook, before the model drops them): every tunnel
 * whose DP OUT is there is forgotten (its paths go with obcm_tun_router_lost), its host DP-IN disabled best effort. Returns the number.
 * *dropped_displays (may be NULL) gets bit d for the display d (1..4) of every dropped tunnel that was bound, so the worker can send DPX_TUNNEL down;
 * an unbound tunnel (display 0) sets no bit. No HVC here. */
unsigned obtb_dp_drop_below(struct obtb_cm *m, const struct obcm_enum *e, struct obtb_dp *d, unsigned root, unsigned *dropped_displays);
/* Tunnels that are up. */
unsigned obtb_dp_count(const struct obtb_dp *d);

#ifdef __cplusplus
}
#endif

#endif
