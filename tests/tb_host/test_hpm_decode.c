/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: hpm_decode.c
/* Table tests for hpm_decode. Expected values are derived by hand from, not from the code. */
#include <stdio.h>
#include "hpm_decode.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

struct tcase { uint32_t raw; uint32_t old_n; uint32_t mask; int cio, gen, lt, spd, cgen, asym, orient; };

int main(void)
{
	/* 0x98800093: R0,R1,R4,R7,R23,R28,R31 set (hand decode). CIO via R23 (USB4), no R17 -> gen 3,
	 * N20 = R23 -> link training 2, R27:25 = 4 (bit 27), R29:28 = 1 -> cable gen 2, plugged+flipped -> 2.
	 * The row's "gen 2" is the cable generation (R29:28 = 1 -> 2). */
	/* 0x90000093: R23 clear, R16 clear -> no CIO; USB2 only, no DP/USB3. */
	/* 0x00010001: R16 TBT3 -> CIO, gen 2, lt 1. 0x00030001: R16&R17 -> legacy, gen 1. */
	static const struct tcase t[] = {
		/* raw          old  mask                              cio gen lt spd cgen asym orient */
		{ 0x98800093u, 0, HPM_TR_MASK(HPM_TR_USB2) | HPM_TR_MASK(HPM_TR_CIO), 1, 3, 2, 4, 2, 0, 2 },
		{ 0x90000093u, 0, HPM_TR_MASK(HPM_TR_USB2), 0, 2, 1, 0, 2, 0, 2 },
		{ 0x00010001u, 0, HPM_TR_MASK(HPM_TR_CIO), 1, 2, 1, 0, 1, 0, 1 },
		{ 0x00030001u, 0, HPM_TR_MASK(HPM_TR_CIO), 1, 1, 1, 0, 1, 0, 1 },
		{ 0x40010001u, 0, HPM_TR_MASK(HPM_TR_CIO), 1, 2, 1, 0, 1, 1, 1 },
		{ 0x00000000u, 0, 0, 0, 2, 1, 0, 1, 0, 0 },
		/* R17 without R16 gives no legacy adapter; USB3 sets N4 and N5; DP */
		{ 0x00020020u, 0, HPM_TR_MASK(HPM_TR_USB3) | HPM_TR_MASK(HPM_TR_USB2), 0, 2, 1, 0, 1, 0, 0 },
		{ 0x00000100u, 0, HPM_TR_MASK(HPM_TR_DP), 0, 2, 1, 0, 1, 0, 0 },
		/* cable speed filter: field 1 -> 0, 2 -> 2, 7 -> 0; gen field 2,3 -> 0 */
		{ 0x02010000u, 0, HPM_TR_MASK(HPM_TR_CIO), 1, 2, 1, 0, 1, 0, 0 },
		{ 0x04010000u, 0, HPM_TR_MASK(HPM_TR_CIO), 1, 2, 1, 2, 1, 0, 0 },
		{ 0x0E010000u, 0, HPM_TR_MASK(HPM_TR_CIO), 1, 2, 1, 0, 1, 0, 0 },
		{ 0x20010000u, 0, HPM_TR_MASK(HPM_TR_CIO), 1, 2, 1, 0, 0, 0, 0 },
		{ 0x30010000u, 0, HPM_TR_MASK(HPM_TR_CIO), 1, 2, 1, 0, 0, 0, 0 },
		/* R20 alone: CIO absent but link training mode 2 */
		{ 0x00100000u, 0, 0, 0, 2, 2, 0, 1, 0, 0 },
	};
	unsigned i;
	for (i = 0; i < sizeof t / sizeof t[0]; i++) {
		uint32_t n = hpm_data_status_normalise(t[i].raw, t[i].old_n);
		if (hpm_transport_mask(n) != t[i].mask || hpm_cio_present(n) != t[i].cio ||
		    hpm_cio_generation(n) != t[i].gen || hpm_cio_link_training_mode(n) != t[i].lt ||
		    hpm_cio_cable_speed(n) != t[i].spd || hpm_cio_cable_generation(n) != t[i].cgen ||
		    hpm_cio_asym_supported(n) != t[i].asym || hpm_plug_orientation(n) != t[i].orient) {
			printf("FAIL row %u raw=0x%08x n=0x%08x mask=%x cio=%d gen=%d lt=%d spd=%d cgen=%d asym=%d or=%d\n",
			       i, t[i].raw, n, hpm_transport_mask(n), hpm_cio_present(n), hpm_cio_generation(n),
			       hpm_cio_link_training_mode(n), hpm_cio_cable_speed(n), hpm_cio_cable_generation(n),
			       hpm_cio_asym_supported(n), hpm_plug_orientation(n));
			fails++;
		}
	}

	/* Truth table for generation: N17 ? 1 : N23 ? 3 : 2, all four combinations. */
	CHECK(hpm_cio_generation(0) == 2);
	CHECK(hpm_cio_generation(HPM_N_USB4) == 3);
	CHECK(hpm_cio_generation(HPM_N_LEGACY_TBT) == 1);
	CHECK(hpm_cio_generation(HPM_N_LEGACY_TBT | HPM_N_USB4) == 1);

	/* Transport order is USB3, USB2, DP, CIO. */
	CHECK(HPM_TR_USB3 == 0 && HPM_TR_USB2 == 1 && HPM_TR_DP == 2 && HPM_TR_CIO == 3);

	/* Whole-word spot checks of 0x98800093 (hand-derived N): N1:0=3, N4, N7, N16, N20, N23, N28, N27 */
	CHECK(hpm_data_status_normalise(0x98800093u, 0) ==
	      (0x3u | 0x10u | 0x80u | (1u << 16) | (1u << 20) | (1u << 23) | (1u << 27) | (1u << 28)));
	/* R31 is not carried; R0..R1 carried. */
	CHECK((hpm_data_status_normalise(0x80000000u, 0) & 0x80000000u) == 0);

	/* Stale bits: N9 kept when R8 clear, taken from R9 when R8 set; N13 sticky. */
	CHECK(hpm_data_status_normalise(0x0, HPM_N_DP_SINK) == HPM_N_DP_SINK);
	CHECK(hpm_data_status_normalise(0x100, HPM_N_DP_SINK) == HPM_N_DP);
	CHECK(hpm_data_status_normalise(0x300, 0) == (HPM_N_DP | HPM_N_DP_SINK));
	CHECK(hpm_data_status_normalise(0x0, HPM_N_HPD_IRQ) == HPM_N_HPD_IRQ);
	CHECK(hpm_data_status_normalise(0x4000, 0) == HPM_N_HPD_IRQ);
	CHECK(hpm_data_status_normalise(0x8000, 0) == HPM_N_HPD_LEVEL);
	/* Misc single bits. */
	CHECK(hpm_data_status_normalise(0x40000, 0) == HPM_N_OPTICAL);
	CHECK(hpm_data_status_normalise(0x80000, 0) == HPM_N_DP_OVERDRIVE);
	CHECK(hpm_data_status_normalise(0x400000, 0) == HPM_N_ACTIVE_CABLE);
	CHECK(hpm_data_status_normalise(0x4, 0) == 0); /* raw R2 unused by macOS */
	CHECK(((hpm_data_status_normalise(0x00000C00u, 0) >> HPM_N_DP_PIN_SHIFT) & 3) == 3);

	/* Status 0x1a: bit0 plug, bit1 (R & 0xe) != 8, bit2 R5, bit3 R6, 5:4 R10:9, bit6 R27. */
	CHECK(hpm_status_normalise(0x0) == HPM_S_NOT_RA);          /* (0 & 0xe) = 0 != 8 */
	CHECK(hpm_status_normalise(0x8) == 0);                     /* Ra only */
	CHECK(hpm_status_normalise(0x9) == HPM_S_PLUG);
	CHECK(hpm_status_normalise(0x20) == (HPM_S_NOT_RA | HPM_S_SOURCE));
	CHECK(hpm_status_normalise(0x48) == HPM_S_DFP);            /* R6, R3: (0x48&0xe)=8 -> Ra */
	CHECK(hpm_status_normalise(0x600) == (HPM_S_NOT_RA | (3u << 4)));
	CHECK(hpm_status_normalise(0x8000000) == (HPM_S_NOT_RA | HPM_S_R27));

	if (fails) { printf("hpm_decode: %d failure(s)\n", fails); return 1; }
	printf("hpm_decode ok\n");
	return 0;
}
