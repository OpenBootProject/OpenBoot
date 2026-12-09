/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES:
// TB_TESTSRC: ../../win/usb/obatc/core/obatc_state.c
#include <stdio.h>
#include "../../win/usb/obatc/core/obatc_state.h"

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)

int main(void)
{
	struct obatc_state s;
	obatc_state_init(&s);
	CHECK(obatc_state_close(&s) == OBATC_ST_OK);     /* close from off is idempotent */
	CHECK(obatc_state_open(&s, 0) == OBATC_ST_INVAL);
	CHECK(obatc_state_acio(&s, 1) == OBATC_ST_BUSY); /* no ACIO without a CIO PHY */
	CHECK(obatc_state_open(&s, 1) == OBATC_ST_OK);
	CHECK(obatc_state_open(&s, 1) == OBATC_ST_OK);   /* same mode again */
	CHECK(obatc_state_open(&s, 2) == OBATC_ST_BUSY); /* mode switch needs a close first */
	CHECK(obatc_state_acio(&s, 1) == OBATC_ST_BUSY); /* a USB PHY cannot carry ACIO */
	CHECK(obatc_state_close(&s) == OBATC_ST_OK);
	CHECK(obatc_state_open(&s, 2) == OBATC_ST_OK);
	CHECK(obatc_state_acio(&s, 1) == OBATC_ST_OK);
	CHECK(obatc_state_close(&s) == OBATC_ST_BUSY);   /* refused while ACIO is on */
	CHECK(s.mode == 2);
	CHECK(obatc_state_acio(&s, 0) == OBATC_ST_OK);
	CHECK(obatc_state_close(&s) == OBATC_ST_OK);
	CHECK(s.mode == 0);
	puts("test_obatc_state: PASS");
	return 0;
}
