/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_u3: the connection manager's half of the USB3 tunnel to the dock hub, after the enumeration (obtb step ENUM): the obcm_tunnel
 * USB3 paths (host USB3 down adapter -> device router 0x1 USB3 up adapter) and the adapter enables, the sequence of `tb tun <port> 2`
 * (openboot/src/soc/t6050/tbmon_w.c en_tun_one / en_tun_enable; HW PASS tb5-ud-3: paths 0:4/8>1/8 c2 and 1:1/8>20/8 c20, enable h4=c0000400
 * d20=c0000410, host CS_4 0x1500 before and 0x1080 at U0 after the PIPE mux). Adapter capability id 4 (USB4 specification layout,
 * INFERRED: every write is read back and logged): USB3 CS_0 bit 31 PE, bit 30 V. Enable: the device (up) adapter first, then the host
 * (down) adapter (macOS USBUpAdapter::activateInternal). The PIPE mux is obatc's (OBATC_IF u3_mux) and comes after this open; the
 * teardown runs the other way: mux back, adapters off (host first, then device), paths closed (obcm_tun_close).
 * Pure logic, host-tested by tests/tb_host/test_obtb_u3.c over fabsim. */
#ifndef OBTB_U3_H
#define OBTB_U3_H

#include "obtb_cm.h"
#include "obcm_tunnel.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OBTB_U3_CAPID_ADAP 4u
#define OBTB_U3_PE (1u << 31)
#define OBTB_U3_V (1u << 30)
#define OBTB_U3_CS4_U0_MASK 0xff00u /* host USB3 adapter CS_4 bits 15:8: 0x15 before the PIPE mux, 0x10 at U0 (0x1080 at HW tb5-ud-3) */
#define OBTB_U3_CS4_U0 0x1000u
#define OBTB_U3_U0_US 1000000u      /* ceiling for U0 after the mux (the plan's 1 s) */

/* A USB3 tunnel of a router below the first one (hierarchical per link, like the PCIe ones): parent's USB3 down adapter -> child's USB3 up adapter. */
#define OBTB_U3_XLINKS OBCM_ENUM_MAX_ROUTERS
struct obtb_u3_link {
	unsigned id, src_idx, dev_idx, ha, da;
	uint64_t src_route, dev_route;
	int open;
	int enabled;
};

struct obtb_u3 {
	struct obcm_tun *t;
	int own_t;    /* the model was created here (and is destroyed by close); 0 = borrowed from the caller (a PCIe tunnel on the same enumeration shares it) */
	unsigned id, ha, da, dev_idx;
	uint64_t dev_route;
	int open;     /* the paths exist */
	int enabled;  /* both adapters enabled */
	unsigned nx;
	struct obtb_u3_link x[OBTB_U3_XLINKS];
};

/* Create the tunnel model (or use `shared`, one model per enumeration: the op 0x33 credit negotiation and the HopID allocation are per model, so two tunnels
 * of one router chain must share it), open the paths, enable the adapters. 0 or a negative code (stage in u->open / u->enabled; the caller closes). */
int obtb_u3_open(struct obtb_cm *m, struct obcm_enum *e, struct obcm_tun *shared, struct obtb_u3 *u);
/* Host USB3 adapter CS_4 until bits 15:8 read 0x10 (U0) or the ceiling; *cs4 = the last value. 0 = U0, TB_ERR_TIMEOUT otherwise. */
int obtb_u3_wait_u0(struct obtb_cm *m, struct obtb_u3 *u, uint32_t us, uint32_t *cs4);
/* Adapters off (host first, then device), paths closed, model freed. Safe on a partly opened tunnel. Returns the first error or 0. */
int obtb_u3_close(struct obtb_cm *m, struct obtb_u3 *u);

/* Hot-plug (EVENTS-PORTS plan B.4), both called from the obcm_event hooks of the worker:
 * _drop_below: the router at index `root` and everything below it are going away (obcm_event invalidate hook, before the model drops them). Every
 *   link tunnel whose device router is root or below is forgotten (no config I/O to the dead side); the source adapter of a surviving parent is
 *   disabled best effort. The paths themselves are released by obcm_tun_router_lost in the same event (the tunnel ids are not closed here).
 *   When root is the first router the tunnel to it is forgotten too (open = enabled = 0). Returns the number of tunnels forgotten.
 * _sync: one link tunnel for every router of the model that has none yet (parents first, the order of _open); the first tunnel must exist.
 *   Returns the number of links opened, or a negative code when there is no first tunnel. A failing link is undone and does not stop the rest. */
unsigned obtb_u3_drop_below(struct obtb_cm *m, const struct obcm_enum *e, struct obtb_u3 *u, unsigned root);
int obtb_u3_sync(struct obtb_cm *m, struct obcm_enum *e, struct obtb_u3 *u);

#ifdef __cplusplus
}
#endif

#endif
