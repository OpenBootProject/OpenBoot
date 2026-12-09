/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_seq: the order of the ACIO bring-up and its teardown as pure logic, plus the two table-driven pieces the bring-up
 * reads from the SSDT node (_DSD buffers and the ADT tunables); host-tested by tests/tb_host/test_obtb_seq.c.
 *
 * Bring-up order (tbmon `tb h3k; tb h4a; tb m3fast 206; tb ring0`, HW PASS tb5-h5-default, port 2):
 *   PHY      ATC PHY in CIO mode (obatc phy_open(CIO): tb_phy_cio_seq A1..A8, PHY left up)
 *   DOMAINS  ATCn_CIO, CIO_PCIE, CIO_USB, CIO_AUSS on, in that order (PMGR, at EL2: TB_PWR ACIO, core/obtb_el2.h)
 *   PHYUP    the rest of the PHY CIO bring-up (obatc phy_up, OBATC_IF v3: tunables, crossbar, lane overrides, PHY CPU boot, reset release;
 *            tbmon `tb phyup`, HW PASS tb5-w9f-6 between `tb h4a` and `tb m3fast`). Skipped (passes, logged) without the port controller's
 *            data status word (orientation) or without phy_up; the P2a order is then unchanged. Undone by the PHY close (part B).
 *   EDGE     CIO reconfig edge (at EL2: TB_PWR EDGE; the M3 starts here and posts HELLO)
 *   RTKIT    obtb_m3seq to ready
 *   M3CTRL   rc+0x0c = 3 (start | cable), or 2 when the last off-leg held LSTX low (macOS)
 *   FWREADY  rc+0xa8 & 0x7f000000 == 0x01000000, ceiling 1 s
 *   TUNABLES the ten ADT tunable tables (obtb_tun_order)
 *   DART     identity map, streams 0x0 and 0x10
 *   RING0    ring 0 RX then TX, raw
 *   READ     router 0 config dword 0 -> vid 0x05ac did 0x2012
 *   LSTX     the port's LSTX pin to FUNC1 (at EL2: TB_PWR LSTX). Placed where the hardware runs had it: the H5 run (tb5-h5-default)
 *            had no LSTX at all, the H7 run (tb5-w6a-8) set it after H5 PASS and before enum. The macOS order (after rc+0x0c, before
 *            FW ready) is INFERRED and not used.
 *   ENUM     the connection manager on ring 0 (core/obtb_cm.h, tbmon `tb enum`): H7 route 0x1, H8 the chain. Skipped like PHYUP. Config
 *            space writes only (volatile); nothing to undo beyond the release.
 * Teardown releases exactly what came up, in reverse: rings, DART streams, domains, PHY. "Domains" is TB_PWR RELEASE_PORT
 * (LSTX to its hold level, then ACIO off), so it also covers EDGE and LSTX; it is owed when the domains step itself failed
 * (EL2 keeps the request after a timeout, part of the closure may be on). Port 1 (the debug link) is never accepted.
 */
#ifndef OBTB_SEQ_H
#define OBTB_SEQ_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum obtb_step {
	OBTB_STEP_PHY = 0,
	OBTB_STEP_DOMAINS,
	OBTB_STEP_PHYUP,
	OBTB_STEP_EDGE,
	OBTB_STEP_RTKIT,
	OBTB_STEP_M3CTRL,
	OBTB_STEP_FWREADY,
	OBTB_STEP_TUNABLES,
	OBTB_STEP_DART,
	OBTB_STEP_RING0,
	OBTB_STEP_READ,
	OBTB_STEP_LSTX,
	OBTB_STEP_ENUM,
	OBTB_STEP_UP,     /* all done */
	OBTB_STEP_FAILED, /* latched; only teardown follows */
	OBTB_NSTEPS
};

struct obtb_seq {
	int step;
	uint32_t done;    /* bit per completed step */
	int fail_step;    /* step that failed, or -1 */
	int fail_code;
};

/* Ports this build may drive: compile define OBTB_PORTS, a bit per port (default ports 2 and 3). /DOBTB_PORTS=0x4 drives port 2 only: the
 * port-3 instance logs `bring-up refused` and touches nothing (no stale release either). Port 1 (the debug link) is refused whatever the
 * mask says. */
#ifndef OBTB_PORTS
#define OBTB_PORTS ((1u << 2) | (1u << 3))
#endif
struct obtb_port_info {
	unsigned port;     /* 1..3, the _DSD port-number */
	unsigned enabled;  /* policy: the driver may drive it (port 1 = the debug link: 0) */
	unsigned root;     /* apciec index of the port's PCIe root */
	unsigned pcie;     /* the EL2 PCIe services serve this root */
};
const struct obtb_port_info *obtb_port_lookup(unsigned port); /* NULL for a port outside 1..3 */
int obtb_port_ok_mask(unsigned port, unsigned mask); /* 2 or 3, and its bit set in mask */
int obtb_port_ok(unsigned port);                     /* obtb_port_ok_mask(port, OBTB_PORTS) */
void obtb_seq_init(struct obtb_seq *s);
int obtb_seq_next(const struct obtb_seq *s);         /* step to run now */
int obtb_seq_result(struct obtb_seq *s, int rc);     /* 0 = the step passed; returns the next step */
/* Undo steps for what completed, in teardown order (RING0, DART, DOMAINS, PHY); returns their count. */
unsigned obtb_seq_teardown(const struct obtb_seq *s, int *steps, unsigned cap);
const char *obtb_seq_name(int step);

/* rc block (row 1) */
#define OBTB_RC_M3CTRL 0x0cu
#define OBTB_RC_M3CTRL_START_CABLE 3u
#define OBTB_RC_FWSTATE 0xa8u
#define OBTB_FWSTATE_MASK 0x7f000000u
#define OBTB_FWSTATE_READY 0x01000000u
#define OBTB_FWREADY_US 1000000u
int obtb_fw_ready(uint32_t fwstate);

/* ---- ADT tunables, as _DSD buffers of the TBN node: 24-byte records {u32 off, u32 size, u64 mask, u64 value};
 * write = (read & ~mask) | value (the monitor's mask32). Only size 4 is accepted. ---- */
struct obtb_tun_src {
	const char *prop;
	unsigned row;  /* SSDT memory row: 0 NHI, 1 rc, 2 hbw fabric, 3 lbw fabric */
	uint32_t base; /* offset inside the row */
};
#define OBTB_NTUN 10u
extern const struct obtb_tun_src obtb_tun_order[OBTB_NTUN];

struct obtb_tun {
	uint32_t off, size;
	uint64_t mask, val;
};
unsigned obtb_tun_count(uint32_t len); /* records in a buffer; 0 when len is not a multiple of 24 */
int obtb_tun_get(const uint8_t *buf, uint32_t len, unsigned i, struct obtb_tun *t);
/* 0 when every record has size 4 and base + off + 4 <= row_len; else -(1 + index of the first bad record). */
int obtb_tun_check(const uint8_t *buf, uint32_t len, uint32_t base, uint32_t row_len);
uint32_t obtb_tun_word(uint32_t old, uint64_t mask, uint64_t val);

#ifdef __cplusplus
}
#endif

#endif
