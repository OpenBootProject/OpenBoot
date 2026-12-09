/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* oblog: a fixed ring of log lines that the obtb / obatc bring-up builds (OBTB_BRINGUP, OBATC_PHY_SEQ) mirror next to DbgPrintEx and
 * write as the REG_MULTI_SZ value "ObLog" of the device's hardware key, so a run can read its log with `reg query` when no kernel debug
 * output is captured. Diagnostics only: rewritten at every flush, never read back by any driver, not boot state. Pure logic, no OS
 * calls; host-tested by tests/tb_host/test_oblog.c. Not used by the default builds. */
#ifndef OBLOG_H
#define OBLOG_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OBLOG_LINES 256u /* a full port-2 bring-up with enumeration logs about 130 lines; room for one disable/enable cycle on top */
#define OBLOG_LINE 160u  /* bytes per line with its NUL; a longer line is cut and ends in '~' */

struct oblog {
	char line[OBLOG_LINES][OBLOG_LINE];
	uint32_t total; /* lines put since init; the ring keeps the last OBLOG_LINES */
};

void oblog_init(struct oblog *l);
/* One line: a trailing CR/LF is dropped, other control bytes and bytes >= 0x7f become '?', an empty line becomes "-" (REG_MULTI_SZ
 * cannot hold an empty string). */
void oblog_put(struct oblog *l, const char *s);
uint32_t oblog_count(const struct oblog *l);                   /* lines kept: min(total, OBLOG_LINES) */
const char *oblog_get(const struct oblog *l, uint32_t i);      /* i-th oldest kept line, NULL past the end */
/* REG_MULTI_SZ in UTF-16LE: a header "oblog total=<n> kept=<k>", then the kept lines oldest first, each with its NUL, then the final NUL.
 * oblog_multisz_len gives the number of 16-bit units; oblog_multisz writes them and returns that number, or 0 (nothing written) when
 * cap is smaller. */
uint32_t oblog_multisz_len(const struct oblog *l);
uint32_t oblog_multisz(const struct oblog *l, uint16_t *out, uint32_t cap);

#ifdef __cplusplus
}
#endif

#endif
