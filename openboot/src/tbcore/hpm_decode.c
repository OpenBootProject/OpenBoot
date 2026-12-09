/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* hpm_decode.c: see hpm_decode.h. */
#include "hpm_decode.h"

#define BIT(x) (1u << (x))
#define FIELD(v, shift, w) (((v) >> (shift)) & ((1u << (w)) - 1u))

uint32_t hpm_data_status_normalise(uint32_t r, uint32_t old_n)
{
	uint32_t n = 0;

	n |= r & 3u;                                   /* N1:0 = R1:0 */
	if (r & (HPM_R_USB2 | HPM_R_USB3)) n |= HPM_N_USB2; /* N4 = R4 | R5 */
	if (r & HPM_R_USB3) n |= HPM_N_USB3;           /* N5 = R5 */
	n |= r & 0xC0u;                                /* N7:6 = R7:6 */
	n |= r & HPM_R_DP;                             /* N8 = R8 */
	if (r & HPM_R_DP)                              /* N9 = R9 if R8, else unchanged (stale) [rev] */
		n |= r & HPM_R_DP_SINK;
	else
		n |= old_n & HPM_N_DP_SINK;
	n |= r & 0xC00u;                               /* N11:10 = R11:10 DP pin assignment */
	if ((old_n & HPM_N_HPD_IRQ) || (r & HPM_R_HPD_IRQ)) /* N13 = old N13 | R14 (sticky) */
		n |= HPM_N_HPD_IRQ;
	n |= r & HPM_R_HPD_LEVEL;                      /* N15 = R15 */
	if (r & (HPM_R_TBT | HPM_R_USB4)) n |= HPM_N_CIO;          /* N16 = R16 | R23 */
	if ((r & HPM_R_TBT) && (r & HPM_R_TBT_LEGACY)) n |= HPM_N_LEGACY_TBT; /* N17 = R16 & R17 */
	n |= r & HPM_R_OPTICAL;                        /* N18 = R18 */
	n |= r & HPM_R_DP_OVERDRIVE;                   /* N19 = R19 */
	if (r & (HPM_R_LINK_TRAIN | HPM_R_USB4)) n |= HPM_N_LINK_TRAIN; /* N20 = R20 | R23 */
	n |= r & HPM_R_ACTIVE_CABLE;                   /* N22 = R22 */
	n |= r & HPM_R_USB4;                           /* N23 = R23 */
	n |= r & 0x3E000000u;                          /* N27:25 = R27:25, N29:28 = R29:28 */
	n |= r & HPM_R_ASYM;                           /* N30 = R30 */
	return n;
}

int hpm_cio_present(uint32_t n) { return (n & (HPM_N_CIO | HPM_N_LEGACY_TBT)) != 0; }

uint32_t hpm_transport_mask(uint32_t n)
{
	uint32_t m = 0;
	if (n & HPM_N_USB3) m |= HPM_TR_MASK(HPM_TR_USB3);
	if (n & HPM_N_USB2) m |= HPM_TR_MASK(HPM_TR_USB2);
	if (n & HPM_N_DP) m |= HPM_TR_MASK(HPM_TR_DP);
	if (hpm_cio_present(n)) m |= HPM_TR_MASK(HPM_TR_CIO);
	return m;
}

int hpm_cio_generation(uint32_t n)
{
	return (n & HPM_N_LEGACY_TBT) ? 1 : (n & HPM_N_USB4) ? 3 : 2;
}

int hpm_cio_link_training_mode(uint32_t n) { return (n & HPM_N_LINK_TRAIN) ? 2 : 1; }

int hpm_cio_cable_speed(uint32_t n)
{
	uint32_t s = FIELD(n, HPM_N_CABLE_SPD_SHIFT, 3);
	return (s >= 2 && s <= 4) ? (int)s : 0;
}

int hpm_cio_cable_generation(uint32_t n)
{
	uint32_t g = FIELD(n, HPM_N_CABLE_GEN_SHIFT, 2);
	return g == 0 ? 1 : g == 1 ? 2 : 0;
}

int hpm_cio_asym_supported(uint32_t n) { return (n & HPM_N_ASYM) != 0; }

int hpm_plug_orientation(uint32_t n)
{
	if (!(n & HPM_N_CONNECTED)) return 0;
	return (n & HPM_N_FLIPPED) ? 2 : 1;
}

uint32_t hpm_status_normalise(uint32_t r)
{
	uint32_t s = 0;
	if (r & BIT(0)) s |= HPM_S_PLUG;
	if ((r & 0xEu) != 8u) s |= HPM_S_NOT_RA;
	if (r & BIT(5)) s |= HPM_S_SOURCE;
	if (r & BIT(6)) s |= HPM_S_DFP;
	s |= FIELD(r, 9, 2) << HPM_S_R10R9_SHIFT;
	if (r & BIT(27)) s |= HPM_S_R27;
	return s;
}
