/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tb_acio_gates.h: macOS ACIO power-domain -> clock-gate mapping (behaviour facts only).
 *
 * Sources: observed behaviour of the reference system (macOS):
 *  - power-domain enable (domain, on): domain 0 -> index 1, 2 -> 2,
 *    3 -> 4, 1 -> no gate call (state byte only). PROVEN.
 *  - device power-state call (state, index): the second argument is an INDEX, not a bit mask; when the power-gates count > 3 it is remapped
 *    4 -> 0, other i -> i+1. PROVEN. The call indexes the node's CLOCK-gates array, not power-gates.
 *
 * Labels: the mapping is PROVEN for acio0/1/2 of the M5 ADT. Which PMGR record a gate id names is SoC data (see tb_pmgr_ps.h).
 * Pure C99, no globals, no MMIO, no waits.
 */
#ifndef TBCORE_ACIO_GATES_H
#define TBCORE_ACIO_GATES_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* NHI power domains handled by the power-domain enable (loop bound of the domain evaluation). */
#define ACIO_NDOMAINS 4u
#define ACIO_DOM_PCIE 0u /* ADT-named gate ATCn_CIO_PCIE; also applies pcie_adapter_regs_tunables + pcie_router_ap_fw */
#define ACIO_DOM_NOGATE 1u /* state byte only, no PMGR call */
#define ACIO_DOM_USB  2u /* ATCn_CIO_USB */
#define ACIO_DOM_AUSS 3u /* ATCn_CIO_AUSS */

/* macOS "d" index handed to setARMIODevicePowerState (before the remap). enableEmbeddedCPU uses 0, 1, 2, 4. */
#define ACIO_D_CIO  0u
#define ACIO_D_PCIE 1u
#define ACIO_D_USB  2u
#define ACIO_D_AUSS 4u

/* Domain -> d index, or -1 when the domain issues no gate call (domain 1) or is out of range. */
int acio_domain_to_d(unsigned domain);

/* d -> index into the clock-gates array, after the remap rule: with n_power_gates > 3, d == 4 -> 0, else d + 1;
 * otherwise d unchanged. Returns -1 if the result is >= n_clock_gates. */
int acio_d_to_clock_index(unsigned d, unsigned n_power_gates, unsigned n_clock_gates);

/* Convenience: ADT clock-gates array (host order u32 PMGR device ids) + power-gates count -> the gate id that
 * the power-domain enable / device power-state call reaches. TB_OK, or TB_ERR_INVAL (no gate / out of range). */
int acio_domain_gate_id(const uint32_t *clock_gates, unsigned n_clock_gates, unsigned n_power_gates,
                        unsigned domain, uint32_t *id);
int acio_d_gate_id(const uint32_t *clock_gates, unsigned n_clock_gates, unsigned n_power_gates,
                   unsigned d, uint32_t *id);

#ifdef __cplusplus
}
#endif
#endif
