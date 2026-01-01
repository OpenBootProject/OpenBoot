// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* BYSTANDER (2026-12-02): which bytes a dcache hook flushes for a request that lies inside a known coherent block.
 *
 * The WDM glue's dcache_clean / dcache_inval (wddm/agx_os_wdm.c agx_os_wdm_flush) knew two kinds of block: the reserved pool (persist_va: exact range by VA, KeInvalidateRangeAllCaches) and Mm
 * "overflow" blocks (and adopted ones), which it flushed through the block's MDL: the WHOLE block, twice (clean, then invalidate). agx_rnd_prepare asks for 64 KiB of the 8 MiB parameter buffer
 * and of the 4 MiB tile-map buffer of every job; a render instance whose big buffers are overflow blocks (every slot once the pool is full: slot 2 and up on the M5) paid 313 + 157 us for it, 0.5 ms per
 * job, with the one submission thread serialising every process (BYSTANDER.md: 5 ms -> 11.4 ms for the bench in slot 2 or higher, a bystander's context in a lower slot costs nothing).
 *
 * exact = 0: the whole block (today). exact = 1 (registry / runtime knob FlushExact): the asked range, clipped to the block. Pure, no OS call; the glue calls it, tests/agxkmd_host/test_flushspan.c checks it. */
#ifndef AGX_FLUSHSPAN_H
#define AGX_FLUSHSPAN_H

#include <stddef.h>
#include <stdint.h>

static inline void agx_flush_span(const void *blk, size_t blk_bytes, const void *va, size_t bytes, unsigned exact, const void **out_va, size_t *out_bytes)
{
    const uintptr_t b0 = (uintptr_t)blk, b1 = b0 + blk_bytes, v0 = (uintptr_t)va;
    uintptr_t s, e;

    if (!exact) {
        *out_va = blk;
        *out_bytes = blk_bytes;
        return;
    }
    s = v0 < b0 ? b0 : v0;
    e = bytes > (size_t)(~(uintptr_t)0 - v0) ? b1 : v0 + bytes; /* a range that wraps ends at the block's end */
    if (e > b1)
        e = b1;
    if (s >= e) {
        *out_va = va;
        *out_bytes = 0;
        return;
    }
    *out_va = (const void *)s;
    *out_bytes = (size_t)(e - s);
}

#endif
