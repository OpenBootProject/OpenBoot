/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_rc.h: TB_RC (0xC6000105) for the root complex of a TB port (apciec1 = port 2, apciec2 = port 3; apciec0 = port 1 never): the PCIe gate of the port and the MSI side of the root that only EL2 may write
 * (P2c plan 5.2 "op PCIE", step 3). The plan named it TB_PWR op 7; it is a separate call so the proven TB_PWR engine stays untouched (the one change
 * there is an interlock: ACIO off / RELEASE_PORT answer E_PRECOND while this call has the gate on). Pure: register access through ops, no wait, no print.
 *   x1 port (2 or 3: one instance per root, tbrc_set picks it), x2 op, x3 arg.
 *   QUERY (0):   x1 = state bits (TBRC_ST_*), x2 = capability bits.
 *   PCIE (1):    arg 1 gate on, 0 gate off. The PS word of the root's gate (ATC1_PCIE; the virtual AUSB1_AONPCIE_V has no word) goes through the PMGR
 *                PS rule (tb_ps_word.h) one step per register access; PENDING until ACTUAL = want, call again. On needs ACIO ON (state CIO_PS) and
 *                every parent that has a PS word reading ACTUAL f, else E_PRECOND. Off needs TB_DART REMOVE done and the MSI side cleared, else E_PRECOND.
 *   MSI (2):     arg 1 program, 0 clear. Needs the gate ON, TB_DART INSTALL done, and the port enabled (page 0 +0x804 bit 0). Program writes, in this
 *                order: INTR2AXI i2a+0x80 = 1 (the proven `tb pcie` write, here after the DART as the plan wants), page 0 MSIADDR 0x168 / 0x16c, the pool's
 *                MSI table entries 0x3800 + 4k = 0x80000000 | k, MSICFG 0x124 = 1. Clear: MSICFG 0, entries 0 (i2a is left as `tb off` leaves it).
 * Every call makes at most TBRC_CALL_ACCESSES register accesses.
 */
#ifndef TBSVC_RC_H
#define TBSVC_RC_H

#include <stdint.h>
#include "tbsvc.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TBRC_OP_QUERY 0u
#define TBRC_OP_PCIE 1u
#define TBRC_OP_MSI 2u
#define TBRC_OP_P0STAT 3u /* x1 = page-0 trap accesses accepted, x2 = refused, x3 = last refusal (offset << 32 | -rc); counters are written by the EL2 trap */

#define TBRC_OP_IRQSTAT 4u /* E4, answered by the EL2 glue: x1 = pool vectors unmasked (1) or not (0), x2 = events turned into guest SPIs, x3 = pool events that arrived with the MSI side off */

#define TBRC_CAP_PCIE (1u << 0)
#define TBRC_CAP_MSI (1u << 1)

#define TBRC_ST_GATE_ON (1u << 0)    /* the gate word reads RUN and the steps are done */
#define TBRC_ST_GATE_BUSY (1u << 1)  /* a level change is in progress */
#define TBRC_ST_MSI_ON (1u << 2)

#define TBRC_CALL_ACCESSES 48u
#define TBRC_MSI_CHUNK 16u /* table entries per MSI call: about 0.7 us each on the root's page, so a call stays well under 25 us (measured: 36 accesses took 26 us) */
#define TBRC_MAX_PAR 4u
#define TBRC_CEILING_US 8000u /* the macOS PS wait (tb_pwr_engine.h): past it the call answers TIMEOUT and keeps the request */

#define TBRC_P0_STATUS 0x804u
#define TBRC_P0_MSICFG 0x124u
#define TBRC_P0_MSIADDR 0x168u
#define TBRC_P0_MSIADDRH 0x16cu
#define TBRC_P0_TABLE 0x3800u
#define TBRC_I2A_ENABLE 0x80u

/* E4: the root's MSI pool reaches the guest as static rows. The RC raises AIC vector TBRC_AIC_VEC0 + k for pool index k (P2C-PLAN F6: 0x720 + 160..191 =
 * 1984..2015), and EL2 raises the guest's SPI k (identity: the shared MSI frame's SPIs are the pool numbers, and the table data a guest device writes is k).
 * Pure: 1 and *idx = k when AIC event `ev` (die << 24 | type << 16 | number; type 1 = hardware) is a vector of the pool [pool_base, pool_base + pool_count),
 * else 0. irqs_per_die is the AIC's per-die interrupt count. */
#define TBRC_AIC_VEC0 0x720u
#define TBRC_EV_TYPE_HW 1u
int tbrc_event_pool(uint32_t ev, uint32_t irqs_per_die, uint32_t pool_base, uint32_t pool_count, uint32_t *idx);

