/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* MSI of the passed N1 Bluetooth function (WLAN_BOOT=1): the pure half. The guest sees a GICv2m MSI frame (MADT GIC MSI Frame, published by
 * OpenBootAcpiDxe when the OPENBOOT_EXT_WLAN record has OPENBOOT_WLAN_HAS_MSI_FRAME) and programs the function's emulated MSI capability
 * (wlan_vcfg.h) with the frame's SETSPI_NS doorbell and an SPI number as data. EL2 never lets the device write the frame: the real MSI goes
 * to apcie0's own capture (doorbell = ADT apcie0 msi-address 0xfffff000, data 0 -> port MSI map entry 0 -> AIC vector msi-vector-offset
 * 0x720), the guest-facing IRQ path takes that AIC event and latches the SPI the guest asked for (an edge pulse in the vGIC model).
 *
 * Frame registers (GICv2m, ARM IHI 0048B / the SBSA GICv2m appendix): MSI_TYPER 0x008 = base SPI << 16 | SPI count, MSI_SETSPI_NS 0x040
 * (a write of an INTID in range raises it), MSI_IIDR 0xfcc. Everything else reads 0 and ignores writes. Pure: no MMIO, no globals. */
#ifndef WLAN_MSI_H
#define WLAN_MSI_H

#include "types.h"

#define WLAN_MSI_FRAME_SIZE 0x1000u
#define WLAN_MSI_TYPER      0x008u
#define WLAN_MSI_SETSPI     0x040u
#define WLAN_MSI_IIDR       0xfccu

struct wlan_msi_frame {
    u64 base;      /* the frame's IPA (4 KiB, unmapped in stage 2) */
    u32 spi_base;  /* first SPI INTID the frame owns */
    u32 spi_count; /* 1..1024 */
};

/* the 32-bit register at off (4-byte aligned) */
u32 wlan_msi_frame_read(const struct wlan_msi_frame *fr, u32 off);
/* a 32-bit write of val at off: the SPI INTID it raises, 0 when it raises nothing */
u32 wlan_msi_frame_write(const struct wlan_msi_frame *fr, u32 off, u32 val);
/* the guest's MSI programming (capability enable, address, data): the SPI INTID it names through this frame, 0 when disabled or when the
 * address is not the frame's SETSPI_NS or the data is outside the frame's SPIs */
u32 wlan_msi_route(const struct wlan_msi_frame *fr, bool enable, u64 addr, u32 data);
/* The firmware hand-over's report of the frame the MADT published (x3; OpenBootHandoff.h OPENBOOT_WLAN_FW_FRAME_TAG): WLAN_MSI_FRAME_TAG in bits 63..32,
 * SPI base in 31..16, SPI count in 15..0 (count 0: no frame published). WLAN_MSI_REP_OK when it is this frame, WLAN_MSI_REP_UNTAGGED when x3 has no tag
 * (a firmware that predates the report; nothing to compare), WLAN_MSI_REP_MISMATCH otherwise; *fw_base / *fw_count get the reported values (0 untagged). */
#define WLAN_MSI_FRAME_TAG 0x4D53494600000000ull
enum { WLAN_MSI_REP_OK, WLAN_MSI_REP_UNTAGGED, WLAN_MSI_REP_MISMATCH };
int wlan_msi_frame_report(const struct wlan_msi_frame *fr, u64 rep, u32 *fw_base, u32 *fw_count);
/* an AIC event word (die 31:24, type 23:16, number 15:0; aic_regs.h) is the hardware event of vector (die * irqs_per_die + number) */
bool wlan_msi_event_is(u32 event, u32 vector, u32 irqs_per_die);

/* ---- the per-vector path (WLAN_MSI_REAL) ----
 * The port's MSI vector offset table (port +0x3800, APCIECoreRCGen4Port::configMSIRange): the device's MSI data d selects entry d; a valid entry
 * (bit 31) names a pool index, and the AIC vector is ADT msi-vector-offset + pool index. A function gets a block of the port's pool (ADT
 * msi-vector-base / #msi-vectors of the bridge): its device data base is the block's first pool index, message n arrives as data pool + n and
 * raises AIC vector vec0 + pool + n. The guest's capability names a first SPI and a message count; device message n is the guest's message
 * n mod guest_count (a guest that enabled one message gets every device message on it). */
