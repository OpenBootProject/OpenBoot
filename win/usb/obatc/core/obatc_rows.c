/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "obatc_rows.h"

static uint64_t le64(const uint8_t *p)
{
	uint64_t v = 0;
	int i;

	for (i = 7; i >= 0; i--)
		v = v << 8 | p[i];
	return v;
}

int obatc_rows_parse(const uint8_t *buf, uint32_t buf_len, uint64_t count, uint64_t *pa, uint32_t *len, unsigned max)
{
	unsigned i;

	if (!buf || !count || count > max || buf_len / OBATC_ROW_REC < count)
		return -1000;
	for (i = 0; i < (unsigned)count; i++) {
		uint64_t a = le64(buf + OBATC_ROW_REC * i), l = le64(buf + OBATC_ROW_REC * i + 8);

		if (!a || !l || (l >> 32) || a + l < a)
			return -(int)(1 + i);
		pa[i] = a;
		len[i] = (uint32_t)l;
	}
	return 0;
}
