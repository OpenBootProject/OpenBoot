/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* M2 memory-model prototype (MEMORY-MODEL.md section 6): the translation layer between what dxgkrnl's VidMm says in a DxgkDdiBuildPagingBuffer
 * UPDATE_PAGE_TABLE operation (GpuMmu model, 4 KB / 64 KB page-table entries of VidMm's own model) and the real UAT of ONE user process (16 KiB leaves, core/agx_gpuva.c).
 * The OS-side tables are a model only: nothing here reads or writes them. Pure core code, no WDK types: the glue copies DXGK_PTE / the update fields into the
 * neutral structs below. Nothing calls this from the WDDM glue yet: AGX UNRESOLVED(gpummu-paging).
 * Unknowns the hardware run must settle are switches here, not guesses: addr_is_pfn (is DXGK_PTE.PageAddress the PFN or the shifted address),
 * and whether FirstPteVirtualAddress is filled (the glue refuses to call with 0).
 * Not covered, on purpose: the system paging process (its 4 KB scratch tables are emulated in software by the glue, never in the UAT) and a 4 KB update that writes
 * only part of one 16 KiB leaf (refused and counted: that is the case that needs the pending-quarter shadow of option E). */
#ifndef AGX_PTXLAT_H
#define AGX_PTXLAT_H

#include "agx_gpuva.h"
#include "agx_m2.h"

#define AGX_XL_RUN_MAX 128u

struct agx_xl_pte {
    uint8_t valid, zero, large_page, segment; /* DXGK_PTE.Valid / Zero / LargePage / Segment */
    uint64_t page_addr;                       /* DXGK_PTE.PageAddress as received */
};

/* segment id 1..n as reported in QUERYSEGMENT4; id 0 = system memory (page_addr is a real physical address then) */
struct agx_xl_seg {
    uint64_t gpu_base; /* the BaseAddress the segment descriptor gave VidMm */
    uint64_t pa_base;  /* the real physical address that offset 0 of the segment lives at (a contiguous carve-out) */
    uint64_t size;
};

enum agx_xl_why {
    AGX_XL_OK = 0,
    AGX_XL_E_ARG,        /* NULL, no VA (FirstPteVirtualAddress 0), bad level / count */
    AGX_XL_E_SEGMENT,    /* an entry names a segment the context does not know, or an address outside it */
    AGX_XL_E_ZERO,       /* a Zero entry: the UAT has no zero page class (counted, treated as invalid) */
    AGX_XL_E_LARGE,      /* a LargePage entry at the leaf level */
    AGX_XL_E_REPEAT,     /* a repeated VALID entry (the address stepping of Repeat is undocumented) */
    AGX_XL_E_GPUVA       /* agx_gpuva_map refused: res.gpuva says why (E_PFN_ALIGN / E_PFN_SPLIT / E_VA_ALIGN / E_LEN / E_RESERVED / E_MAPPED ...) */
};

struct agx_xl_ctx {
    struct agx_uat *uat;            /* the process's tables (agx_uat_ctx_init) */
    const struct agx_xl_seg *seg;   /* seg[id - 1] */
    unsigned nseg;
    _Bool addr_is_pfn;              /* page_addr = physical address >> 12 (else the byte address) */
    enum agx_uat_class cls;
    /* M2: vm = what the process has mapped (NULL = not recorded); alias != 0: a mapping inside the low alias window (agx_m2_in_alias) is written at its low VA as well (the same pages), an unmap clears both.
     * vm records only what VidMm asked for (the alias VA), never the low copy. */
    struct agx_vmap *vm;
    uint32_t ext_nocpu;             /* NP-S1: set by the caller around agx_xl_apply: the extents this update records belong to a CpuVisible 0 allocation (agx_vmap_ext.nocpu) */
    _Bool alias;
    uint64_t n_alias;
    /* counters (AGX-GPUMMU-PT experiment lines) */
    uint64_t n_upd, n_upd_upper, n_ent64, n_ent4k, n_map, n_unmap, n_zero, n_large, n_refused, n_replace;
    uint64_t n_map_part;   /* agx-int3: 4 KB entries at the edges of a valid run that did not cover a whole 16 KiB leaf: not mapped (counted in pages), no refusal */
    uint64_t n_unmap_part; /* 021: 4 KB entries of an invalidation that did not cover a whole 16 KiB UAT leaf: those leaves stay mapped (counted in pages) */
};

struct agx_xl_upd {
    unsigned level;                 /* 0 = leaf */
    _Bool use64k;                   /* Flags.Use64KBPages: entries cover 64 KB, else 4 KB */
    _Bool repeat;                   /* Flags.Repeat: e[0] stands for num entries */
    uint64_t first_pte_va;          /* FirstPteVirtualAddress */
    unsigned num;                   /* NumPageTableEntries */
    const struct agx_xl_pte *e;
};

struct agx_xl_res {
    enum agx_xl_why why;
    struct agx_gpuva_res gpuva;
    unsigned bad_entry;
    uint64_t inv_va, inv_bytes;     /* the span whose translations changed: the caller runs the TLB invalidate for it (0 = none) */
};

/* M2: map every extent recorded in `m` into `uat` (a process that mapped memory before its first context existed: replayed into the context's tables; extents in the alias window also at their low VA). AGX_OK, or the first refusal (res). */
/* unmap every extent still recorded in c->vm (alias copies included) from c->uat; returns the number that failed */
/* agx-p1: as agx_xl_release, but the record (c->vm) is kept for the next context of the process (agx_wddm_proc_unbind); replaces a struct copy of the table, which owns a heap array now */
unsigned agx_xl_unbind(struct agx_xl_ctx *c);
unsigned agx_xl_release(struct agx_xl_ctx *c);
agx_status agx_vmap_replay(const struct agx_vmap *m, struct agx_uat *uat, enum agx_uat_class cls, struct agx_gpuva_res *res);

void agx_xl_init(struct agx_xl_ctx *c, struct agx_uat *uat, const struct agx_xl_seg *seg, unsigned nseg, _Bool addr_is_pfn);
/* CACHEMAP (knob UatUserCached): which UAT class the process's UMD allocations get: 0 = GPU_RW (flags 0x308, uncached, the default), 1 = GPU_RW_CACHED (flags 0x300). Applies to the mappings made
 * (and replayed, agx_vmap_replay with c->cls) after the call; call it right after agx_xl_init. Returns the class now in force. */
enum agx_uat_class agx_xl_set_user_cached(struct agx_xl_ctx *c, _Bool cached);
const char *agx_xl_why_str(enum agx_xl_why why);
/* Apply one UPDATE_PAGE_TABLE. Upper levels: counted, AGX_OK (the hardware's upper tables are the driver's own). Leaf: runs of valid entries become agx_gpuva_map calls
 * (up to AGX_XL_RUN_MAX runs per call: a longer update is applied in several calls, each all-or-nothing), invalid entries agx_gpuva_unmap. The first refusal stops the update;
 * what was written before it stays (entries before bad_entry). */
agx_status agx_xl_apply(struct agx_xl_ctx *c, const struct agx_xl_upd *u, struct agx_xl_res *res);

#endif
