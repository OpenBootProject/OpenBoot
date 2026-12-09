/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obatc_rows: the ATC PHY register rows of the SSDT node (_DSD "atc-phy-rows": 16-byte records {u64 pa, u64 len} in ADT
 * order, "atc-phy-row-count" of them; 44 on the M5 Pro) as pure logic; host-tested by tests/tb_host/test_obatc_rows.c. */
#ifndef OBATC_ROWS_H
#define OBATC_ROWS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OBATC_ROW_REC 16u

/* Fill pa[0..n-1] / len[0..n-1] from the buffer. n = count, must be <= max and the buffer must hold count records.
 * A row with pa 0, len 0, len over 4 GiB or pa + len overflow is refused. 0 or -(1 + bad row), -1000 for a size error. */
int obatc_rows_parse(const uint8_t *buf, uint32_t buf_len, uint64_t count, uint64_t *pa, uint32_t *len, unsigned max);

#ifdef __cplusplus
}
#endif

#endif
