/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* m1b memory-model choice (MEMORY-MODEL.md sections 5 and 6, "Implementation m1b"): everything the WDDM glue needs for the registry value MemModel that is NOT a WDK type, so the host tests can run it:
 *  - the three models (0 = physical addressing as before, 1 = GpuMmu with the 3-level layout that mirrors the UAT, 2 = GpuMmu with 2 levels) as plain numbers (agx_mm_model_get, agx_mm_root_size);
 *  - the paging-buffer log (agx_pblog): every BuildPagingBuffer operation of the hardware run is described by one agx_pb_rec and formatted into one line; the first AGX_PBLOG_FIRST of each operation type are
 *    logged, later ones only counted, and agx_pblog_summary prints the counters. The first AGX_PBLOG_PLOG of each type go to the P-LOG page ("agxkmd: pb ..."), all of them to the extended log ("agxkmd-pb: ...",
 *    which the glue keeps out of the 80-record P-LOG page);
 *  - the CPU-only software page table of the system paging process (agx_swpt): VidMm gives that process 4 KB entries that never reach the UAT; the KMD executes TRANSFER_VIRTUAL / FILL_VIRTUAL itself through it.
 * Pure C, no WDK types. The numbers of the models are design choices; what dxgkrnl accepts is the hardware question these knobs exist for. */
#ifndef AGX_MMMODEL_H
#define AGX_MMMODEL_H

#include "agx.h"
#include "agx_ptxlat.h"

#define AGX_MM_MODEL_PHYS 0u
#define AGX_MM_MODEL_GPUMMU3 1u
#define AGX_MM_MODEL_GPUMMU2 2u
#define AGX_MM_SEG_ID 1u                 /* the one local segment */
#define AGX_MM_SEG_SET 1u                /* segment set {1}: bit (id - 1) */
#define AGX_MM_PAGE64 0x10000u
#define AGX_MM_PTE_BYTES 8u              /* the size of one entry of our placeholder tables: a declared number, the tables are never read */
#define AGX_MM_PAGING_VA_BYTES (1ull << 30) /* the system paging process's address space (1 GiB: [doc], not verified for this build) */
#define AGX_MM_SEG_GPU_BASE 0x1000000000ull /* BaseAddress given to VidMm for segment 1 (a 64 KB-aligned number; the KMD maps it to the real backing) */

struct agx_mm_level_desc {
    unsigned index_bits, segment_id, paging_segment_id, size_bytes, align_bytes; /* DXGK_PAGE_TABLE_LEVEL_DESC */
};

struct agx_mm_model {
    unsigned model;          /* AGX_MM_MODEL_* */
    _Bool gpummu;            /* 0: physical addressing, no VA caps at all */
    unsigned va_bits;        /* VirtualAddressBitCount */
    unsigned levels;         /* PageTableLevelCount */
    unsigned leaf64_bytes;   /* LeafPageTableSizeFor64KPagesInBytes */
    _Bool root_resizable;    /* 2 levels: the root size comes from GetRootPageTableSize */
    struct agx_mm_level_desc lv[3]; /* lv[0] = leaf, lv[levels - 1] = root */
};

/* AGX_MM_MODEL_* -> description; returns 0 (and a zeroed *m) for a value that is not a model */
_Bool agx_mm_model_get(unsigned model, struct agx_mm_model *m);
/* GetRootPageTableSize: `requested` = NumberOfPte as VidMm passed it. *entries = the entry count to answer, return = bytes (a multiple of 4096). 3-level: the fixed root (64 entries, padded to one CPU page). 2-level: the
 * requested count (all of the VA bits' worth when 0), rounded up to whole CPU pages. */
unsigned agx_mm_root_size(const struct agx_mm_model *m, unsigned requested, unsigned *entries);

/* ---- paging-buffer log ------------------------------------------------------------------------------------------------------------------------ */
#define AGX_PBLOG_TYPES 32u  /* DXGK_BUILDPAGINGBUFFER_OPERATION values 0 .. 31 (the header defines 0 .. 25) */
#define AGX_PBLOG_FIRST 64u  /* per type: the first N are logged, the rest counted */
#define AGX_PBLOG_PLOG 3u    /* per type: the first N also go to the P-LOG page */

struct agx_pblog {
    uint32_t count[AGX_PBLOG_TYPES]; /* operations seen per type, logged or not */
    uint32_t other;                  /* operation values >= AGX_PBLOG_TYPES */
};

