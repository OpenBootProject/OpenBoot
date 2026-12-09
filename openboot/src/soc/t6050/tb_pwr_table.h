/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tb_pwr_table.h: the per-port PMGR device table of the EL2 TB power service (TB_SVC_PWR, tbsvc/tbsvc_pwr.c).
 *
 * Built once, pre-launch, per port (2 or 3), so that a refusal of one port never touches the other. The rules are those of the
 * monitor's table (tbmon_w.c w_init / add_closure / cmd_h4a, run on hardware), as pure logic over a record source:
 *   - devices: the PHY gates 0..2 of atc-phy<n> (USB_AON_V, COMMON, PHYMXWRAP) and the ACIO gates that the macOS order d0, d1, d2,
 *     d4 selects from acio<n>'s clock-gates (acio_d_gate_id, tb_acio_gates.c), with their parents, depth <= 6, parents first;
 *   - name cross-check: the PHY gates must be named ATC<n>_USB_AON_V / _COMMON / _PHYMXWRAP and the ACIO gates ATC<n>_CIO /
 *     _CIO_PCIE / _CIO_USB / _CIO_AUSS (n = port - 1);
 *   - a device that reads on (PS low byte 0xff) when the table is built is "was-on": the engine never writes it;
 *   - refusals (the port is unavailable, nothing is ever written on it): a device of port 1 in the closure (a gate of atc-phy0 /
 *     acio0 / apciec0, or a name ATC0_* / AUSB0_*); a USB_AON device that is off (the VDD_CIO rail is nobody's here); a device
 *     outside ATC<n>_ / AUSB<n>_ that is off (a foreign parent this port could lower under another user); the LSTX pin checks:
 *     the pin word base + 4 * (pin & 0xff) must lie inside aop-gpio0 reg 0 and differ from acio0's pin;
 *   - one named exception to the foreign-off refusal (owner decision 2026-12-06): the PMGR device named exactly "AUSS" (PS word
 *     0x280600248 on the M5 Pro, parent of ATC<n>_CIO_AUSS, off at init in P0 / P1), when it is in the ACIO closure, is accepted
 *     and marked TBP_F_SHARED: a TB-owned parent of both TB ports, raised and lowered by the engine under a reference count over
 *     the ports (tb_pwr_engine.h, struct tbe_share). AUSS on at init stays was-on, read-only. Its own parents get no exception.
 * The apciec gates of the monitor's table are not part of this table: no op of this plan powers the PCIe root (later plan TB_RC).
 * Pure C99: no globals, no MMIO (the PS reads go through the source), no waits.
 */
#ifndef TB_PWR_TABLE_H
#define TB_PWR_TABLE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TBP_MAXDEV 16u
#define TBP_NAME 18u
#define TBP_DEPTH 6u

struct tbp_src {
	void *ctx;
	/* PMGR record of `id` (die 0): 0 = found. ps = PS word address, fl = record flags (0x10 = virtual, no PS word), par = parent ids
	 * (0 = none). */
	int (*rec)(void *ctx, uint16_t id, uint64_t *ps, uint8_t *fl, uint16_t par[4]);
	/* name of `id`, NUL-terminated into buf: 0 = found */
	int (*name)(void *ctx, uint16_t id, char *buf, unsigned cap);
	/* one PS word read: 0 = read */
	int (*rd32)(void *ctx, uint64_t pa, uint32_t *v);
};

struct tbp_in { /* the ADT facts of one port, and of port 1 for the refusals */
	unsigned port;                /* 2 or 3 */
	const uint32_t *phy_g;        /* atc-phy<port-1> clock-gates */
	unsigned phy_n;
	const uint32_t *acio_g;       /* acio<port-1> clock-gates */
	unsigned acio_n;
	unsigned acio_npower;         /* acio<port-1> power-gates count (the d remap needs >= 4) */
	const uint32_t *p1_g[3];      /* atc-phy0, acio0, apciec0 clock-gates (any may be NULL) */
	unsigned p1_n[3];
	uint64_t gpio_base, gpio_size; /* aop-gpio0 reg 0 */
	int has_lstx;                 /* acio<port-1> has gpio-lstx */
	uint32_t lstx_pin;
	int has_lstx0;                /* acio0 has gpio-lstx */
	uint32_t lstx0_pin;
};

#define TBP_F_NOPS 0x01u  /* virtual record: no PS word */
#define TBP_F_WASON 0x02u /* read on when the table was built: never written (critical) */
#define TBP_F_PHY 0x04u   /* one of the three PHY gates */
#define TBP_F_ACIO 0x08u  /* one of the four ACIO gates */
#define TBP_F_SHARED 0x10u /* AUSS off at init: the one allowed foreign parent, shared by the TB ports with a reference count */

struct tbp_dev {
	uint16_t id;
	uint8_t flags;
	uint8_t np;      /* parents */
	uint8_t par[4];  /* parent indices into dev[] (each < own index) */
	uint64_t ps;
	uint32_t init_v; /* PS word read when the table was built (0 for a virtual record) */
	char name[TBP_NAME];
};

enum tbp_why {
	TBP_OK = 0,
	TBP_W_ARG,     /* bad arguments (port, missing node data) */
	TBP_W_REC,     /* a PMGR record is missing */
	TBP_W_PSREAD,  /* a PS word read faulted */
	TBP_W_FULL,    /* more than TBP_MAXDEV devices */
	TBP_W_DEPTH,   /* parent chain deeper than TBP_DEPTH */
	TBP_W_MAP,     /* gate list too short, power-gates < 4, or a gate id with a die field */
	TBP_W_NAME,    /* a gate is not named as its slot wants */
	TBP_W_PORT1,   /* a device of port 1 (the debug link) in the closure */
	TBP_W_USBAON,  /* an off USB_AON device in the closure */
	TBP_W_FOREIGN, /* an off device outside ATC<n>_ / AUSB<n>_ in the closure */
	TBP_W_LSTX,    /* LSTX pin missing, outside aop-gpio0 reg 0, or the same as acio0's */
	TBP_W_ACIO_ON, /* an ACIO gate already on at init: EL2 did not raise it and does not own it */
	TBP_W_MOVING,  /* a writable closure word neither 0x00 nor 0xff at init (another agent is moving it) */
	TBP_NWHY
};

#define TBP_PHY_AON 0
#define TBP_PHY_COMMON 1
#define TBP_PHY_MXWRAP 2
#define TBP_ACIO_CIO 0  /* d0 */
#define TBP_ACIO_PCIE 1 /* d1 */
#define TBP_ACIO_USB 2  /* d2 */
#define TBP_ACIO_AUSS 3 /* d4 */

struct tbp_port {
	unsigned port;
	int why;                     /* enum tbp_why; TBP_OK = available */
	char why_dev[TBP_NAME];      /* the device a refusal names ("" if none) */
	struct tbp_dev dev[TBP_MAXDEV];
	unsigned ndev;               /* topological order: parents before children */
	int8_t phy[3];               /* dev index of USB_AON_V, COMMON, PHYMXWRAP */
	int8_t acio[4];              /* dev index of CIO, CIO_PCIE, CIO_USB, CIO_AUSS (macOS order d0, d1, d2, d4) */
	uint64_t lstx_pa;            /* the pin word */
};

/* Build the table of one port. Returns out->why. On a refusal the device list is kept as far as it was built (for the print). */
int tbp_build(const struct tbp_src *src, const struct tbp_in *in, struct tbp_port *out);
const char *tbp_why_name(int why);
/* 1 when dev[i] is in the ACIO group's closure (an ACIO gate or a parent of one, transitively). */
int tbp_in_acio_closure(const struct tbp_port *t, unsigned i);

#ifdef __cplusplus
}
#endif
#endif
