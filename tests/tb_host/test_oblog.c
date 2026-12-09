/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* oblog: the log mirror ring of the obtb / obatc bring-up builds: order, wrap, truncation, sanitising, REG_MULTI_SZ packing. */
// TB_SOURCES:
// TB_TESTSRC: ../../win/usb/obtb/core/oblog.c
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../win/usb/obtb/core/oblog.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

/* the n-th string of a MULTI_SZ as ASCII, NULL past the end */
static const char *msz_get(const uint16_t *m, uint32_t len, unsigned n, char *buf, size_t cap)
{
	uint32_t i = 0;
	unsigned k = 0;

	while (i < len && m[i]) {
		size_t j = 0;

		while (i < len && m[i]) {
			if (k == n && j + 1 < cap)
				buf[j++] = (char)m[i];
			i++;
		}
		if (k == n) {
			buf[j] = 0;
			return buf;
		}
		i++;
		k++;
	}
	return NULL;
}

int main(void)
{
	static struct oblog l;
	char big[400], buf[256];
	uint16_t *m;
	uint32_t n, i;

	oblog_init(&l);
	CHECK(oblog_count(&l) == 0 && oblog_get(&l, 0) == NULL);
	n = oblog_multisz_len(&l);
	m = calloc(n, 2);
	CHECK(oblog_multisz(&l, m, n) == n);
	CHECK(strcmp(msz_get(m, n, 0, buf, sizeof buf), "oblog total=0 kept=0") == 0 && msz_get(m, n, 1, buf, sizeof buf) == NULL);
	CHECK(m[n - 1] == 0 && m[n - 2] == 0);
	free(m);

	oblog_put(&l, "obtb: prepare rows=9 irq=30\n");
	oblog_put(&l, "");
	oblog_put(&l, "tab\there\r\n");
	oblog_put(&l, "\xc3\xa9");
	oblog_put(&l, NULL);
	CHECK(oblog_count(&l) == 5);
	CHECK(strcmp(oblog_get(&l, 0), "obtb: prepare rows=9 irq=30") == 0);
	CHECK(strcmp(oblog_get(&l, 1), "-") == 0);           /* empty lines would end a MULTI_SZ */
	CHECK(strcmp(oblog_get(&l, 2), "tab?here") == 0);
	CHECK(strcmp(oblog_get(&l, 3), "??") == 0);
	CHECK(strcmp(oblog_get(&l, 4), "-") == 0);

	memset(big, 'x', sizeof big - 1);
	big[sizeof big - 1] = 0;
	oblog_put(&l, big);
	CHECK(strlen(oblog_get(&l, 5)) == OBLOG_LINE - 1 && oblog_get(&l, 5)[OBLOG_LINE - 2] == '~' && oblog_get(&l, 5)[0] == 'x');
	memset(big, 'y', OBLOG_LINE - 1);
	big[OBLOG_LINE - 1] = 0;                              /* exactly fits: not cut */
	oblog_put(&l, big);
	CHECK(strlen(oblog_get(&l, 6)) == OBLOG_LINE - 1 && oblog_get(&l, 6)[OBLOG_LINE - 2] == 'y');

	/* wrap: the ring keeps the last OBLOG_LINES, oldest first */
	oblog_init(&l);
	for (i = 0; i < OBLOG_LINES + 37; i++) {
		snprintf(buf, sizeof buf, "line %u", i);
		oblog_put(&l, buf);
	}
	CHECK(l.total == OBLOG_LINES + 37 && oblog_count(&l) == OBLOG_LINES);
	CHECK(strcmp(oblog_get(&l, 0), "line 37") == 0);
	snprintf(big, sizeof big, "line %u", OBLOG_LINES + 36);
	CHECK(strcmp(oblog_get(&l, OBLOG_LINES - 1), big) == 0 && oblog_get(&l, OBLOG_LINES) == NULL);

	n = oblog_multisz_len(&l);
	m = calloc(n + 4, 2);
	CHECK(oblog_multisz(&l, m, n - 1) == 0 && m[0] == 0); /* too small: nothing written */
	CHECK(oblog_multisz(&l, m, n + 4) == n);
	snprintf(big, sizeof big, "oblog total=%u kept=%u", OBLOG_LINES + 37, OBLOG_LINES);
	CHECK(strcmp(msz_get(m, n, 0, buf, sizeof buf), big) == 0);
	CHECK(strcmp(msz_get(m, n, 1, buf, sizeof buf), "line 37") == 0);
	snprintf(big, sizeof big, "line %u", OBLOG_LINES + 36);
	CHECK(strcmp(msz_get(m, n, OBLOG_LINES, buf, sizeof buf), big) == 0);
	CHECK(msz_get(m, n, OBLOG_LINES + 1, buf, sizeof buf) == NULL);
	CHECK(m[n - 1] == 0 && m[n - 2] == 0 && m[n - 3] != 0); /* exactly one empty string ends it */
	for (i = 0; i + 1 < n; i++)
		CHECK(m[i] != 0 || m[i + 1] != 0 || i + 2 == n);   /* no empty string inside */
	free(m);
	/* the largest value the driver writes: every line full */
	oblog_init(&l);
	memset(big, 'z', sizeof big - 1);
	big[sizeof big - 1] = 0;
	for (i = 0; i < OBLOG_LINES; i++)
		oblog_put(&l, big);
	CHECK(oblog_multisz_len(&l) <= 1u + 48u + OBLOG_LINES * OBLOG_LINE);
	if (!fails)
		printf("test_oblog: ok\n");
	return fails != 0;
}
