/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_rc_el2.h: EL2 glue of TB_RC and of the page-0 trap of each TB root, apciec1 (port 2) and apciec2 (port 3) (TB_SVC_PWR=1). apciec0 (port 1) has none. */
#ifndef TBSVC_RC_EL2_H
#define TBSVC_RC_EL2_H

#include "tbsvc_rc.h"
#include "../el2_guest.h"
#include "../el2_stage2.h"
#include "../el2_vgic.h"

/* Pre-launch, after tbsvc_dart_el2_init and tbsvc_pwr_el2_init (prints allowed), per root: the gate and its parents from the PMGR records, page 0, i2a, the
 * MSI words of the shared frame, the root's block; registers TB_RC (one registration for the roots that passed) and arms the traps. Anything missing leaves
 * that root's TB_RC off and its page closed (every access refused); the other root is not affected. */
void tbsvc_rc_el2_init(void);
/* The launch, before the first guest entry (the caller flushes stage 2 afterwards), per armed root: page 0 of the root port, dart-apciec<n> reg[0] and the
 * piodma windows of apciec<n> leave the guest's stage 2, the doorbell table and the DART register page are proven unmapped, and only then does that port's
 * TB_DART accept INSTALL from the guest. 0, or -1 (no root armed, or a page of some root could not be unmapped or is still mapped: that root's INSTALL stays
 * refused, its trap stays armed, one console line). Never parks the launch. */
int tbsvc_rc_el2_isolate(struct el2_s2 *s);
/* True when the IPA lies in an armed page 0 of either root: the stage-2 hole classifier must leave it to the trap (an SEA there bugchecks the guest). */
bool tbsvc_p0_ipa(u64 ipa);
/* The page-0 trap: a data abort of the guest inside apciec1 or apciec2 reg[2] page 0 (each root has its own context, lock and counters). */
enum el2_vgic_abort_result tbsvc_p0_handle_dabort(struct el2_frame *f);

/* E4: one AIC event offered by the forwarder's reader (el2_usbpt_irq_take): true when it is a vector of a root's MSI block (the guest's SPI of the same number is
 * raised and the vector unmasked again; or, with the MSI side off, left masked and counted). False for every other event, with no side effect. */
bool tbsvc_rc_irq_event(u32 ev);

/* E4 counters of one port's root for the monitor (`tbsvc rc`): read-only copy; 0, or -1 when the port has no TB_RC. */
#define TBRC_MAX_SPIS 128u
struct tbsvc_rc_irqs {
	uint32_t armed, line0, spi0, n;
	uint64_t fwd, late;
	uint32_t by_spi[TBRC_MAX_SPIS];
};
int tbsvc_rc_el2_irqs(unsigned port, struct tbsvc_rc_irqs *o);

/* The guest is gone (park paths), per root that was used: MSI side cleared, TB_DART removed, the PCIe gate off, each bounded; a wait is allowed here. */
void tbsvc_rc_el2_park(void);

#endif
