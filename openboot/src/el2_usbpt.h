/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* USBPT=1: the EL2 glue of the USB passthrough (design 6). The static identity DART table of SID 1 of dart-usb1/2 (shim S2), its install, the
 * stage-2 holes over it, the forwarder row of each passed port (shim S3, el2_usbpt_tbl) and the handoff fields. EL2 reads and writes no USB register
 * here: the only MMIO is the DART registers of the port: SID 1 of reg[1] (TCR 0x1004, TTBR 0x1404, ENABLE_STREAMS 0xc00, TLB command 0x80) and streams 0 and 1
 * of reg[0] (the same registers by sid). Everything that prints runs before the jump. */

#ifndef EL2_USBPT_H
#define EL2_USBPT_H

#include "dbg/dbg_config.h"
#include "edk2_handoff.h"
#include "el2_stage2.h"
#include "usbpt_dart.h"
#include "usbpt_holes.h"
#include "usbpt_irq.h"
#include "types.h"

#define USBPT_MAX_PORTS 8u
#define USBPT_XHCI_IRQ_IDX 0u /* the ADT "interrupts" entry of usb-drd<N> that is xHCI interrupter 0 (Gate P1 run 3: 1483 on drd2) */
#define USBPT_DART_FLUSH_US 2000000u

#ifndef USBPT_HID_IDX
#define USBPT_HID_IDX 0u /* 0 PNP0D10, 1 PNP0D15 (Makefile USBPT_HID) */
#endif
#ifndef USBPT_CCA_VAL
#define USBPT_CCA_VAL 0u
#endif

#define EL2_USBPT_VCPUS 32 /* fwd_vcpu rows: one per possible vCPU (MAX_CPUS); 16 dropped the 17th vCPU of an INPUT_SVC=tick guest */

/* Counters the monitor reads (the debug core reads it through the mailbox); fwd/fwd_vcpu/foreign are written by the forwarder, eoi and enabled by
 * the vGIC hooks (el2_vgic.c), dart_touch by the stage-2 hole handler. */
struct el2_usbpt_stat {
    u32 fwd[8], eoi[8], fwd_vcpu[EL2_USBPT_VCPUS];
    u32 foreign, dart_touch, enabled /* bit N: the guest unmasked port N's SPI */, holes, ranges;
    u32 vcpus; /* guest vCPUs that exist: not kept by EL2, `monitor usbpt` fills it from the mailbox in its copy */
    u64 base[8];
    u32 intid[8], vec[8], hid, cca, l2_pages;
    u64 l1_pa;
    u64 dart[8][2]; /* dart-usb<N> reg[0], reg[1]: `monitor usbpt dart` reads them (the guest never maps them) */
    u32 kick[8], kick_cancel[8]; /* USBPT_PHY_KICK (el2_usbpt_kick.c): PHY replays done, requests dropped after the settle time (a device was back) */
    /* AGX_EXT, per GPU forwarder row (index = row in el2_agx_tbl, `monitor el2vgic` prints them): events taken at EL2 (el2_agx_event), SPI line raised (el2_vgic_spi_line_now),
     * the guest's EOI seen in the fold, AIC MaskClr issued by that EOI, guest ISENABLER / ICENABLER on the row's SPI (hw_mask) */
    u32 agx_take[8], agx_inj[8], agx_eoi[8], agx_unmask[8], agx_en[8], agx_dis[8];
};
extern struct el2_usbpt_stat el2_usbpt_stat;
extern struct usbpt_irq_table el2_usbpt_tbl;
/* A level row of the same forwarder for a passed device that is not a USB port (the native ANS completion line, el2_ans_native.c): the AIC vector raises the
 * guest SPI, the guest's EOI lowers the line and unmasks the vector, exactly as for a port. Before the launch. Its counters are those of port
 * USBPT_PORT_OTHER, which is no USB port and has no PHY kick. 0, or -1 (table full, or the vector or INTID is another row's). */
int el2_usbpt_add_level_row(u32 vector, u32 intid, u8 owner);
/* A guest data access to a hole in a USB DART page (the stage-2 hole handler, any vCPU) */
static inline void usbpt_dart_touch(void)
{
    __atomic_fetch_add(&el2_usbpt_stat.dart_touch, 1, __ATOMIC_RELAXED);
}

/* uefi_prepare, EL1 mode with the debug handoff: the table's memory (2 MiB aligned, a multiple of 2 MiB, from the plan of the whole window with no holes),
 * outside the window, kept for the re-prepare of a dropped port. Sets the candidate ports. */
int el2_usbpt_reserve(u64 win_base, u64 win_size);
/* hand_over_usb_ports, once before the first install: the table over the window minus the owned holes. Nonzero: no port can be passed (the set is cleared). */
int el2_usbpt_build(u64 win_base, u64 win_size);
/* One port, after usb_raw_prepare_for_uefi: SID 1 TTBR, TCR, ENABLE_STREAMS, flush, read-back, the forwarder row. Nonzero: the port is dropped from the set
 * (the DART registers it touched are put back). */
int el2_usbpt_install(u32 drd);
/* The ports that are candidates before the installs and passed after them (bit N = port N). */
u32 el2_usbpt_ports(void);
/* A port the raw host could not quiesce is not a candidate any more. */
void el2_usbpt_drop(u32 drd);
/* The launch, after the stage-2 unmap of the DART and table pages: every table and DART page unmapped, every owned range and stage-2 hidden range
 * not DART-mapped. 0 or -EL2_OVERLAP (one console line names the range). The guest has not run. */
int el2_usbpt_launch_check(struct el2_s2 *s);
/* The table's 2 MiB blocks leave the guest's stage 2; false when stage 2 cannot. The caller flushes. */
bool el2_usbpt_unmap_table(struct el2_s2 *s);
bool el2_usbpt_is_dart_ipa(u64 ipa);
bool el2_usbpt_table_range(u64 *base, u64 *size);
/* The identity table is built (el2_usbpt_build ran and was not refused): its L0 page and the bytes in use. TB_DART binds its streams to this table. */
bool el2_usbpt_table_built(u64 *pa, u64 *used);
void el2_usbpt_fill_layout(EDK2_HANDOFF_LAYOUT *layout);
void el2_usbpt_report(void);
/* el2_usbpt_fwd.c: el2_guest_irq's first step. True when the event was a forwarder row's and is now a raised vGIC line; false (nothing read when no
 * table is installed) for everything else. Prints nothing. */
bool el2_usbpt_irq_take(void);

#endif
