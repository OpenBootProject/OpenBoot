/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* AGX_FWBOOT=1: the monitor's read of the live ADT's /arm-io/sgx power properties into the struct the core's boot-word decode takes (agx_gpu_in_from_word). Moved out of
 * agx_fwboot_hw.c unchanged (F10 of review 2) so that a host test can call the reader itself (tests/agx_el2_host/test_adtpow.c) instead of a hand copy of it. */
#ifndef AGX_ADT_POWER_H
#define AGX_ADT_POWER_H

#include "agx_gpu.h"

/* adt = the ADT blob (the global `adt` on the monitor). A property counts as valid only with the sizes the old inline decode checked: the scalars exactly 4 bytes, perf-states
 * with perf-state-count (4 bytes, 1..16) and at least 16 * count bytes. A missing /arm-io/sgx leaves everything invalid. */
void agx_adt_power_read(const void *blob, struct agx_gpu_adt_power *ap);

#endif
