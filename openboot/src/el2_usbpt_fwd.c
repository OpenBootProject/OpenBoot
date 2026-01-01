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

#ifdef DBG_HOST
struct el2_vcpu *el2_this_vcpu(void); /* the host test's fake: the real one is a static inline over TPIDR_EL2 */
#endif

/* The physical IRQ of a guest core (el2_guest_irq, first thing). With no table installed nothing is read (a build without passed ports runs
 * today's path). Otherwise the AIC event is read once: that read acks the event AND, measured at Gate P1 run 3 (UP3, automask 1), masks its
 * vector. A row of the table: MaskSet only when the table says the AIC did not mask (automask 0), then the SPI line goes high in the vGIC model and the
 * doorbell reaches the owed vCPU even if it runs guest code; the guest's EOI lowers the line and unmasks (usbpt_fold_eoi). True: the event
 * was taken, the caller returns and the IRQ streak is not extended. Any other event: counted in foreign, left masked, false (the unchanged path
 * runs); no event at all (a maintenance IRQ): false and not counted. */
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

            if (aic && (gpu || wlan_boot_irq_armed())) {
                u32 e = aic_ack();

                if (!e)
                    return false;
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
    if (row->port < 8u)
        __atomic_fetch_add(&el2_usbpt_stat.fwd[row->port], 1, __ATOMIC_RELAXED);
    el2_usbpt_kick_note(row->port); /* USBPT_PHY_KICK: two PORTSC reads and an atomic request; nothing is written here */
    idx = el2_this_vcpu()->idx;
    if (idx < EL2_USBPT_VCPUS)
        __atomic_fetch_add(&el2_usbpt_stat.fwd_vcpu[idx], 1, __ATOMIC_RELAXED);
    return true;
}
