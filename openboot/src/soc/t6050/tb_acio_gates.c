/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tb_acio_gates.c: see tb_acio_gates.h. Facts only; no code copied. */
#include "tb_acio_gates.h"
#include "../../tbcore/tbcore_ops.h"

int acio_domain_to_d(unsigned domain)
{
	switch (domain) { /* power-domain enable: w2 = 1 / 2 / 4 for domain 0 / 2 / 3 */
	case ACIO_DOM_PCIE: return (int)ACIO_D_PCIE;
	case ACIO_DOM_USB:  return (int)ACIO_D_USB;
	case ACIO_DOM_AUSS: return (int)ACIO_D_AUSS;
	default: return -1; /* domain 1 and anything >= 4: no setARMIODevicePowerState call */
	}
}

int acio_d_to_clock_index(unsigned d, unsigned n_power_gates, unsigned n_clock_gates)
{
	unsigned idx = d;
	if (n_power_gates > 3u) /* setARMIODevicePowerState ..ab68: csinc / csel (hi) */
		idx = (d == 4u) ? 0u : d + 1u;
	return idx < n_clock_gates ? (int)idx : -1;
}

int acio_d_gate_id(const uint32_t *clock_gates, unsigned n_clock_gates, unsigned n_power_gates,
                   unsigned d, uint32_t *id)
{
	int i;
	if (!clock_gates || !id)
		return TB_ERR_INVAL;
	i = acio_d_to_clock_index(d, n_power_gates, n_clock_gates);
	if (i < 0)
		return TB_ERR_INVAL;
	*id = clock_gates[i];
	return TB_OK;
}

int acio_domain_gate_id(const uint32_t *clock_gates, unsigned n_clock_gates, unsigned n_power_gates,
                        unsigned domain, uint32_t *id)
{
	int d = acio_domain_to_d(domain);
	if (d < 0)
		return TB_ERR_INVAL;
	return acio_d_gate_id(clock_gates, n_clock_gates, n_power_gates, (unsigned)d, id);
}
