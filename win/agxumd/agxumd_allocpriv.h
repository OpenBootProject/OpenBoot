// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_allocpriv.h - D3D11-PATH D.9: the agx_alloc_priv an allocation request becomes (the KMD's CreateAllocation input, and what the runtime hands an opening device / process as the opened
 * allocation's private data).  Header-only: the Windows kmt and the host fake build it the same way, so the host tests of create-in-one-process / open-in-another see the bytes the KMD gets.
 * fixed / map_base / map_size: the mapping as the kmt makes it (whole 64 KB pages; fixed_va = the mapping's base).  -1 for CPU_VISIBLE together with GPU_ONLY. */
#ifndef AGXUMD_ALLOCPRIV_H
#define AGXUMD_ALLOCPRIV_H
#include <string.h>
#include "agx_submit_abi.h"
#include "agxumd_kmt.h"

static inline int agx_alloc_priv_build(agx_alloc_priv *p, const agx_kmt_alloc_req *rq, int fixed, uint64_t map_base, uint64_t map_size)
{
    const uint32_t flags = rq->flags, kind = rq->kind;

    memset(p, 0, sizeof *p);
    if ((flags & AGX_KMT_ALLOC_CPU_VISIBLE) && (flags & AGX_KMT_ALLOC_GPU_ONLY))
        return -1;
    p->size_bytes = map_size;              /* first 8 bytes: what agxkmd m1b reads */
    p->magic = AGX_ALLOC_MAGIC;
    p->version = AGX_PRIV_VERSION;
    p->kind = (uint16_t)kind;
    p->flags = ((flags & AGX_KMT_ALLOC_CPU_VISIBLE) ? AGX_ALLOC_FLAG_CPU_VISIBLE : 0) | (fixed ? AGX_ALLOC_FLAG_FIXED_VA : 0) |
               (rq->heap_type == 2 ? AGX_ALLOC_FLAG_READBACK : 0) | (rq->heap_type == 1 ? AGX_ALLOC_FLAG_UPLOAD : 0) |
               ((flags & AGX_KMT_ALLOC_GPU_ONLY) ? AGX_ALLOC_FLAG_GPU_ONLY : 0) | ((flags & AGX_KMT_ALLOC_GPU_ONLY) && rq->prefill ? AGX_ALLOC_FLAG_PREFILL : 0) |
               ((flags & AGX_KMT_ALLOC_PRIMARY) && kind == AGX_ALLOC_KIND_TARGET ? AGX_ALLOC_FLAG_PRIMARY : 0);
    p->prefill = (flags & AGX_KMT_ALLOC_GPU_ONLY) ? rq->prefill : 0;
    p->layout = rq->layout;
    p->width = rq->width;
    p->height = rq->height;
    p->pitch_bytes = rq->pitch_bytes;
    p->format = rq->format;
    p->fixed_va = fixed ? map_base : 0;
    return 0;
}

#endif
