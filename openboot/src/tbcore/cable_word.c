/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* cable_word.c: see cable_word.h for sources and labels. */
#include "cable_word.h"
#include "hpm_decode.h"

uint32_t cable_word_build(const struct cable_state *s, uint32_t cfg)
{
	uint32_t w;
	if (!s->connected) return 0; /* zero on unplug */
	w = CW_PRESENT;
	if (s->cable_speed == 3) w |= CW_SPEED3;
	if (s->cable_speed == 4) w |= CW_SPEED4;
	if (s->asymmetric) w |= CW_ASYM;
	if (s->orientation == 2) w |= CW_REVERSE;
	if (s->active) w |= (s->link_train_mode == 1) ? (CW_ACTIVE | CW_LSRX) : CW_ACTIVE;
	if (s->legacy) w |= CW_LEGACY;
	if (s->cio_generation == 1 || s->cio_generation == 2) w |= CW_CIOGEN12;
	w |= (cfg >> CW_CFG_FORCE_SHIFT) << 11; /* verify-evidence #16: cfg 31:30 -> word 12:11, connected only */
	return w;
}

void cable_state_from_hpm(struct cable_state *s, uint32_t n)
{
	s->connected = hpm_cio_present(n);
	s->legacy = (n & HPM_N_LEGACY_TBT) != 0;
	s->link_train_mode = hpm_cio_link_training_mode(n);
	s->cio_generation = hpm_cio_generation(n);
	s->cable_speed = hpm_cio_cable_speed(n);
	s->orientation = hpm_plug_orientation(n);
	s->active = (n & HPM_N_ACTIVE_CABLE) != 0;
	s->asymmetric = hpm_cio_asym_supported(n);
}

enum cable_write_action cable_word_plan(uint32_t word, uint32_t cfg, int have_readback, uint32_t readback)
{
	if (cfg & CW_CFG_SKIP_WRITE) return CW_ACT_SKIP_CFG;
	if (have_readback && readback == word) return CW_ACT_SKIP_SAME;
	return CW_ACT_WRITE;
}
