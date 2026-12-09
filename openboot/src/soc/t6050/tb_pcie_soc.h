/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tb_pcie_soc.h: per-SoC values of the TB root PCIe path that are not in the ADT (P2c checks, hardware runs of the monitor `tb dmsi`), measured on apciec1
 * (port 2). apciec2 (port 3) uses the same values, INFERRED, not measured: its DART node in the ADT equals dart-apciec1's apart from address, dart-id and
 * line (same bypass, same layout), and the doorbell is one AIC page for every root. A wrong value fails closed: TB_DART INSTALL refuses a DART whose PARAMS
 * version differs, a wrong doorbell page drops the root's MSIs at the DART (a latched fault, nothing written elsewhere). A port-3 run replaces this note. */
#ifndef TB_PCIE_SOC_H
#define TB_PCIE_SOC_H

/* The INTR2AXI stream of dart-apciec1: ADT bypass-255, seen as the only fault bit with all streams closed (P2C-CHECKS M2a). */
#define TBP_SOC_S_I2A 255u
/* The page INTR2AXI writes the MSI doorbell to: fault detail of stream 255, address 0x2_80188014 for data 160..191 (+4 per 32 data values;
 * one 16 KiB page covers data 0..511). Form A maps exactly this page for stream 255. */
#define TBP_SOC_DOORBELL_PAGE 0x280188000ULL
/* The streams that carry the guest's identity table: SID 0 (a RID without a RID2SID entry, M3 (1)) and SIDs 1 and 2 (the two dock endpoints, as macOS). */
#define TBP_SOC_OWNED_SIDS 0x7u

#endif
