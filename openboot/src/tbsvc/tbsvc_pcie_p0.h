/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_pcie_p0.h: pure allowlist of the apciec1 port-config page 0 trap (P2c plan 5.4, offsets from the page-0 study).
 * Pure logic: no MMIO, no globals. The trap handler (not in this change) calls it per trapped access. */
#ifndef TBSVC_PCIE_P0_H
#define TBSVC_PCIE_P0_H

#include <stdint.h>

#define TBP0_OK 0
#define TBP0_E_SIZE (-1)   /* not a 4-byte aligned access */
#define TBP0_E_RANGE (-2)  /* offset outside page 0 or not a register of the block */
#define TBP0_E_RO (-3)     /* write to a read-only or denied register */
#define TBP0_E_VALUE (-4)  /* write refused by the value rule */
#define TBP0_E_CTX (-5)    /* the context itself is not acceptable: EL2 must not open the page */

#define TBP0_PAGE_SIZE 0x4000u
#define TBP0_MAX_TUN 4

struct tbp0_tun { uint32_t off, mask, value; }; /* ADT apcie-config-tunables record, size 4 */

struct tbp0_ctx {
	struct tbp0_tun tun[TBP0_MAX_TUN]; /* parsed from the ADT; the offset set is exactly these */
	unsigned ntun;
	uint32_t owned_sid[8];             /* bitmap of the SIDs the guest may bind (usbpt identity table) */
	uint32_t s_i2a;                    /* INTR2AXI stream, refused as a target */
	uint32_t pool_base, pool_count;    /* the root's block of AIC lines: the value a table entry may name */
	uint32_t spi_base, spi_count;      /* the table index window (device MSI data = frame SPI); count 0: the same as the block */
	uint32_t msi_lo, msi_hi;           /* the values EL2 wrote to 0x168 / 0x16c */
};

/* Validates the context before the trap is opened. Returns TBP0_OK or TBP0_E_CTX. Run once per root, at setup. */
int tbp0_ctx_check(const struct tbp0_ctx *c);

/* 1 when a write that tbp0_check accepted must wait until TB_DART has bound the root's streams (guard-review rule: the streams must hold the guest table before
 * a device can reach memory or an interrupt): LTSSM enable (0x80 with bit 0), a non-zero RID2SID entry, MSICFG, MSIADDR and a non-zero MSI table entry. */
int tbp0_needs_dart(uint32_t off, uint32_t newv);

/* is_write 0: read, 1: write. old is the register value before the write (EL2 reads it); new the value written. */
int tbp0_check(const struct tbp0_ctx *c, uint32_t off, uint32_t size, int is_write, uint32_t old, uint32_t newv);

#endif
