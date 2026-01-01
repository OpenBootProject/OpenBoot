/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The configuration space the guest sees for the N1 module's Bluetooth function (WLAN_BOOT=1, wlan_boot.c). The guest gets one PCI segment
 * whose bus 0 holds exactly one device, 00:00.0, a type-0 single-function endpoint that is the real 01:00.2 (106b:1903) behind apcie0 port 0.
 * The root port, the control function (01:00.0, 1901) and the Wi-Fi function (01:00.1, 1902) stay EL2's and do not appear.
 *
 * What the guest reads and what reaches the device:
 *   0x00 id, 0x08 class/revision, 0x2c subsystem: the device's own words.
 *   0x04 command/status: the device's; a write forwards memory space (bit 1), bus master (bit 2), parity (6), SERR (8) and INTx disable (10)
 *        (cmd_hold bits always on, the guest reading back its own value for them),
 *        status written 0 (its RW1C bits are never cleared by a byte write to the command half). Capabilities List follows the shown list.
 *   0x0c: the device's cache line size and latency timer; header type 0x00 (the multi-function bit hidden), BIST 0.
 *   0x10/0x14 BAR0: a shadow. It decodes `bar_size` bytes at `bar_ipa` (64-bit, prefetchable, the real BAR's type bits): sizing reads the
 *        size mask, an address write is kept. The real BAR stays where EL2 put it; stage 2 maps bar_ipa onto it. The other BARs and the
 *        expansion ROM read 0.
 *   0x34 capabilities (msi_shown only; else 0 and no capability list): one emulated MSI capability at 0x50 (64-bit address, one vector, no masking). The guest's address/data/enable are kept
 *        here; `msi_changed` tells the glue (which programs the device's own MSI). The device's PM, PCIe and extended capabilities are hidden
 *        (0x100 reads 0): the guest cannot move the function to D3 or change its link.
 *   0x3c: interrupt line kept, interrupt pin 0 (no INTx).
 * Every other device or function of the segment reads all-ones and drops writes. Access sizes 1, 2, 4, naturally aligned; anything else reads
 * all-ones and is counted. Pure: no MMIO, no globals, no print. One caller at a time (the glue holds a lock). */
#ifndef WLAN_VCFG_H
#define WLAN_VCFG_H

#include "types.h"

#define WLAN_VCFG_MSI_CAP 0x50u
/* wifi1: an optional vendor-specific capability (id 0x09) at 0x60, after the MSI capability in the list (or alone): byte 2 its length, then `vs_len`
 * bytes the glue filled (wlan_boot.c: a signature, the DMA offset and the machine's Wi-Fi address for a device that has no ACPI node to carry them).
 * Read-only. vs_len 0 (init): absent. */
#define WLAN_VCFG_VS_CAP 0x60u
#define WLAN_VCFG_VS_MAX 28u

struct wlan_vcfg_ops {
    u32 (*rd)(void *ctx, u32 reg);          /* one aligned 32-bit word of the real function's configuration space */
    void (*wr)(void *ctx, u32 reg, u32 val); /* the same, written */
    /* the guest changed its MSI programming: enable, 64-bit address, 16-bit data (may be NULL) */
    void (*msi_changed)(void *ctx, bool enable, u64 addr, u16 data);
    /* every guest write outside the command/status dword (0x04) and BAR0 (0x10, 0x14) is reported here before it is applied (may be NULL): off is
     * the byte offset inside the function's configuration space, val the value written (the size's lanes), forwarded true when the write
     * reached the real function (only the cache line size and latency timer at 0x0c; EL2 keeps 0x3c and MSI, everything else is dropped) */
    void (*note)(void *ctx, u32 off, u32 size, u32 val, bool forwarded);
    void *ctx;
};

struct wlan_vcfg_cnt {
    u32 reads, writes, absent, bad, bar_writes, cmd_writes, msi_writes, dropped;
    u32 held; /* command writes that would have cleared a cmd_hold bit */
};

struct wlan_vcfg {
    u64 bar_ipa;  /* where the guest finds BAR0, the value BAR0 holds at reset (the firmware's assignment) */
    u32 bar_size; /* power of two, at least 16 bytes */
    u32 bar_lo, bar_hi;
    u8 int_line;
    u16 msi_ctrl;
    u32 msi_lo, msi_hi;
    u16 msi_data;
    u8 msi_mmc; /* log2 of the messages the capability offers (Multiple Message Capable), 0 at init: one. The guest's Multiple Message Enable
                 * (msi_ctrl bits 6:4) is kept, clamped to it */
    bool msi_shown; /* false (init): no capability list, 0x34 and the MSI words read 0, MSI writes dropped. No MSI reaches the guest yet,
                     * and with the capability shown pci.sys asks for a message interrupt the guest cannot get: the Windows driver fails
                     * to start with problem 12 (run wlan2-k6). Set true once EL2 delivers the function's MSI. */
    u16 cmd_hold;    /* command bits kept on in the real function whatever the guest writes (0 at init: none). The guest reads back its own value
                      * for these bits. WLAN_BOOT holds memory space and bus master: from the os stage on the module pages its memswap working
                      * copy by DMA, and a guest that clears bus master (BAR sizing, a stopped or failed device) would make it abort (exec_stage 3). */
    u16 cmd_guest;   /* the guest's last command value */
    u8 dev;          /* the device number on bus 0 this instance answers for (0 at init); function 0 only */
    u8 vs_len;       /* bytes of vs shown after the 3-byte capability header at WLAN_VCFG_VS_CAP (0: no such capability) */
    u8 vs[WLAN_VCFG_VS_MAX];
    bool cmd_written;
    struct wlan_vcfg_cnt cnt;
};

void wlan_vcfg_init(struct wlan_vcfg *v, u64 bar_ipa, u32 bar_size);
/* off is the byte offset inside the segment's ECAM window (bus << 20 | dev << 15 | fn << 12 | reg) */
u32 wlan_vcfg_read(struct wlan_vcfg *v, const struct wlan_vcfg_ops *o, u64 off, u32 size);
void wlan_vcfg_write(struct wlan_vcfg *v, const struct wlan_vcfg_ops *o, u64 off, u32 size, u32 val);
/* BAR0 holds bar_ipa (the guest kept the firmware's assignment) */
bool wlan_vcfg_bar_home(const struct wlan_vcfg *v);

#endif
