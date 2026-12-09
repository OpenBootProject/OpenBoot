/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: hpm_decode.c cable_word.c
/* Table tests for cable_word. Expected words are hand-derived from the observed bit table of the reference system. */
#include <stdio.h>
#include "cable_word.h"
#include "hpm_decode.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

struct bc { struct cable_state s; uint32_t cfg, want; };

int main(void)
{
	/* fields: connected legacy lt gen speed orient active asym */
	static const struct bc t[] = {
		{ {0,1,1,1,3,2,1,1}, 0, 0 },                      /* unplug: 0 whatever else is set */
		{ {0,0,1,2,4,2,1,1}, 0xc0000000u, 0 },            /* unplug ignores cfg force bits */
		{ {1,0,1,3,0,1,0,0}, 0, 0x1 },                    /* bare plug, gen 3, normal orientation */
		{ {1,0,1,2,3,1,0,0}, 0, 0x411 },                  /* speed 3: 1|0x10, gen 2: 0x400 */
		{ {1,0,2,3,4,1,0,0}, 0, 0x801 },                  /* speed 4 (Gen4): 1|0x800 */
		{ {1,0,2,3,4,1,0,1}, 0, 0x1801 },                 /* + asym 0x1000 */
		{ {1,0,2,3,0,2,0,0}, 0, 0x3 },                    /* reverse: bit 1 */
		{ {1,0,1,3,0,1,1,0}, 0, 0xd },                    /* active, lt==1: 1|4|8 */
		{ {1,0,2,3,0,1,1,0}, 0, 0x5 },                    /* active, lt==2: 1|4 only */
		{ {1,0,1,3,0,1,0,0}, 0, 0x1 },                    /* lt==1 without active: no bit 2/3 */
		{ {1,1,1,3,0,1,0,0}, 0, 0x201 },                  /* legacy: bit 9 */
		{ {1,1,1,1,0,1,0,0}, 0, 0x601 },                  /* legacy gen 1: 0x200|0x400 */
		{ {1,0,1,3,0,1,0,0}, 0x40000000u, 0x801 },        /* cfg bit 30 -> word bit 11 */
		{ {1,0,1,3,0,1,0,0}, 0x80000000u, 0x1001 },       /* cfg bit 31 -> word bit 12 */
		{ {1,0,1,3,0,1,0,0}, 0xc0000000u, 0x1801 },
		{ {1,0,1,3,4,1,0,0}, 0x80000000u, 0x1801 },      /* force OR-ed over speed 4 */
		{ {1,1,1,2,3,2,1,1}, 0, 0x1000 | 0x400 | 0x200 | 0xc | 0x2 | 0x10 | 0x1 },
	};
	unsigned i;
	for (i = 0; i < sizeof t / sizeof t[0]; i++) {
		uint32_t w = cable_word_build(&t[i].s, t[i].cfg);
		if (w != t[i].want) { printf("case %u: got 0x%x want 0x%x\n", i, w, t[i].want); fails++; }
	}

	/* From HPM normalised words (hand decode, see test_hpm_decode.c comments). */
	{
		struct cable_state s;
		uint32_t n;
		/* 0x98800093: R0,R1 -> connected+flipped; R23 -> CIO, gen 3, lt 2; R27:25 = 4; R29:28 = 1; no R22, no R30.
		 * word = 1 | 0x2 (orient 2) | 0x800 (speed 4) = 0x803; gen 3 -> no bit 10; lt 2, not active. */
		n = hpm_data_status_normalise(0x98800093u, 0);
		cable_state_from_hpm(&s, n);
		CHECK(cable_word_build(&s, 0) == 0x803u);
		/* 0x40010001: R16 + R30 asym, plug, not flipped, gen 2, speed 0: 1 | 0x400 | 0x1000 */
		n = hpm_data_status_normalise(0x40010001u, 0);
		cable_state_from_hpm(&s, n);
		CHECK(cable_word_build(&s, 0) == 0x1401u);
		/* 0x00030001: legacy TBT, gen 1: 1 | 0x200 | 0x400 */
		n = hpm_data_status_normalise(0x00030001u, 0);
		cable_state_from_hpm(&s, n);
		CHECK(cable_word_build(&s, 0) == 0x601u);
		/* unplug: raw 0 -> not connected -> 0 */
		n = hpm_data_status_normalise(0, n);
		cable_state_from_hpm(&s, n);
		CHECK(cable_word_build(&s, 0) == 0u);
		/* USB2-only plug (no CIO): not a CIO cable, word 0 */
		n = hpm_data_status_normalise(0x90000093u, 0);
		cable_state_from_hpm(&s, n);
		CHECK(cable_word_build(&s, 0) == 0u);
	}

	/* write decision: cfg bit 12 skips; equal read-back skips; otherwise write */
	CHECK(cable_word_plan(0x801, CW_CFG_SKIP_WRITE, 1, 0) == CW_ACT_SKIP_CFG);
	CHECK(cable_word_plan(0x801, CW_CFG_SKIP_WRITE, 1, 0x801) == CW_ACT_SKIP_CFG);
	CHECK(cable_word_plan(0x801, 0, 1, 0x801) == CW_ACT_SKIP_SAME);
	CHECK(cable_word_plan(0x801, 0, 1, 0x1) == CW_ACT_WRITE);
	CHECK(cable_word_plan(0, 0, 1, 0x801) == CW_ACT_WRITE); /* unplug zero is written when it differs */
	CHECK(cable_word_plan(0, 0, 1, 0) == CW_ACT_SKIP_SAME);
	CHECK(cable_word_plan(0x1, 0, 0, 0x1) == CW_ACT_WRITE); /* no valid read-back: write */
	CHECK(cable_word_plan(0x1, 0x40000000u, 1, 0x1) == CW_ACT_SKIP_SAME); /* force bits alone do not skip */

	if (fails) return 1;
	printf("cable_word ok\n");
	return 0;
}
