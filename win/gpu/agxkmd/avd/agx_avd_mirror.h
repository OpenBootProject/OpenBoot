// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxkmd node 1 (AVD-WDDM.md B1 part 2, design 1.3 / 1.4): the dart-avd0 mirror of a process's GPU VA space and the node-1 H.264 decode job.
 * Pure logic (no OS include), host-tested in tests/agxkmd_host (group avd) and end-to-end with the fake M3 in avd/test.
 *
 * Tree: one t8110 3-level tree per DXGK process that has a node-1 user context (DVA = GPU VA, 42 bits; TCR = 1 | 8). Root = 1 table page (index bits
 * 41:36, 64 of its 2048 entries used), level 1 = up to 64 tables (bits 35:25), leaves = up to 64 x 2048 tables (bits 24:14), 16 KiB pages. Table pages are
 * 16 KiB, 16 KiB-aligned, write-combined (the DART walks them without snooping, as avdkmd's proven tables); a CPU side array per level-1 table keeps the
 * leaf tables' kernel VAs (no PA search). Leaf tables are kept until the tree is freed, so the DART never walks a page that was given back.
 * Content: (a) every 16 KiB page of the process VA that UPDATE_PAGE_TABLE mapped with one physically contiguous, 16 KiB-aligned run (agx_avd_mt_sync from
 * the process's extents, the same rule as the UAT's 16 KiB leaves); (b) the kernel range (fp + 15 VP FIFOs), written by the KMD only, identical in every
 * process's tree. (a) never writes into the kernel range. */
#ifndef AGX_AVD_MIRROR_H
#define AGX_AVD_MIRROR_H

#include <stddef.h>
#include <stdint.h>
#include "agx_avd_abi.h"

#define AGX_AVD_MT_PG 0x4000ull
#define AGX_AVD_MT_VA_LIMIT (1ull << 42)
#define AGX_AVD_MT_L1 64u    /* root entries in use: VA bits 41:36 */
#define AGX_AVD_MT_ENT 2048u

/* The kernel range: inside the driver-only "range 6 - 2^36 alias" reservation every process gets in CreateProcess (agx_m2_reservations: 0x6200000000 +
 * 2 GiB, AllowUserModeMapping 0), so VidMm never hands it to an allocation; the mirror is a separate address space, so the UAT's use of that window does
 * not matter here. Layout: fp buffer (0x114000), guard, then 15 FIFOs of 1 MiB with a 16 KiB guard after each. */
#define AGX_AVD_KVA_BASE 0x6240000000ull
#define AGX_AVD_KVA_SIZE 0x2000000ull
#define AGX_AVD_KFP_BYTES 0x114000u            /* AVD_FP_MAX 0x113148 rounded up to 16 KiB */
#define AGX_AVD_KFIFO_N 15u
#define AGX_AVD_KFIFO_BYTES 0x100000u
#define AGX_AVD_KVA_FP (AGX_AVD_KVA_BASE + 0x100000ull)
#define AGX_AVD_KVA_FIFO(i) (AGX_AVD_KVA_FP + AGX_AVD_KFP_BYTES + AGX_AVD_MT_PG + (uint64_t)(i) * (AGX_AVD_KFIFO_BYTES + AGX_AVD_MT_PG))

struct agx_avd_mops {
    void *ctx;
    uint64_t *(*tbl_alloc)(void *ctx, uint64_t *pa);       /* zeroed 16 KiB table page, PA 16 KiB aligned, < 2^42; NULL = none */
    void (*tbl_free)(void *ctx, uint64_t *va, uint64_t pa);
    void *(*mem_alloc)(void *ctx, size_t bytes);            /* zeroed CPU memory (side arrays); NULL = none */
    void (*mem_free)(void *ctx, void *p, size_t bytes);
};
struct agx_avd_mtbl {
    uint64_t *va;
    uint64_t pa;
};
struct agx_avd_ml1 {
    struct agx_avd_mtbl t;          /* the level-1 table (va NULL = absent) */
    struct agx_avd_mtbl *leaf;      /* [AGX_AVD_MT_ENT] leaf tables (CPU side array), NULL until the first leaf */
};
struct agx_avd_mtree {
    const struct agx_avd_mops *ops;
    struct agx_avd_mtbl root;
    struct agx_avd_ml1 l1[AGX_AVD_MT_L1];
    uint64_t npages;                /* valid leaf entries */
    uint32_t ntables;               /* table pages (root included) */
    uint64_t n_map, n_unmap, n_replace, n_nomem, n_part; /* n_part: 16 KiB pages of an extent that could not be mirrored (not 16 KiB contiguous / aligned) */
};

int agx_avd_mt_init(struct agx_avd_mtree *t, const struct agx_avd_mops *ops); /* 0 = ok (root allocated) */
void agx_avd_mt_fini(struct agx_avd_mtree *t);                                /* every table page and side array back; the tree must not be bound */
uint32_t agx_avd_mt_ttbr(const struct agx_avd_mtree *t);                     /* TTBR value (valid | PA[41:14] << 2) */
/* map (pa != AGX_AVD_MT_NONE) or unmap one 16 KiB page. *changed |= 1 when an existing translation was removed or replaced (TLB flush needed).
 * 0 = ok; -1 = bad argument; -2 = no memory for a table (nothing changed) */
#define AGX_AVD_MT_NONE (~0ull)
int agx_avd_mt_set(struct agx_avd_mtree *t, uint64_t va, uint64_t pa, int *changed);
int agx_avd_mt_get(const struct agx_avd_mtree *t, uint64_t va, uint64_t *pa); /* 0 = mapped (*pa = PA of va, offset kept) */
/* one extent of the process (what UPDATE_PAGE_TABLE mapped: agx_vmap): the extent that contains va -> 1 and *e; none -> 0 and *next_va = the start of the
 * next extent above va (AGX_AVD_MT_NONE when there is none) */
struct agx_avd_ext {
    uint64_t va, pa, bytes;
};
typedef int (*agx_avd_find_fn)(void *ctx, uint64_t va, struct agx_avd_ext *e, uint64_t *next_va);
/* make [va, va + bytes) of the tree equal what the extents say (pages of the kernel range are never touched): a 16 KiB page is mapped when one extent
 * covers it whole and its PA is 16 KiB aligned there, else unmapped. 0 = ok; -2 = a table could not be allocated (those pages stay unmapped: fail safe). */
int agx_avd_mt_sync(struct agx_avd_mtree *t, uint64_t va, uint64_t bytes, agx_avd_find_fn find, void *fctx, int *changed);
/* the kernel range: map [kva, kva + bytes) -> pa (16 KiB aligned, inside the kernel range) */
int agx_avd_mt_map_kernel(struct agx_avd_mtree *t, uint64_t kva, uint64_t pa, uint64_t bytes);

/* ---- the H.264 job (agx_avd_abi.h 1b) ---- */
struct agx_avd_h264_view {
    struct agx_avd_h264 h;
    const struct agx_avd_range *ranges; /* unaligned-safe copy below */
    struct agx_avd_range r[AGX_AVD_RANGES_MAX];
    const uint8_t *head, *slices, *wu;
};
/* layout only (the private data of a codec-1 job): sizes, counts, reserved fields, range flags. AGX_AVD_JOB_OK or the reason. */
uint32_t agx_avd_h264_parse(const void *priv, uint32_t len, struct agx_avd_h264_view *v);
/* assemble the fp in the kernel fp buffer `fp` (AGX_AVD_KFP_BYTES bytes, write-combined: the previous job's sections are zeroed, *dirty_head / *dirty_wu
 * track them; the first call must see a zeroed buffer), write the KMD-owned fields (codec, the FIFOs of the kernel range, PIO headers for M3 slot seq),
 * then the checks: counts, avd_fp_validate, DRM byte, avd_fp_va_check (kernel range = [AGX_AVD_KVA_BASE, + AGX_AVD_KVA_SIZE), `mapped` = the process's
 * extents), the bitstream range mapped. AGX_AVD_JOB_OK, or the reason (*msg = the validator's text, may be NULL). */
uint32_t agx_avd_h264_build(const struct agx_avd_h264_view *v, uint8_t *fp, uint32_t *dirty_head, uint32_t *dirty_wu, uint32_t seq,
                            int (*mapped)(void *ctx, uint64_t va, uint64_t bytes), void *ctx, const char **msg);
/* [va, va + bytes) is covered by extents (the union of touching ones) */
int agx_avd_covered(agx_avd_find_fn find, void *fctx, uint64_t va, uint64_t bytes);
/* agx_avd_find_fn over a struct agx_vmap (core/agx_m2.h; agx_avd_vmfind.c) */
int agx_avd_vmap_find(void *vm, uint64_t va, struct agx_avd_ext *o, uint64_t *next);
/* the `mapped` callback of agx_avd_h264_build over a find function */
struct agx_avd_mapctx {
    agx_avd_find_fn find;
    void *ctx;
};
int agx_avd_mapped(void *mapctx, uint64_t va, uint64_t bytes);
/* status record from a frame's outcome: core status (AVD_ST_*), ack, the reply (NULL = none) */
void agx_avd_status_fill(struct agx_avd_status *s, uint32_t fence, uint64_t cookie, uint32_t refused_why, uint32_t core_st, uint32_t ack, const uint32_t *reply,
                         uint32_t seq, uint32_t decode_us);
/* the status VA rule: 8-aligned, the 64-byte record inside one 4 KiB page */
int agx_avd_status_va_ok(uint64_t va);

#endif
