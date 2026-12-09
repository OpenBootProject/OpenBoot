/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_irq_el2.h: EL2 glue of the Thunderbolt interrupt plan (TB_SVC_PWR=1 only; EVENTS-PORTS plan A.3).
 * tbsvc_irq_el2_init (pre-launch, prints) builds the plan from the ADT, compares it with the type-23 record of the handoff and, when they agree,
 * adds one level row per forwarded line to the USBPT forwarder table (el2_usbpt_add_level_row, owner USBPT_OWN_TB): the proven level contract
 * (usbpt_irq.h) carries them, every row stays AIC-masked until the guest enables its SPI.
 * Runtime rules on top of that contract (the vGIC hooks in el2_vgic.c and the take in el2_usbpt_fwd.c call these; all quiet: no print, no wait):
 *   - ACIO gate: a port's rows are unmasked only while TB_PWR reports its ACIO domain on (tbsvc_pwr.c calls tbsvc_irq_el2_gate); ACIO off and park
 *     mask them first and lower their lines; a guest enable while the domain is off is remembered and applied when it comes on.
 *   - storm guard: a row with more than TBSVC_IRQ_STORM events inside one window of TBSVC_IRQ_STORM_WIN_US (CNTPCT, tbirq_rate) stays masked
 *     (flagged `S` in `tbsvc irq`, counted in storms). The flag clears when the guest enables the row's SPI again after a disable (a driver's
 *     interrupt disconnect / connect, a device disable / enable) or when the port's ACIO domain comes on again; then the row is unmasked as usual.
 */
#ifndef TBSVC_IRQ_EL2_H
#define TBSVC_IRQ_EL2_H

#include <stdint.h>
#include "tbsvc_irq.h"

#define TBSVC_IRQ_STORM 10000u          /* events of one row per window: 100000 per second, far above a working NHI line */
#define TBSVC_IRQ_STORM_WIN_US 100000u  /* the window (100 ms) */

struct tbsvc_irq_row_stat {
	uint32_t vector, intid, ev;
	uint8_t want, stormed;
};
struct tbsvc_irq_stats {
	uint8_t ok;      /* rows added (plan == record) */
	uint8_t refused; /* 1: no record, 2: the record differs, 3: a row could not be added */
	uint8_t live[TBIRQ_NPORTS + 1];
	uint32_t base[TBIRQ_NPORTS + 1], hpm_intid[TBIRQ_NPORTS + 1], dp_intid[TBIRQ_NPORTS + 1], flags[TBIRQ_NPORTS + 1];
	uint32_t nrows, gate_on, gate_off, refused_unmask, storms, storm_clears;
	struct tbsvc_irq_row_stat row[TBIRQ_MAX_ROWS];
};

/* Pre-launch, after the handoff is built (handoff = the built image). */
void tbsvc_irq_el2_init(const void *handoff);
/* The HPM event INTID of `port` when the record says HPM_EV, else 0. */
uint32_t tbsvc_irq_el2_hpm_intid(unsigned port);
/* The DP event INTID (base + 40) of `port` when the record says DP_EV and plan and record agree (OB_DCPX images), else 0. */
uint32_t tbsvc_irq_el2_dp_intid(unsigned port);
/* TB_PWR: the port's ACIO domain is on (1) or about to go off / off (0). */
void tbsvc_irq_el2_gate(unsigned port, int on);
/* Guest gone: every row masked, every line low. */
void tbsvc_irq_el2_park(void);
/* the vGIC hooks (under the vGIC lock): the guest enabled / disabled a TB row's SPI; may the vector be unmasked now (enable and EOI) */
void tbsvc_irq_el2_want(uint32_t intid, int enable);
int tbsvc_irq_el2_may_unmask(uint32_t intid);
/* the take: one AIC event of a TB row */
void tbsvc_irq_el2_note(uint32_t intid);
/* for the monitor (`tbsvc irq`): a copy, no lock */
void tbsvc_irq_el2_stats(struct tbsvc_irq_stats *out);

#endif
