/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_dsd: one property of a _DSD device-properties package, as IOCTL_ACPI_EVAL_METHOD (V1, signature 'BoeA', 4-byte
 * argument header: u16 Type, u16 DataLength) or IOCTL_ACPI_EVAL_METHOD_V2 ('KoeA', 8 bytes: u16 Type, pad, u32 DataLength)
 * returns it (WDK shared/acpiioct.h layouts; same walk as win/network/obbt-n1/core/obbt_dsd.c). Pure; used by obtb (tunables)
 * and obatc (PHY rows); host-tested by tests/tb_host/test_obtb_dsd.c. */
#ifndef OBTB_DSD_H
#define OBTB_DSD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OBTB_ACPI_OUT_SIG 0x426f6541u
#define OBTB_ACPI_OUT_SIG_V2 0x4b6f6541u

/* The buffer that follows the string `name`: *p, *len. 0, or -1 when absent / malformed / not a buffer. */
int obtb_dsd_buf(const void *out, uint32_t size, const char *name, const uint8_t **p, uint32_t *len);
/* The integer that follows `name` (V1 integers are 32 bits). 0 or -1. */
int obtb_dsd_int(const void *out, uint32_t size, const char *name, uint64_t *val);
/* The package of integers that follows `name` (e.g. "portmap"): up to cap values in v (low 32 bits each), the count in *n. 0, or -1
 * when absent, not a package, an element is not an integer, or there are more than cap elements. */
int obtb_dsd_ints(const void *out, uint32_t size, const char *name, uint32_t *v, unsigned cap, unsigned *n);

#ifdef __cplusplus
}
#endif

#endif
