/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_pcie: the connection manager's half of the PCIe tunnel to the dock (P2c step (a)), after the enumeration (obtb step ENUM): the obcm_tunnel PCIe
 * paths (host PCIe down adapter -> device router 0x1 PCIe up adapter) and the adapter enables, the sequence of `tb tun <port> 1` that passed on the
 * M5 (openboot/src/soc/t6050/tbmon_w.c en_tun_one / en_tun_enable: host adapter first, then the device adapter; PCIe adapter CS_0 bit 31 PE,
 * adapter capability id 4, every write read back and logged). The root complex side is core/obtb_rc.c and EL2 (TB_RC, TB_DART); this file does not touch it.
 * Teardown: adapters off (host first, then device), paths closed (obcm_tun_close).
 * Pure logic, host-tested by tests/tb_host/test_obtb_cm.c over fabsim. */
#ifndef OBTB_PCIE_H
#define OBTB_PCIE_H

#include "obtb_cm.h"
#include "obcm_tunnel.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OBTB_PCIE_CAPID_ADAP 4u
#define OBTB_PCIE_PE (1u << 31)

/* One tunnel of a router below the first one: PCIe tunnels are hierarchical, each link has its own from the parent's down adapter
 * to the child's up adapter (HW H0 capture: host 3 -> dock 9, dock A -> XDR1 9, XDR1 A -> XDR2 9). */
#define OBTB_PCIE_XLINKS OBCM_ENUM_MAX_ROUTERS
struct obtb_pcie_link {
	unsigned id, src_idx, dev_idx, ha, da;
	uint64_t src_route, dev_route;
	int open;     /* the paths exist */
	int enabled;  /* both adapters enabled */
};

struct obtb_pcie {
	struct obcm_tun *t;
	int own_t;    /* created here (destroyed by close); 0 = borrowed (shared with the USB3 tunnel) */
	unsigned id, ha, da, dev_idx;
	uint64_t dev_route;
	int open;    /* the paths exist */
	int enabled; /* both adapters enabled */
	unsigned nx;                                   /* links of routers deeper than the first, in discovery order (parents first) */
	struct obtb_pcie_link x[OBTB_PCIE_XLINKS];
};

/* Create the tunnel model (or use `shared`: one model per enumeration, see obtb_u3.h), open the paths, enable the adapters. 0 or a negative code (stage in p->open / p->enabled; the caller closes). */
int obtb_pcie_open(struct obtb_cm *m, struct obcm_enum *e, struct obcm_tun *shared, struct obtb_pcie *p);
/* Adapters off (host first, then device), paths closed, model freed. Safe on a partly opened tunnel. Returns the first error or 0. */
int obtb_pcie_close(struct obtb_cm *m, struct obtb_pcie *p);

/* Hot-plug (EVENTS-PORTS plan B.4), both called from the obcm_event hooks of the worker:
 * _drop_below: the router at index `root` and everything below it are going away (obcm_event invalidate hook, before the model drops them). Every
 *   link tunnel whose device router is root or below is forgotten (no config I/O to the dead side); the source adapter of a surviving parent is
 *   disabled best effort. The paths themselves are released by obcm_tun_router_lost in the same event (the tunnel ids are not closed here).
 *   When root is the first router the tunnel to it is forgotten too (open = enabled = 0). Returns the number of tunnels forgotten.
 * _sync: one link tunnel for every router of the model that has none yet (parents first, the order of _open); the first tunnel must exist.
 *   Returns the number of links opened, or a negative code when there is no first tunnel. A failing link is undone and does not stop the rest. */
unsigned obtb_pcie_drop_below(struct obtb_cm *m, const struct obcm_enum *e, struct obtb_pcie *p, unsigned root);
int obtb_pcie_sync(struct obtb_cm *m, struct obcm_enum *e, struct obtb_pcie *p);

#ifdef __cplusplus
}
#endif

#endif
