/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* USBPT=1: the take half of the AIC-to-vGIC forwarder (shim S3, EL2-held, no removing task: later plan, Windows-side driver/HAL work); el2_usbpt.c holds
 * the rest of the glue. Split from it so the host test links this one function without the ADT, the heap or stage 2.
 * Quiet by construction: it prints, allocates, waits and takes no lock of its own (check_usbpt_quiet.sh); the only lock is the vGIC lock inside
 * el2_vgic_spi_line_now. The AIC writes here are MaskSet of a table row's own vector, never a USB register, never a route. */

#include "dbg/dbg_config.h"
#ifdef WLAN_BOOT
#include "wlan_boot.h"
#endif
#include "el2_usbpt.h"
#include "el2_usbpt_kick.h"
#ifdef AGX_EXT
#include "el2_agx_fwd.h"
#endif
#ifdef AGX_GUEST
#include "agx_guest.h"
#endif
#include "aic.h"
#include "el2_vcpu.h"
#include "el2_vgic.h"
#include "dcp_zc.h" /* DCPF_IRQ_PATH (OB_DCP_FLIP_FAST): the DCP mailbox line, consumed by EL2 */
#ifdef DCPF_IRQ_PATH
#include "dcp_flip.h"
#endif
#ifdef OB_DCPX_IRQ
#include "dcpx/dcpx_el2.h"
#endif
#if defined(TB_SVC_PWR)
#include "tbsvc/tbsvc_rc_el2.h"
#include "tbsvc/tbsvc_hpm_el2.h"
#include "tbsvc/tbsvc_irq_el2.h"
#endif

#ifdef DBG_HOST
struct el2_vcpu *el2_this_vcpu(void); /* the host test's fake: the real one is a static inline over TPIDR_EL2 */
#endif

/* The physical IRQ of a guest core (el2_guest_irq, first thing). With no table installed nothing is read (a build without passed ports runs
 * today's path). Otherwise the AIC event is read once: that read acks the event AND, measured at Gate P1 run 3 (UP3, automask 1), masks its
 * vector. A row of the table: MaskSet only when the table says the AIC did not mask (automask 0), then the SPI line goes high in the vGIC model and the
 * doorbell reaches the owed vCPU even if it runs guest code; the guest's EOI lowers the line and unmasks (usbpt_fold_eoi). True: the event
 * was taken, the caller returns and the IRQ streak is not extended. Any other event: counted in foreign, left masked, false (the unchanged path
 * runs); no event at all (a maintenance IRQ): false and not counted. */
#ifdef DCPF_IRQ_PATH
/* the display flip service's DCP mailbox line (dcp_zc.h): its poll ran; a finished swap is one edge on DCPF_INTID */
static bool dcpf_take(u32 ev)
{
    bool raise;

    if (!dcp_flip_irq_event(ev, &raise))
        return false;
    if (raise)
        el2_vgic_spi_pulse_now(DCPF_INTID);
    return true;
}
#endif

#ifdef OB_DCPX_IRQ
/* the mailbox line of an external display's DCP, consumed by EL2 (dcpx_el2.h) */
static bool dcpx_take(u32 ev)
{
    u32 ports;

    if (!dcpx_el2_irq_event(ev, &ports))
        return false;
    el2_dcpx_raise(ports);
    return true;
}
#endif

