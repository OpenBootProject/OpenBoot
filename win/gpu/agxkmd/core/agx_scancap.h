// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Scan-out capture (P9HANG.md Round 21c): what primary does the panel show, and the chunked read of its bytes. Pure: the glue (wddm/agx_wdisp.c) publishes one struct agx_scancap_src per flip-thread
 * pass under the latch, and IOCTL_AGXSYS_GET_SCANOUT (sys/agxsys_ioctl.h) serves chunks of it. No OS call, no allocation. */
#ifndef AGX_SCANCAP_H
#define AGX_SCANCAP_H

#include <stddef.h>
#include <stdint.h>
#include "agx.h"
#include "agx_fflip.h"

enum agx_scancap_status { AGX_SCAN_OK = 0, AGX_SCAN_NO_FRAME = 1, AGX_SCAN_OFF = 2, AGX_SCAN_GONE = 3, AGX_SCAN_CHANGED = 4 }; /* = AGXSYS_SCANOUT_* */

struct agx_scancap_src {
    uint32_t status;         /* enum agx_scancap_status (never CHANGED here) */
    uint32_t seq;            /* flips displayed in this start (low 32 bits); 0 = none */
    uint32_t w, h, pitch;    /* pitch: linear only, else 0 */
    uint32_t compressed, swiz_rb, boot_route;
    uint32_t total, data_bytes, tag_bytes;
    uint64_t pa, pid;
    int64_t addr;
    const void *handle;      /* the allocation (a guard / identity check, never dereferenced) */
};

/* From the flip machine (flip thread only): OFF when 2B is not live, NO_FRAME when no primary of dxgkrnl's is on the panel (nothing shown, the panel is leaving / left), GONE when the shown frame
 * has no description, no segment PA or a format the scan-out copy refuses, else OK. */
void agx_scancap_src_make(const struct agx_fflip *m, struct agx_scancap_src *s);

/* The chunk [offset, offset + n) of the frame that fits `cap` bytes: n = min(cap, total - offset), 0 at or past the end. */
uint32_t agx_scancap_chunk(const struct agx_scancap_src *s, uint32_t offset, uint32_t cap);

/* CPU view of segment memory: bytes of [pa, pa + bytes), NULL outside */
typedef const uint8_t *(*agx_scancap_view_fn)(void *ctx, uint64_t pa, uint64_t bytes);
/* Copies the chunk into dst (cap bytes) from the view of the frame's PA range; returns the bytes written, 0 with *why on a refusal (no view). The caller has settled the caches (invalidate). */
uint32_t agx_scancap_read(const struct agx_scancap_src *s, uint32_t offset, uint8_t *dst, uint32_t cap, agx_scancap_view_fn view, void *ctx);

#endif
