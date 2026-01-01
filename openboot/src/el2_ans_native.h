/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* ANS_NATIVE=1: the guest drives the real ANS (design: specs/2026-11-17-ans-native-design). EL2's part, all of it before the launch except the info page:
 *   - S1 (nvme_s1.c) brings the controller up as always, reads Identify and audits the GPT;
 *   - el2_ans_native_prepare builds the read-only info page (include/ans_native.h): geometry, the write window the boot-time audit accepted, the
 *     coprocessor's addresses;
 *   - el2_ans_native_release gives the controller up in the QUIESCE form (queues deleted, CC.EN 0, RTKit to QUIESCED; hardware runs ans-m0b-1), after
 *     which EL2 makes no access to the ANS, the SART or the ASC for the rest of the boot: no tick drain, no poll, no shutdown;
 *   - el2_ans_native_handle_dabort answers the guest's reads of the info page (above DRAM: stage 2 has no mapping there). Writes are counted, never taken.
 * The ANS and SART pages stay in the guest's stage 2 (they are unmapped only by NVME_MED). Exit path of what EL2 holds: nothing is held; the info page is
 * 4 KiB of EL2 data. */
#ifndef EL2_ANS_NATIVE_H
#define EL2_ANS_NATIVE_H

#include "el2_guest.h"
#include "el2_vgic.h"
#include "types.h"

#define EL2_ANS_NATIVE_CCA 1u /* nvme-coh: snoop=1 (G2b run 2, ans-m0b-1) */
/* The guest SPI of the node's interrupt resource (usbpt_irq.h INTID map: 98 was free). The AIC-to-vGIC forwarder raises it for the completion line (AIC 2338;
 * the forwarder is built by USBPT and by ANS_NATIVE alike) and the info page says ANSN_F_IRQ; when the ADT names no such line nothing raises it and the driver
 * polls (the resource is still there so that Storport connects an interrupt object, which its interrupt lock belongs to). */
#define EL2_ANS_NATIVE_INTID 98u

/* After S1 is up. False (and the page keeps magic 0, which every driver refuses) when S1 is not up or the ADT does not name the registers. Prints the
 * "ans-native:" lines. */
bool el2_ans_native_prepare(void);
/* The last EL2 access to the controller of this boot. True when the release took (or when there was nothing to release); idempotent. */
bool el2_ans_native_release(void);
bool el2_ans_native_ready(void); /* prepare built a page a driver accepts */
/* The GPT audit of the last prepare: true when it accepted the layout (a no-write build's "ok (not enabled)" counts), else false with the reason (the
 * first failed rule, "s1 not up", "released", "not prepared"). What an internal-disk start is allowed on. */
bool el2_ans_native_window_ok(const char **reason);
enum el2_vgic_abort_result el2_ans_native_handle_dabort(struct el2_frame *f);
void el2_ans_native_status(char *out, u32 max); /* one line for `monitor nvme` */

#endif