struct agx_pb_rec {
    unsigned op;                 /* the raw operation value */
    unsigned multipass;          /* MultipassOffset */
    /* UPDATE_PAGE_TABLE */
    unsigned level, start_index, num, flags;  /* flags = the raw DXGK_UPDATEPAGETABLEFLAGS word */
    unsigned update_mode;        /* UpdateMode (raw enum) */
    _Bool use64k, repeat, initial, notify_evict, system_proc;
    uint64_t first_pte_va;       /* FirstPteVirtualAddress */
    uint64_t pte_flags0, pte_addr0, pte_flags_n, pte_addr_n; /* raw DXGK_PTE words of the first and the last entry (PageAddress as received: PFN or byte address is exactly what the run decides) */
    uint64_t table_addr, table_addr1; /* PageTableAddress union, raw 2 x 64 bits (CpuVirtual / GpuPhysical {SegmentId, SegmentOffset} / GpuVirtual overlay) */
    _Bool have64;                /* pPageTableEntries64KB non-NULL */
    /* transfers / fills / everything else */
    unsigned seg_src, seg_dst, xflags, fill_pattern;
    uint64_t addr_src, addr_dst; /* segment addresses or virtual addresses, raw */
    uint64_t size, offset;
    void *h;                     /* DISPLAY.md 19 (132): the operation's hAllocation (NULL when it has none), printed by agx_pblog_emit_disp */
};

void agx_pblog_init(struct agx_pblog *l);
/* the 1-based ordinal of this operation within its type, bumping the counter */
unsigned agx_pblog_note(struct agx_pblog *l, unsigned op);
const char *agx_pb_op_name(unsigned op);
/* Log one operation: nothing after the first AGX_PBLOG_FIRST of its type. Returns 1 when a line was written. Line format (also the contract of the host test):
 *   "agxkmd[-pb]: PB <op> <name> #<n> mp=<m> ..." with, for UPDATE_PAGE_TABLE (op 11),
 *   "lvl=<l> proc=<sys|usr> mode=<m> start=<s> num=<n> flags=0x<raw> (64k=<b> rep=<b> init=<b> evict=<b>) va=0x<first_pte_va> tbl=0x<raw0>:0x<raw1> e0=<flags>:<addr> eN=<flags>:<addr> p64=<b>";
 * for the transfer / fill family: "seg <src>-><dst> src=0x.. dst=0x.. size=0x.. off=0x.. fill=0x.. xf=0x..". "agxkmd:" for the first AGX_PBLOG_PLOG of the type, else "agxkmd-pb:". */
_Bool agx_pblog_emit(agx_os *os, struct agx_pblog *l, const struct agx_pb_rec *r);
/* DISPLAY.md 19 (132): the same line for a display-relevant operation (a primary, a panel-sized surface, a scan-out guard hit), never capped: "agxkmd: PB-disp <op> <name> #<n> h=<ptr> ..." */
void agx_pblog_emit_disp(agx_os *os, struct agx_pblog *l, const struct agx_pb_rec *r);
/* "agxkmd: PB totals: op0 ..." one line per call with the non-zero counters */
void agx_pblog_summary(agx_os *os, const struct agx_pblog *l);

/* ---- software table of the system paging process ---------------------------------------------------------------------------------------------- */
struct agx_swpt {
    agx_os *os;
    uint64_t *pa;                 /* per 4 KB page of the process's VA space: the physical address, 0 = invalid */
    uint64_t entries, va_bytes;
    const struct agx_xl_seg *seg; /* segment table as in agx_xl_ctx */
    unsigned nseg;
    _Bool addr_is_pfn;
    uint64_t n_upd, n_valid, n_inval, n_refused;
};
agx_status agx_swpt_init(struct agx_swpt *t, agx_os *os, uint64_t va_bytes, const struct agx_xl_seg *seg, unsigned nseg, _Bool addr_is_pfn);
void agx_swpt_free(struct agx_swpt *t);
/* Apply a leaf UPDATE_PAGE_TABLE (level 0; 4 KB or 64 KB entries; the 64 KB ones become 16 consecutive 4 KB entries). Upper levels: counted, AGX_OK. Refusals: AGX_EINVAL (no VA, VA outside the space, unknown
 * segment, address outside it), the entries before the bad one stay applied. */
agx_status agx_swpt_update(struct agx_swpt *t, const struct agx_xl_upd *u);
/* physical address (byte) of va, 1 when mapped */
_Bool agx_swpt_lookup(const struct agx_swpt *t, uint64_t va, uint64_t *pa);

#endif