struct tbrc_ops {
	void *ctx;
	uint32_t (*rd)(void *ctx, uint64_t pa);
	void (*wr)(void *ctx, uint64_t pa, uint32_t v);
	uint64_t (*now)(void *ctx); /* monotonic ticks */
	uint32_t tpu;               /* ticks per microsecond */
};

struct tbrc_cfg {
	unsigned port;                     /* 2 or 3: the TB port of this root (apciec port - 1); its state word is s->state[port] */
	uint64_t gate_ps;                  /* PS word of the gate with a word; 0 = none, the call is unavailable */
	uint64_t par_ps[TBRC_MAX_PAR];     /* parents of the gates that have a PS word: must read ACTUAL f */
	unsigned npar;
	uint64_t p0, i2a;                  /* port-config page 0 and the INTR2AXI block */
	uint32_t msi_lo, msi_hi;           /* MSIADDR words (the shared frame's SETSPI_NS) */
	uint32_t pool_base, pool_count;    /* the root's block of AIC lines (index space 0 .. 0x1ff, vector = TBRC_AIC_VEC0 + line) */
	uint32_t spi_base, spi_count;      /* the MADT frame's SPIs = the device's MSI data = the table index; 0 count: identity with the block (spi = line) */
};

/* The MSI plan of one TB root (MSI-GENERIC). All roots share ONE frame [frame_base, frame_base + frame_count) (a device's MSI data is its SPI and indexes the
 * root's 256-entry table, so the frame lies inside 0 .. 255); each root owns a block of frame_count AIC lines of its own, so an AIC event names its root's
 * line and EL2 turns line l into the SPI frame_base + l - blk. Lines come from the ADT: the TB roots' pools start at lowest[] = min of their msi-vector-base,
 * the host's #msi-vectors (host_lines) end the space, root ordinal `ord` (0 .. nroots - 1, by apciec number) takes [lowest + ord * frame_count, + frame_count).
 * Returns 0 and sets *blk, or -1 (frame outside the table or over the GPU SPIs 140..143, no room for nroots blocks, ord out of range). Pure. */
int tbrc_msi_plan(uint32_t frame_base, uint32_t frame_count, uint32_t lowest, uint32_t host_lines, uint32_t floor, unsigned ord, unsigned nroots, uint32_t *blk);
/* the guest SPI of AIC event ev for a root whose block is [pool_base, + pool_count) and frame starts at spi_base: 1 and *spi, or 0 */
int tbrc_event_spi(uint32_t ev, uint32_t irqs_per_die, uint32_t pool_base, uint32_t pool_count, uint32_t spi_base, uint32_t *spi);

enum tbrc_phase { TBRC_P_IDLE = 0, TBRC_P_B28, TBRC_P_LEVEL, TBRC_P_CLR30, TBRC_P_CLR10, TBRC_P_DONE };

struct tbsvc_rc {
	struct tbrc_ops ops;
	struct tbrc_cfg cfg;
	int ready;
	uint8_t want;        /* 0 off, 0xf on */
	uint8_t phase;       /* enum tbrc_phase */
	uint8_t gate_on;
	uint8_t msi_on;
	uint8_t msi_ph;      /* 0 idle, 1 on under way (msi_k entries written), 2 off under way (msi_k entries still to clear) */
	uint32_t msi_k;
	uint8_t own;         /* a write was issued in this level change: only then are bits 30 / 10 cleared (a word that was already at the level is not ours) */
	uint64_t t_write;    /* tick of the last write of this level change */
	uint32_t accesses, call_max, writes;
	uint32_t p0_ok, p0_refused, p0_last_off; /* the trap's counters (the EL2 glue writes them) */
	int32_t p0_last_rc;
	uint8_t no_isolation; /* the launch could not take page 0 out of stage 2: PCIE on is refused (fail closed) */
};

/* 0, or TBSVC_E_INVAL (port not 2 / 3, no gate word, p0 / i2a missing, a pool that does not fit the 256-entry table, MSIADDR low bits, an unaligned PS word) */
int tbrc_init(struct tbsvc_rc *r, const struct tbrc_ops *ops, const struct tbrc_cfg *cfg);
int tbrc_handler(struct tbsvc *s, void *hctx, const struct tbsvc_req *req, struct tbsvc_res *res);

/* The roots of all TB ports behind one TB_RC registration: root[port] (NULL = that port has no TB_RC, the call is refused with E_DENIED and nothing is
 * touched). hctx of tbrc_set_handler = struct tbrc_set. */
struct tbrc_set {
	struct tbsvc_rc *root[TBSVC_NPORTS + 1];
};
int tbrc_set_handler(struct tbsvc *s, void *hctx, const struct tbsvc_req *req, struct tbsvc_res *res);

#ifdef __cplusplus
}
#endif
#endif
