/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tb_ps_word.h: the PMGR PS word rule as one pure step, shared by the blocking PS service (tb_pmgr_ps.c, set_ps_word) and the
 * non-blocking EL2 settle engine (tb_pwr_engine.c). Header only (static inline): no object of its own, so every unit that
 * used tb_pmgr_ps.c builds as before.
 *
 * The rule (tb_pmgr_ps.h, observed macOS behaviour) as phases of one level change of one PS word:
 *   phase 0 (fresh)        nothing to write when TARGET == want, busy mask clear and bit 28 clear -> PMGR_PS_NONE;
 *                          bit 28 set: TARGET != f -> PMGR_PS_UNTRUSTED (the word is not written), else PMGR_PS_WRITE of
 *                          v & PMGR_PS_BIT28_FIRST, then wait ACTUAL f, re-read and go to phase 1;
 *                          otherwise PMGR_PS_WRITE of the level word (phase 1's write) and wait ACTUAL == want.
 *   phase 1 (after bit 28) PMGR_PS_WRITE of the level word, always.
 *   phase 2 (step 5a)      want == f and bit 30 set -> PMGR_PS_WRITE of v & ~bit 30, else PMGR_PS_NONE.
 *   phase 3 (step 5b)      want == f and bit 10 set -> PMGR_PS_WRITE of v & ~bit 10, else PMGR_PS_NONE.
 * Pure C99, no globals, no MMIO, no waits.
 */
#ifndef TB_PS_WORD_H
#define TB_PS_WORD_H

#include <stdint.h>

#define PMGR_PS_W_TARGET  0x0000000fu
#define PMGR_PS_W_ACTUAL  0x000000f0u
#define PMGR_PS_W_PG8     0x00000100u
#define PMGR_PS_W_CG9     0x00000200u
#define PMGR_PS_W_BIT10   0x00000400u
#define PMGR_PS_W_BIT28   0x10000000u
#define PMGR_PS_W_BIT30   0x40000000u
#define PMGR_PS_W_BUSY    0x40000400u
#define PMGR_PS_W_KEEP    0xfffffcf0u
#define PMGR_PS_W_B28FIRST 0xeffffcffu
#define PMGR_PS_W_RUN     0xfu

enum pmgr_ps_act {
	PMGR_PS_NONE = 0,      /* nothing to write in this phase */
	PMGR_PS_WRITE = 1,     /* write *w */
	PMGR_PS_UNTRUSTED = 2, /* bit 28 with TARGET != f: refuse, do not write */
};

enum pmgr_ps_phase { PMGR_PS_PH_FRESH = 0, PMGR_PS_PH_LEVEL = 1, PMGR_PS_PH_CLR30 = 2, PMGR_PS_PH_CLR10 = 3 };

/* The word written for a level change: (old & KEEP) | want, with bits 8 and 9 OR-ed in for want < f. */
static inline uint32_t pmgr_ps_word_next(uint32_t old, uint32_t want)
{
	uint32_t v = (old & PMGR_PS_W_KEEP) | want;

	if (want < PMGR_PS_W_RUN)
		v |= PMGR_PS_W_PG8 | PMGR_PS_W_CG9;
	return v;
}

/* 1 when the fresh-phase write of a bit-28 word is the bit-28 first write (the caller then waits ACTUAL f and goes to phase 1). */
static inline int pmgr_ps_is_b28(uint32_t v)
{
	return (v & PMGR_PS_W_BIT28) && (v & PMGR_PS_W_TARGET) == PMGR_PS_W_RUN;
}

static inline int pmgr_ps_step(uint32_t v, uint32_t want, int phase, uint32_t *w)
{
	*w = 0;
	switch (phase) {
	case PMGR_PS_PH_FRESH:
		if ((v & PMGR_PS_W_TARGET) == want && (v & PMGR_PS_W_BUSY) == 0 && (v & PMGR_PS_W_BIT28) == 0)
			return PMGR_PS_NONE;
		if (v & PMGR_PS_W_BIT28) {
			if ((v & PMGR_PS_W_TARGET) != PMGR_PS_W_RUN)
				return PMGR_PS_UNTRUSTED;
			*w = v & PMGR_PS_W_B28FIRST;
			return PMGR_PS_WRITE;
		}
		*w = pmgr_ps_word_next(v, want);
		return PMGR_PS_WRITE;
	case PMGR_PS_PH_LEVEL:
		*w = pmgr_ps_word_next(v, want);
		return PMGR_PS_WRITE;
	case PMGR_PS_PH_CLR30:
		if (want == PMGR_PS_W_RUN && (v & PMGR_PS_W_BIT30)) {
			*w = v & ~PMGR_PS_W_BIT30;
			return PMGR_PS_WRITE;
		}
		return PMGR_PS_NONE;
	case PMGR_PS_PH_CLR10:
		if (want == PMGR_PS_W_RUN && (v & PMGR_PS_W_BIT10)) {
			*w = v & ~PMGR_PS_W_BIT10;
			return PMGR_PS_WRITE;
		}
		return PMGR_PS_NONE;
	default:
		return PMGR_PS_UNTRUSTED;
	}
}

#endif
