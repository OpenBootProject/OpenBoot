// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The step-1 read-only probe list (design 6.1): one fixed table, in a header that includes nothing but <stdint.h> so OpenBoot's monitor
 * can take the same table (a host test compares the two copies). Offsets are relative to the GPU window (AGX_GFX_WIN_BASE). The table
 * itself is defined in agx_probe.c. */
#ifndef AGX_PROBE_TABLE_H
#define AGX_PROBE_TABLE_H

#include <stdint.h>

enum agx_probe_pre { AGX_PROBE_ALWAYS = 0, AGX_PROBE_IF_GFX_ON = 1 };

struct agx_probe_read {
    const char *name;
    uint32_t gpu_off;
    uint8_t width; /* 32 or 64 */
    uint8_t pre;   /* enum agx_probe_pre */
};

#define AGX_PROBE_NREADS 18
extern const struct agx_probe_read agx_probe_reads[AGX_PROBE_NREADS];

#endif
