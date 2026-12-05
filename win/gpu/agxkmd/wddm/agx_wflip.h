// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* DISPLAY.md 10 (068): display stage 2B, the WDM glue of the flip service (core/agx_dflip.h): the monitor call, the scan-out buffers and the G1 self-test (DisplayFlipTest).
 * agxkmd talks to no display hardware: every flip is a hypercall to the OpenBoot monitor, which owns the display coprocessor session. */
#ifndef AGX_WFLIP_H
#define AGX_WFLIP_H

#include <ntddk.h>
#include "agx_dflip.h"

/* One call of the flip service: x0 back (0 or AGX_DFLIP_E_*), r = x1..x6. Any IRQL (it is one trap; the monitor takes its own spin lock and posts at most one command).
 * AGX_DFLIP_E_NOT_SUPPORTED without the HVC routine (a build without AGX_HVC_ASM). */
int64_t agx_wflip_call(uint32_t op, const uint64_t a[5], uint64_t r[6]);
/* PROBE, then agx_dflip_probe_parse for the w x h boot mode (w == 0: take the panel the service reports) */
agx_status agx_wflip_probe(uint32_t w, uint32_t h, struct agx_dflip_probe *p, int64_t *x0, const char **why);
/* STATUS with clear = AGX_DFLIP_EV_ALL; returns x0 */
int64_t agx_wflip_status(struct agx_dflip_status *s);

/* A scan-out buffer: physically contiguous, write-combined (the stores reach DRAM; the panel side reads it uncached; 080: or cached, DisplayFlipCache 1), the PA 16 KiB aligned, bytes a multiple of 16 KiB. */
struct agx_wflip_buf {
    PVOID alloc;      /* what MmAllocateContiguousMemorySpecifyCache returned */
    SIZE_T alloc_len;
    uint8_t *va;      /* alloc + the offset that makes pa 16 KiB aligned */
    uint64_t pa;
    uint64_t bytes;
    MEMORY_CACHING_TYPE ct; /* 080: MmWriteCombined, or MmCached with DisplayFlipCache 1 */
};
NTSTATUS agx_wflip_buf_alloc(struct agx_wflip_buf *b, uint64_t bytes);
/* 080 (DISPLAY.md 10.19): cached = TRUE maps the buffer write-back (DisplayFlipCache 1: every build is then cleaned with agx_wflip_buf_clean before its post) */
NTSTATUS agx_wflip_buf_alloc2(struct agx_wflip_buf *b, uint64_t bytes, BOOLEAN cached);
/* 080: DC CIVAC over [va + off, + len) (len 0 = none), then KeMemoryBarrier and DSB SY: the stores are in DRAM before the next hypercall names the buffer */
void agx_wflip_buf_clean(struct agx_wflip_buf *b, uint64_t off, uint64_t len);
/* Only for a buffer the service no longer maps (UNMAP returned 0, or MAP never succeeded): a buffer still in the IOMMU is never freed (it is leaked and logged instead). */
void agx_wflip_buf_free(struct agx_wflip_buf *b);
/* the stores into a buffer are complete before the next hypercall names it */
void agx_wflip_stores_done(void);

/* G1 (DISPLAY.md 7.6): DisplayFlipTest 1, StartDevice of any start with DisplayMode 0 (Basic Display keeps the panel). A system thread: PROBE, two buffers (colour bars,
 * 64-px checkerboard), MAP 0 / 1, SHOW 0, hold 5 s, SHOW 1, hold 5 s, SHOW boot framebuffer, UNMAP, free. Every call's x0..x6 and the time from SHOW to done are logged
 * (DbgPrintEx + crumbs, flushed at the end). Any refusal ends on the boot framebuffer. start returns at once; stop waits for the thread (StopDevice). */
void agx_wflip_selftest_start(void);
void agx_wflip_selftest_stop(void);

#endif