bool el2_usbpt_irq_take(void)
{
    const struct usbpt_irq_row *row;
    u32 ev, act, idx;

    if (!el2_usbpt_tbl.n || !aic) {
#if defined(WLAN_BOOT) && defined(AGX_GUEST)
        /* no passed USB port, and two consumers of the AIC event word: the Bluetooth function's MSI (WLAN_BOOT) and the GPU rows (AGX_GUEST, gap 3 of task H).
         * The event is read ONCE here (the read acks it and masks its vector) and offered to both; a read that nobody armed is never made. */
        {
            bool gpu = aic && el2_agx_tbl.n && agx_guest_usb_empty_offers_gpu(true);

#ifdef DCPF_IRQ_PATH
            bool dcp = dcp_flip_irq_armed();
#else
            bool dcp = false;
#endif
#ifdef OB_DCPX_IRQ
            dcp = dcp || dcpx_el2_irq_armed();
#endif

            if (aic && (gpu || wlan_boot_irq_armed() || dcp)) {
                u32 e = aic_ack();

                if (!e)
                    return false;
#ifdef DCPF_IRQ_PATH
                if (dcpf_take(e))
                    return true;
#endif
#ifdef OB_DCPX_IRQ
                if (dcpx_take(e))
                    return true;
#endif
                return wlan_boot_irq_event(e) || (gpu && el2_agx_event(e));
            }
            return false;
        }
#elif defined(WLAN_BOOT)
        return wlan_boot_irq_take(); /* no passed USB port: the Bluetooth function's MSI is the only AIC event of the guest */
#elif defined(AGX_GUEST)
        /* gap 3 (task H): no passed USB port must not leave the GPU rows unoffered. The GPU take reads the AIC event once itself and returns
         * false with no read when no GPU table is installed, so one event is still read at most once; agx_guest_take_plan is the host-tested table. */
        if (aic && agx_guest_usb_empty_offers_gpu(true))
            return el2_agx_irq_take();
        return false;
#else
        return false;
#endif
    }
    ev = aic_ack();
    if (!ev)
        return false;
    if (usbpt_event_classify(&el2_usbpt_tbl, ev, aic->max_irq, &row) != USBPT_EV_ROW) {
#if defined(TB_SVC_PWR)
        /* the MSI blocks of the TB roots (TB_RC, E4; apciec1 and apciec2): AIC 0x720 + a root's line -> the guest's SPI of the shared frame */
        if (tbsvc_rc_irq_event(ev))
            return true;
        /* the SPMI controller line of a TB port's HPM (EVENTS-PORTS A.4): MMIO status reads only, the line stays masked until TB_HPM_ACK SERVICE */
        if (tbsvc_hpm_irq_event(ev))
            return true;
#endif
#ifdef OB_DCPX_IRQ
        if (dcpx_take(ev))
            return true;
#endif
#if defined(WLAN_BOOT) || defined(AGX_EXT)
        /* This read is the one AIC reader of a USBPT build, and it masked the vector. The event is offered to the passed Bluetooth function's MSI (WLAN_BOOT; apcie0
         * capture, AIC 0x720: no row of the USB table) and to the GPU rows (AGX_EXT; the AIC 450 drain row is not installed) before it is counted foreign. */
        if (
#ifdef WLAN_BOOT
            wlan_boot_irq_event(ev)
#else
            false
#endif
#ifdef AGX_EXT
            || el2_agx_event(ev)
#endif
#ifdef DCPF_IRQ_PATH
            || dcpf_take(ev)
#endif
            )
            return true;
#endif
        __atomic_fetch_add(&el2_usbpt_stat.foreign, 1, __ATOMIC_RELAXED);
        return false;
    }
    act = usbpt_take_actions(&el2_usbpt_tbl, row);
    if (act & USBPT_ACT_MASK_SET)
        aic_mask_irq(row->vector);
    el2_vgic_spi_line_now(row->intid, true);
#if defined(TB_SVC_PWR)
    if (row->owner == USBPT_OWN_TB)
        tbsvc_irq_el2_note(row->intid); /* per-row count and the storm flag (an atomic, no print) */
#endif
    if (row->port < 8u)
        __atomic_fetch_add(&el2_usbpt_stat.fwd[row->port], 1, __ATOMIC_RELAXED);
    el2_usbpt_kick_note(row->port); /* USBPT_PHY_KICK: two PORTSC reads and an atomic request; nothing is written here */
    idx = el2_this_vcpu()->idx;
    if (idx < EL2_USBPT_VCPUS)
        __atomic_fetch_add(&el2_usbpt_stat.fwd_vcpu[idx], 1, __ATOMIC_RELAXED);
    return true;
}