struct wlan_msi_fn {
    u32 pool;        /* first pool index of the function's block; a multiple of dev_count (MSI replaces the low data bits) */
    u32 dev_count;   /* messages the device has enabled: a power of two, 1..32 */
    u32 spi;         /* the guest's data = its first SPI; 0: route off */
    u32 guest_count; /* messages the guest enabled: a power of two, 1..dev_count */
};

/* the table word of pool index i */
static inline u32 wlan_msi_map_entry(u32 i)
{
    return 0x80000000u | (i & 0x1ffu);
}
/* whether the block is well formed and lies in a port pool of pool_count entries */
bool wlan_msi_fn_ok(const struct wlan_msi_fn *f, u32 pool_count);
/* the guest SPI of device message n, 0 when the route is off, n is outside the block or the SPI is outside the frame */
u32 wlan_msi_fn_spi(const struct wlan_msi_frame *fr, const struct wlan_msi_fn *f, u32 n);
/* an AIC event word -> the pool index of a hardware event of vectors vec0 .. vec0 + pool_count - 1, -1 for anything else */
int wlan_msi_event_pool(u32 event, u32 vec0, u32 pool_count, u32 irqs_per_die);
/* the guest's multi-message programming: the first SPI when every one of its 1 << mme messages is an SPI of the frame and the data is a
 * multiple of the count, else 0 */
u32 wlan_msi_route_n(const struct wlan_msi_frame *fr, bool enable, u64 addr, u32 data, u32 mme);

/* ---- the bring-up check of the per-vector path, with the port-interrupt delivery as the automatic fallback ----
 * A dropped INTR2AXI write leaves no trace (no error word, no cause), so the path is proven by its own traffic. The function starts on the port-interrupt
 * delivery (table entries cleared: every MSI is the port's cause 19, which also shows that the device sends). The first such MSI starts a trial: the entries
 * become valid, and the next MSI must arrive by its AIC vector. One vector event proves the path for good. A trial that sees none in WLAN_MSI_TRIAL_MS goes
 * back to the cleared entries and watches: an MSI by the cause within the next WLAN_MSI_TRIAL_MS says the device was sending all along, a strike; a later one
 * says it was only idle, no strike. Either starts the next trial; WLAN_MSI_STRIKES strikes end it: the port-interrupt delivery stays. Pure. */
#define WLAN_MSI_TRIAL_MS 5000u
#define WLAN_MSI_STRIKES 3u
enum { WLAN_MSI_T_OFF, WLAN_MSI_T_CAUSE, WLAN_MSI_T_TRIAL, WLAN_MSI_T_WATCH, WLAN_MSI_T_OK };
enum { WLAN_MSI_ACT_NONE, WLAN_MSI_ACT_VALID, WLAN_MSI_ACT_CLEARED }; /* what the caller does to the table entries */
struct wlan_msi_trial {
    u32 state, strikes, trials;
    u64 t0;
};
/* checks_ok: the register checks of the bring-up passed (the bypass stream's TCR reads 0); false = never tried */
void wlan_msi_trial_init(struct wlan_msi_trial *t, bool checks_ok);
int wlan_msi_trial_cause(struct wlan_msi_trial *t, u64 now_ms);  /* an MSI arrived as the port's cause */
int wlan_msi_trial_vector(struct wlan_msi_trial *t, u64 now_ms); /* an MSI arrived by an AIC vector of the pool */
int wlan_msi_trial_tick(struct wlan_msi_trial *t, u64 now_ms);
static inline bool wlan_msi_trial_valid(const struct wlan_msi_trial *t)
{
    return t->state == WLAN_MSI_T_TRIAL || t->state == WLAN_MSI_T_OK;
}

#endif
