/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES:
/* tb_ps_word host test: the pure PS word step (tb_ps_word.h) that set_ps_word (tb_pmgr_ps.c) and the EL2 settle engine share.
 * Expected words are typed by hand from the rule in tb_pmgr_ps.h (KEEP 0xfffffcf0, bits 8/9 OR-ed for want < f, bit-28 first
 * write v & 0xeffffcff, step 5 clears bit 30 then bit 10), not produced by the code under test. */
#include <stdio.h>
#include "tb_ps_word.h"
#include "tb_pmgr_ps.h"

static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static void t_masks_agree(void)
{
	CHECK(PMGR_PS_W_TARGET == PMGR_PS_TARGET_MASK);
	CHECK(PMGR_PS_W_ACTUAL == PMGR_PS_ACTUAL_MASK);
	CHECK(PMGR_PS_W_BUSY == PMGR_PS_BUSY_MASK);
	CHECK(PMGR_PS_W_KEEP == PMGR_PS_KEEP_MASK);
	CHECK(PMGR_PS_W_B28FIRST == PMGR_PS_BIT28_FIRST);
	CHECK(PMGR_PS_W_BIT28 == PMGR_PS_AUTO_BIT28);
}

static void t_fresh(void)
{
	uint32_t w;

	/* off word 0x300 (bits 8/9, TARGET 0, ACTUAL 0) asked for f: KEEP drops bits 8/9 -> 0x0000000f */
	CHECK(pmgr_ps_step(0x00000300u, 0xf, PMGR_PS_PH_FRESH, &w) == PMGR_PS_WRITE && w == 0x0000000fu);
	/* on word asked for 0: (0xff & KEEP) | 0 | 0x300 = 0x3f0 */
	CHECK(pmgr_ps_step(0x000000ffu, 0x0, PMGR_PS_PH_FRESH, &w) == PMGR_PS_WRITE && w == 0x000003f0u);
	/* already at f, busy clear, bit 28 clear: nothing */
	CHECK(pmgr_ps_step(0x000000ffu, 0xf, PMGR_PS_PH_FRESH, &w) == PMGR_PS_NONE && w == 0);
	/* TARGET f but bit 30 set: busy -> written again */
	CHECK(pmgr_ps_step(0x400000ffu, 0xf, PMGR_PS_PH_FRESH, &w) == PMGR_PS_WRITE && w == 0x400000ffu);
	/* bit 28 with TARGET f: the first write clears bit 28 and bits 8/9 */
	CHECK(pmgr_ps_step(0x100003ffu, 0xf, PMGR_PS_PH_FRESH, &w) == PMGR_PS_WRITE && w == 0x000000ffu);
	CHECK(pmgr_ps_is_b28(0x100003ffu) && !pmgr_ps_is_b28(0x100003f4u) && !pmgr_ps_is_b28(0x000000ffu));
	/* bit 28 with TARGET 4: untrusted, nothing to write */
	CHECK(pmgr_ps_step(0x10000044u, 0x0, PMGR_PS_PH_FRESH, &w) == PMGR_PS_UNTRUSTED && w == 0);
}

static void t_level_and_clears(void)
{
	uint32_t w;

	/* phase 1 always writes the level word, even when the word already reads TARGET == want */
	CHECK(pmgr_ps_step(0x000000ffu, 0xf, PMGR_PS_PH_LEVEL, &w) == PMGR_PS_WRITE && w == 0x000000ffu);
	CHECK(pmgr_ps_step(0x400004ffu, 0xf, PMGR_PS_PH_CLR30, &w) == PMGR_PS_WRITE && w == 0x000004ffu);
	CHECK(pmgr_ps_step(0x000004ffu, 0xf, PMGR_PS_PH_CLR30, &w) == PMGR_PS_NONE);
	CHECK(pmgr_ps_step(0x000004ffu, 0xf, PMGR_PS_PH_CLR10, &w) == PMGR_PS_WRITE && w == 0x000000ffu);
	CHECK(pmgr_ps_step(0x000000ffu, 0xf, PMGR_PS_PH_CLR10, &w) == PMGR_PS_NONE);
	/* step 5 is for RUN only */
	CHECK(pmgr_ps_step(0x40000400u, 0x0, PMGR_PS_PH_CLR30, &w) == PMGR_PS_NONE);
	CHECK(pmgr_ps_step(0x40000400u, 0x0, PMGR_PS_PH_CLR10, &w) == PMGR_PS_NONE);
	CHECK(pmgr_ps_step(0, 0xf, 7, &w) == PMGR_PS_UNTRUSTED);
}

int main(void)
{
	t_masks_agree();
	t_fresh();
	t_level_and_clears();
	if (fails)
		printf("test_tb_ps_word: %d failures\n", fails);
	return fails != 0;
}
