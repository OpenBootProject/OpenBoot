/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "oblog.h"

void oblog_init(struct oblog *l)
{
	uint32_t i;

	for (i = 0; i < OBLOG_LINES; i++)
		l->line[i][0] = 0;
	l->total = 0;
}

void oblog_put(struct oblog *l, const char *s)
{
	char *d = l->line[l->total % OBLOG_LINES];
	uint32_t n = 0, len = 0;

	if (!s)
		s = "";
	while (s[len])
		len++;
	while (len && (s[len - 1] == '\n' || s[len - 1] == '\r'))
		len--;
	for (n = 0; n < len && n < OBLOG_LINE - 1u; n++) {
		unsigned char c = (unsigned char)s[n];

		d[n] = (c < 0x20 || c >= 0x7f) ? '?' : (char)c;
	}
	if (len > OBLOG_LINE - 1u)
		d[OBLOG_LINE - 2u] = '~';
	if (n == 0)
		d[n++] = '-';
	d[n] = 0;
	l->total++;
}

uint32_t oblog_count(const struct oblog *l) { return l->total < OBLOG_LINES ? l->total : OBLOG_LINES; }

const char *oblog_get(const struct oblog *l, uint32_t i)
{
	uint32_t k = oblog_count(l);

	if (i >= k)
		return 0;
	return l->line[(l->total - k + i) % OBLOG_LINES];
}

/* the header, as ASCII, into h (at least 48 bytes); returns its length */
static uint32_t header(const struct oblog *l, char *h)
{
	static const char a[] = "oblog total=", b[] = " kept=";
	uint32_t vals[2], n = 0, v, k;
	char tmp[12];
	int w;

	vals[0] = l->total;
	vals[1] = oblog_count(l);
	for (k = 0; a[k]; k++)
		h[n++] = a[k];
	for (w = 0; w < 2; w++) {
		uint32_t t = 0;

		if (w == 1)
			for (k = 0; b[k]; k++)
				h[n++] = b[k];
		v = vals[w];
		do {
			tmp[t++] = (char)('0' + v % 10u);
			v /= 10u;
		} while (v);
		while (t)
			h[n++] = tmp[--t];
	}
	h[n] = 0;
	return n;
}

uint32_t oblog_multisz_len(const struct oblog *l)
{
	char h[48];
	uint32_t n = header(l, h) + 1u, i, k = oblog_count(l);

	for (i = 0; i < k; i++) {
		const char *s = oblog_get(l, i);

		while (*s++)
			n++;
		n++;
	}
	return n + 1u;
}

uint32_t oblog_multisz(const struct oblog *l, uint16_t *out, uint32_t cap)
{
	char h[48];
	uint32_t need = oblog_multisz_len(l), n = 0, i, k = oblog_count(l);
	const char *s;

	if (!out || cap < need)
		return 0;
	header(l, h);
	for (s = h; *s; s++)
		out[n++] = (uint16_t)(unsigned char)*s;
	out[n++] = 0;
	for (i = 0; i < k; i++) {
		for (s = oblog_get(l, i); *s; s++)
			out[n++] = (uint16_t)(unsigned char)*s;
		out[n++] = 0;
	}
	out[n++] = 0;
	return n;
}
