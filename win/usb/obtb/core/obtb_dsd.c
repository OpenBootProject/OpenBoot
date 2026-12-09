/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "obtb_dsd.h"

enum { ARG_INT = 0, ARG_STR = 1, ARG_BUF = 2, ARG_PKG = 3 };

static uint32_t rd16(const uint8_t *p) { return (uint32_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

static int name_is(const uint8_t *s, uint32_t len, const char *name)
{
	uint32_t i;

	for (i = 0; i < len && name[i]; i++)
		if (s[i] != (uint8_t)name[i])
			return 0;
	return !name[i] && (i == len || (i + 1 == len && s[i] == 0)); /* DataLength may count the NUL */
}

struct hit {
	uint32_t type, len;
	const uint8_t *p;
};

/* walks the arguments in [p, end); depth bounds the recursion */
static int walk(const uint8_t *p, const uint8_t *end, const char *name, struct hit *h, int depth, uint32_t hdr)
{
	int after_name = 0;

	while ((uint32_t)(end - p) >= hdr) {
		uint32_t type = rd16(p), dl = hdr == 8 ? rd32(p + 4) : rd16(p + 2), step;

		if (dl > (uint32_t)(end - p))
			return -1;
		step = hdr + (dl < 4 ? 4 : dl);
		if ((uint32_t)(end - p) < step)
			return -1;
		if (after_name) {
			h->type = type;
			h->len = dl;
			h->p = p + hdr;
			return 0;
		}
		if (type == ARG_STR && name_is(p + hdr, dl, name))
			after_name = 1;
		else if (type == ARG_PKG && depth < 4 && walk(p + hdr, p + hdr + dl, name, h, depth + 1, hdr) == 0)
			return 0;
		p += step;
	}
	return -1;
}

static uint32_t hdr_of(const void *out)
{
	const uint8_t *b = (const uint8_t *)out;

	return rd32(b) == OBTB_ACPI_OUT_SIG ? 4u : rd32(b) == OBTB_ACPI_OUT_SIG_V2 ? 8u : 0u;
}

static int find(const void *out, uint32_t size, const char *name, struct hit *h)
{
	const uint8_t *b = (const uint8_t *)out;
	uint32_t len, hdr;

	if (!b || size < 12)
		return -1;
	if (rd32(b) == OBTB_ACPI_OUT_SIG)
		hdr = 4;
	else if (rd32(b) == OBTB_ACPI_OUT_SIG_V2)
		hdr = 8;
	else
		return -1;
	len = rd32(b + 4);
	if (len > size)
		len = size;
	if (len < 12)
		return -1;
	return walk(b + 12, b + len, name, h, 0, hdr);
}

int obtb_dsd_buf(const void *out, uint32_t size, const char *name, const uint8_t **p, uint32_t *len)
{
	struct hit h;

	if (find(out, size, name, &h) || h.type != ARG_BUF)
		return -1;
	*p = h.p;
	*len = h.len;
	return 0;
}

int obtb_dsd_int(const void *out, uint32_t size, const char *name, uint64_t *val)
{
	struct hit h;

	if (find(out, size, name, &h) || h.type != ARG_INT || (h.len != 4 && h.len != 8))
		return -1;
	*val = h.len == 8 ? (uint64_t)rd32(h.p) | (uint64_t)rd32(h.p + 4) << 32 : rd32(h.p);
	return 0;
}

int obtb_dsd_ints(const void *out, uint32_t size, const char *name, uint32_t *v, unsigned cap, unsigned *n)
{
	struct hit h;
	const uint8_t *p, *end;
	uint32_t hdr;
	unsigned k = 0;

	if (find(out, size, name, &h) || h.type != ARG_PKG)
		return -1;
	hdr = hdr_of(out);
	for (p = h.p, end = h.p + h.len; (uint32_t)(end - p) >= hdr;) {
		uint32_t type = rd16(p), dl = hdr == 8 ? rd32(p + 4) : rd16(p + 2), step;

		if (dl > (uint32_t)(end - p) - hdr)
			return -1;
		step = hdr + (dl < 4 ? 4 : dl);
		if (type != ARG_INT || (dl != 4 && dl != 8) || k >= cap || (uint32_t)(end - p) < step)
			return -1;
		v[k++] = rd32(p + hdr);
		p += step;
	}
	*n = k;
	return 0;
}
