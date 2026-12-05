/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* K3 of the fourth driver-night list: map / unmap a list of physical pages at a GPU VA range of ONE user context with 16 KiB granularity checks.
 * WDDM's GpuMmu hands the driver 4 KB pages (DXGK_PTE page addresses, DXGK_ADL page numbers: win/gpu/agxkmd/GPUMMU-16K.md); our UAT maps 16 KiB pages only (core/agx_uat.h). This is the part that every option of
 * that document needs: a leaf can be written only for four consecutive 4 KB pages that are 16 KiB aligned in VA and in physical memory and physically contiguous; everything else is refused, with a
 * distinct reason, before anything is written (all or nothing). Pure core code over agx_uat: host-tested (tests/agxkmd_host test_gpuva.c), no WDDM glue.
 * AGX UNRESOLVED(gpummu-paging): nothing calls this from DxgkDdiBuildPagingBuffer (UPDATE_PAGE_TABLE) yet; which option of GPUMMU-16K.md the glue takes is decided by the Windows experiment described there. */
#ifndef AGX_GPUVA_H
#define AGX_GPUVA_H

#include "agx.h"
#include "agx_uat.h"

#define AGX_GPUVA_OS_PAGE 0x1000ull    /* the page the OS / DXGK_ADL speaks: 4 KB */
#define AGX_GPUVA_LEAF_PAGES 4u        /* 16 KiB / 4 KB */

/* a run of consecutive 4 KB physical pages: pfn = physical address >> 12 (a DXGK_PAGE_NUMBER) */
struct agx_pfn_run {
    uint64_t pfn;
    uint64_t pages;
};

enum agx_gpuva_why {
    AGX_GPUVA_OK = 0,
    AGX_GPUVA_E_ARG,       /* NULL, no run, a class that does not exist */
    AGX_GPUVA_E_BANK1,     /* the range reaches VA bit 42 / 2^43 (bank 1 is the kernel half shared by every context: never written here) */
    AGX_GPUVA_E_RESERVED,  /* the range overlaps a window the driver keeps for its own buffers (agx_gpuva_range_ok) */
    AGX_GPUVA_E_VA_ALIGN,  /* the GPU VA is not 16 KiB aligned */
    AGX_GPUVA_E_LEN,       /* the pages add up to something that is not a multiple of 4 (16 KiB) */
    AGX_GPUVA_E_RUN,       /* a run with no pages, or one that wraps */
    AGX_GPUVA_E_PFN_ALIGN, /* the first page of a leaf is not 16 KiB aligned in physical memory (pfn % 4 != 0): res->leaf, res->bad_va */
    AGX_GPUVA_E_PFN_SPLIT, /* the four pages of a leaf are not physically consecutive (a run ends inside the leaf and the next one does not continue it): res->leaf */
    AGX_GPUVA_E_PA_RANGE,  /* a physical address at or above 2^42 (the PTE's output field is bits 41:14) */
    AGX_GPUVA_E_MAPPED     /* a leaf of the range is already valid: nothing is replaced silently (unmap first) */
};

struct agx_gpuva_res {
    enum agx_gpuva_why why;
    uint64_t leaf;     /* index of the offending leaf (16 KiB unit from the start of the range) */
    uint64_t bad_va;   /* its GPU VA */
    uint64_t leaves;   /* leaves written (map) / cleared (unmap) */
    unsigned stretches;/* agx_uat_map calls made: maximal physically contiguous stretches */
};

const char *agx_gpuva_why_str(enum agx_gpuva_why why);

/* The driver-owned VA windows a user mapping must stay out of: the first 2 GiB of range 6 (the KSM buffers, the render instance windows, the far UMA pool: AGX_KSM_GPU_R6_BASE ..) and the same span
 * shifted by +/- 2^36 (the PMB / RTM / PML / OPB aliases of agx_rnd_alloc). Conservative: AGX UNRESOLVED(kernel-va-window-extent) (the far pool's real size, the alias spans). Also bank 1.
 * Returns 1 when [va, va + bytes) is clear of them and inside bank 0; else 0 with *why = BANK1 / RESERVED / ARG (why may be NULL). */
_Bool agx_gpuva_range_ok(uint64_t va, uint64_t bytes, enum agx_gpuva_why *why);

/* Map the pages of `runs` (in order) at gpu_va .. gpu_va + 4 KB * total in `uat` (a user context's tables, agx_uat_ctx_init: bank 0), class cls. All or nothing: every check above runs first; a failure of a
 * table allocation (AGX_ENOMEM) or of agx_uat_map unmaps what this call wrote. AGX_OK, or AGX_EINVAL with res->why naming the refusal (AGX_EUNRESOLVED / AGX_ENOMEM as agx_uat_map says). res may be NULL.
 * Physically contiguous leaves are mapped with one agx_uat_map call each stretch. The TLB invalidate of the context is the caller's. */
agx_status agx_gpuva_map(struct agx_uat *uat, uint64_t gpu_va, const struct agx_pfn_run *runs, unsigned nruns, enum agx_uat_class cls, struct agx_gpuva_res *res);

/* Clear the leaves of [gpu_va, gpu_va + 4 KB * pages4k): the same alignment and window rules (E_VA_ALIGN, E_LEN, E_BANK1, E_RESERVED); leaves that are not mapped are left alone. agx_uat_unmap's status
 * (AGX_EUNRESOLVED while the tables are fw_live: never for a user context's). */
agx_status agx_gpuva_unmap(struct agx_uat *uat, uint64_t gpu_va, uint64_t pages4k, struct agx_gpuva_res *res);

#endif
