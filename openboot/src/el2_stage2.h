/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Stage 2 of the EL1 guest: an identity map (IPA = PA) in 4 KiB-granule tables, and the execute-never
 * page that makes the guest's exception entry fault to EL2. Pure: the tables are plain memory the
 * caller owns, there is no MSR/MRS here and no TLB maintenance except the flush callback.
 */

#ifndef EL2_STAGE2_H
#define EL2_STAGE2_H

#include "ob_layout.h"
#include "types.h"

/* The DRAM window of this boot (ob_layout, from /chosen dram-base + dram-size; M5 Pro: 0x10000000000..0x10C00000000); everything below it is the
 * guest's MMIO, Device-nGnRE. The tables below are sized by a compile-time bound; ob_layout_resolve refuses a DRAM that does not fit it. */
#define EL2_S2_DRAM_BASE ((u64)ob_layout.dram_base)
#define EL2_S2_DRAM_END  ((u64)ob_layout.dram_end)
#define EL2_S2_MAX_DRAM_END 0x14000000000ULL /* 1.25 TiB: the largest DRAM end the static level-2 tables cover */

/* [0, 2 TiB) is 41 bits: four concatenated level-1 tables, VTCR_EL2.T0SZ 23. T6050 rejects L1 blocks. */
#define EL2_S2_L1_ENTRIES 2048
#define EL2_S2_TABLE_ENTRIES 512
#define EL2_S2_L2_TABLES (EL2_S2_MAX_DRAM_END >> 30) /* every mapped L1 entry has one table of 2 MiB blocks */
/* Level-3 tables for the 2 MiB blocks that hold an execute-never page or are split by a fault. */
#define EL2_S2_POOL_TABLES 16

/* The AArch64 vector table: 16 entries of 0x80 bytes. */
#define EL2_VECTOR_TABLE_SIZE 0x800

struct el2_s2 {
    u64 l1[EL2_S2_L1_ENTRIES] ALIGNED(SZ_16K); /* VTTBR_EL2 points here */
    u64 l2[EL2_S2_L2_TABLES][EL2_S2_TABLE_ENTRIES] ALIGNED(SZ_4K);
    u64 pool[EL2_S2_POOL_TABLES][EL2_S2_TABLE_ENTRIES] ALIGNED(SZ_4K);
    u64 (*extra)[EL2_S2_TABLE_ENTRIES]; /* tables after the static ones, el2_s2_set_pool; NULL for none */
    u32 extra_count;
    u32 pool_used; /* tables taken from the static ones and then the extra ones */
    void (*flush)(void); /* barrier and TLB invalidate; run between the break and the make of a split */
    /* Cleans [p, p + size) to the point of coherency and orders it (a walker that reads memory and not the writer's cache
     * sees the write); NULL for none. Set with el2_s2_set_clean. */
    void (*clean)(const void *p, u32 size);
    u64 vbar;            /* the vector table whose page is tracked, 0 for none */
    bool xn;             /* that page is execute-never now */
} ALIGNED(SZ_16K);

/* Builds the identity map with no page execute-never and returns the value for VTTBR_EL2 (VMID 0). */
u64 el2_s2_init(struct el2_s2 *s, void (*flush)(void));

/*
 * Recodes the fresh tables for HCR_EL2.FWB (FEAT_S2FWB), under which stage 2 can force write-back:
 * the 2 MiB blocks of [base, base + size) become Normal write-back whatever the guest's stage 1
 * says (the GOP shadow, which the debug core reads write-back), the rest of DRAM keeps the guest's
 * stage-1 attributes, and the MMIO below DRAM is Device-nGnRnE, the strictest type: no guest map
 * of it gets weaker than it is without FWB, but a guest nGnRE map (posted writes) becomes
 * non-posted, which a launch without the converter does not do. Whether any M5 MMIO (PCIe for M4
 * first) needs posted access, and so whether FWB MemAttr 0b0001 (nGnRE) is the better encoding, is
 * UNRESOLVED (observation); the encoding
 * stays as it is until then. Only whole DRAM blocks of tables nothing has split yet: false and
 * nothing changed otherwise. The caller sets FWB and flushes.
 */
bool el2_s2_force_wb(struct el2_s2 *s, u64 base, u64 size);

/*
 * Normal non-cacheable for the 2 MiB blocks of [base, base + size), for the GOP framebuffer the
 * guest writes and the display reads (call after force_wb, whose recode it matches; 0b0101 means
 * non-cacheable with and without FWB). Only whole DRAM blocks: false and nothing changed when
 * unaligned, empty, outside DRAM, or when any block there is split or unmapped. The caller flushes.
 */
bool el2_s2_force_nc(struct el2_s2 *s, u64 base, u64 size);

/*
 * Clears the block descriptors of [base, base + size) so the guest faults on any access (the DCP
 * pool). Same refusals as force_nc, so false and nothing written when any block is already
 * unmapped or split. The caller flushes (TLBI) before the guest runs.
 */
bool el2_s2_unmap(struct el2_s2 *s, u64 base, u64 size);

/* The guest can be given DRAM at addr. */
bool el2_s2_in_dram(u64 addr);

/*
 * A real guest vector entry, never the proxy itself. vbar is the guest's VBAR_EL1 as the guest
 * sees it (a kernel VA once Windows runs paged), vbar_ipa where that table lies in guest memory;
 * the table must be in the stage-2 DRAM map. *target is the entry at vbar, where the guest resumes.
 */
bool el2_s2_proxy_vector(u64 vbar, u64 vbar_ipa, u64 proxy_vbar, u32 vector, u64 *target);

/* The page address HPFAR_EL2 holds (FIPA, IPA [51:12]); the offset inside the page is not in it. */
u64 el2_s2_hpfar_ipa(u64 hpfar);

/* The IPA of va from the PAR_EL1 an AT S1E1R left, or 0 when the translation faulted (PAR.F). */
u64 el2_par_to_ipa(u64 par, u64 va);

/* Cleans after every table fill and every descriptor write of a split; el2_s2_init clears it. */
void el2_s2_set_clean(struct el2_s2 *s, void (*clean)(const void *p, u32 size));

/*
 * Adds count tables of 4 KiB (the caller's memory, 4 KiB aligned) after the static ones for splits.
 * el2_s2_init forgets them. Call it before the first split.
 */
void el2_s2_set_pool(struct el2_s2 *s, u64 (*tables)[EL2_S2_TABLE_ENTRIES], u32 count);

/*
 * The tables a map of a window of that size can need: one per 2 MiB block, and 64 more for the MMIO blocks and the DRAM
 * outside the window (image, heap, carveouts) that the guest touches. An empty pool is a fatal line, never a silent loop.
 */
u32 el2_s2_pool_tables_for(u64 window_size);

/*
 * A pool [base, base + size) is usable by EL2 while the guest runs: 4 KiB aligned, inside DRAM, below the guest window
 * [win_base, ...) and clear of OpenBoot's image [img_base, img_base + img_size).
 */
bool el2_s2_pool_fits(u64 base, u64 size, u64 win_base, u64 img_base, u64 img_size);

/*
 * Makes the 4 KiB page of ipa execute-never, or executable again, splitting the block it lies in
 * on the way (break-before-make: s->flush runs with the block invalid). False when ipa is outside
 * DRAM or the table pool is empty. The caller flushes after a change.
 */
bool el2_s2_set_xn(struct el2_s2 *s, u64 ipa, bool xn);

/* What el2_s2_split_at did to the 2 MiB block of ipa. */
enum el2_s2_split {
    EL2_S2_SPLIT_DONE,       /* the block (DRAM or MMIO) is 512 pages now, attributes kept */
    EL2_S2_SPLIT_ALREADY,    /* it was split before */
    EL2_S2_SPLIT_UNMAPPED,   /* no block there: unmapped, or no level-2 table */
    EL2_S2_SPLIT_POOL_EMPTY, /* a table was needed and none is left */
};

/*
 * Splits the 2 MiB block of ipa into 512 pages with the block's attributes, break-before-make: the block
 * is invalid while s->flush runs. An unmapped or already split ipa changes nothing. The caller serializes
 * the cores that use the map.
 */
enum el2_s2_split el2_s2_split_at(struct el2_s2 *s, u64 ipa);

/* The actual level-3 descriptor of ipa's page, or 0 while its block has not been split. */
u64 el2_s2_page_descriptor(struct el2_s2 *s, u64 ipa);

/*
 * The guest's VBAR_EL1 as EL2 reads it: the page of the table it tracked before is executable again
 * and the page of the new table execute-never. True when a descriptor changed. A vbar outside DRAM
 * is not tracked.
 */
bool el2_s2_track_vbar(struct el2_s2 *s, u64 vbar);

/* Takes the tracked page's XN away or puts it back, the tracked table staying the same. True when it changed. */
bool el2_s2_xn_vbar(struct el2_s2 *s, bool xn);

/* What a stage-2 instruction abort from the guest is, given the table that is execute-never now (0 for none). */
enum el2_s2_abort {
    EL2_S2_SYNC_VECTOR, /* the fetch of the first word of a synchronous entry of that table: ESR_EL1 describes the exception being taken */
    EL2_S2_VECTOR,      /* the fetch of the first word of an IRQ, FIQ or SError entry, whose ESR_EL1 is stale */
    EL2_S2_PAGE,        /* other code in the same page, including the rest of an entry the guest already started */
    EL2_S2_OTHER,       /* anything else: not ours */
    EL2_S2_ABORT_HOLE,  /* el2_s2_classify_at only: a data access to a page unmapped below DRAM (a real ANS or SART page) */
};

/* ESR_EL2, HPFAR_EL2 and FAR_EL2 of the abort. */
enum el2_s2_abort el2_s2_classify(u64 esr, u64 hpfar, u64 far, u64 xn_vbar);

/*
 * el2_s2_classify, or EL2_S2_ABORT_HOLE for a translation fault of a data access at a page below DRAM that the map has no
 * descriptor for (el2_s2_unmap_page): the only pages below DRAM that are unmapped. The caller holds the stage-2 lock, a split
 * makes the block's descriptor invalid for a moment.
 */
enum el2_s2_abort el2_s2_classify_at(struct el2_s2 *s, u64 esr, u64 hpfar, u64 far, u64 xn_vbar);

/*
 * Removes the stage-2 descriptor of the 4 KiB page of ipa below DRAM, splitting its 2 MiB block to pages first (the other pages
 * keep their attributes). 1 when it was mapped, 0 when it was unmapped before (the page is unmapped afterwards either way), -1 for a
 * page in or above DRAM or when the split finds no table left. The caller flushes (TLBI) before the guest runs.
 */
int el2_s2_unmap_page(struct el2_s2 *s, u64 ipa);

/*
 * Removes [base, base + size) of DRAM from the map, to the page: for the regions the memory controller keeps from the application
 * processor, which no guest access can read (an external abort and a bus error) and which must not be reachable by a speculative one
 * either. A 2 MiB block wholly inside loses its descriptor; a block the range covers in part is split and loses its pages inside the
 * range, the others keeping the block's attributes. Blocks and pages unmapped before stay so. Returns the 4 KiB pages unmapped now,
 * or -1: base or size not 4 KiB aligned, an empty range, one not wholly in DRAM, or no table left for a split (what was unmapped
 * before the failure stays unmapped). The caller flushes (TLBI) before the guest runs.
 */
int el2_s2_unmap_range(struct el2_s2 *s, u64 base, u64 size);

/* el2_s2_unmap_ans: nothing was unmapped (a node missing from the ADT, or no table left for a split). */
#define EL2_S2_ANS_FAILED 0xffffffffu
/* One range el2_s2_unmap_ans_report is about to unmap, rounded outward to 4 KiB; shared is the name of another child of /arm-io
 * whose reg overlaps it, NULL for none. */
typedef void (*el2_s2_ans_report_fn)(void *ctx, u64 base, u64 size, const char *shared);
/*
 * NVME_MED: unmaps every page of every reg of /arm-io/ans and /arm-io/sart-ans, rounded outward to 4 KiB (a page another node
 * also uses is unmapped anyway and reported). Returns the pages unmapped now, or EL2_S2_ANS_FAILED; a failure leaves pages
 * unmapped that were, the launch must not go on. Only the children of /arm-io are compared for sharing. report may be NULL.
 */
u32 el2_s2_unmap_ans_report(struct el2_s2 *s, const void *adt, el2_s2_ans_report_fn report, void *ctx);
u32 el2_s2_unmap_ans(struct el2_s2 *s, const void *adt);

/* USBPT: reg[0] and reg[1] of /arm-io/dart-usb<N> for every N in the bit mask `ports`, unmapped from the guest (never reg[2] or reg[3]: the shared
 * blocks). Returns the pages unmapped now, or EL2_S2_ANS_FAILED (a node or a page missing). The caller flushes. */
u32 el2_s2_unmap_usbpt_dart(struct el2_s2 *s, const void *adt, u32 ports);
/* The same, reporting every range before it is unmapped (AGX_GUEST's launch gate lists them); report may be NULL (then it is el2_s2_unmap_usbpt_dart). */
u32 el2_s2_unmap_usbpt_dart_report(struct el2_s2 *s, const void *adt, u32 ports, el2_s2_ans_report_fn report, void *ctx);
/* dart-usb<drd> exists, has a reg[1], and no other child of /arm-io has a reg overlapping its reg[0] or reg[1] pages. */
bool el2_s2_usbpt_dart_private(const void *adt, u32 drd);
/* The first max_reg register blocks (max_reg < 0: all) of /arm-io/<name> leave the guest's stage 2: the pages unmapped, or EL2_S2_ANS_FAILED (node missing, a page could not be unmapped). TB_SVC_PWR launch. */
u32 el2_s2_unmap_named(struct el2_s2 *s, const void *adt, const char *name, int max_reg);
/* The descriptor that translates ipa (a 2 MiB block, or a page of a split block) is valid. The caller holds the stage-2 lock. */
bool el2_s2_ipa_mapped(struct el2_s2 *s, u64 ipa);

/* What a stage-2 fault from the guest is, from its ESR_EL2. */
enum el2_s2_fault {
    EL2_S2F_ADDRSIZE,    /* address size fault, any level */
    EL2_S2F_TRANSLATION, /* translation fault, any level */
    EL2_S2F_OTHER,       /* anything else, including aborts that are not from a lower EL */
};

/* Instruction and data aborts from a lower EL: FSC 0b0000xx is an address size fault, 0b0001xx a translation fault. */
enum el2_s2_fault el2_s2_fault_kind(u64 esr);

/*
 * Bookkeeping for the translation faults of one vCPU on descriptors that are valid: the same ipa may be
 * retried EL2_S2_RETRY_MAX times in a row.
 */
#define EL2_S2_RETRY_MAX 16
struct el2_s2_retry {
    u64 ipa;
    u32 count;
};

/* True while ipa has been retried fewer than EL2_S2_RETRY_MAX times in a row; another ipa starts the count over. */
bool el2_s2_retry_ok(struct el2_s2_retry *r, u64 ipa);
/* Forgets the count and the ipa; the vCPU's CNTHP tick calls it, so sixteen retries hours apart never add up to a loop. */
void el2_s2_retry_reset(struct el2_s2_retry *r);

/* What the guest map does about one fault (el2_s2_react). */
enum el2_s2_reaction {
    EL2_S2R_NOT_MINE,   /* not a fault the map can answer: the abort goes its way */
    EL2_S2R_SPLIT,      /* an address size fault at level 2 on a block: it is pages now, the guest retries */
    EL2_S2R_RETRY,      /* the descriptor is valid, within the bound: the guest retries (a translation fault, or an
                           address size fault at level 2 on a block another vCPU has split) */
    EL2_S2R_RETRY_LOOP, /* the same ipa retried again past the bound */
    EL2_S2R_ON_PAGE,    /* an address size fault at level 3: the page descriptor itself is refused, nothing to split */
    EL2_S2R_ABOVE_BLOCK, /* an address size fault at level 0 or 1: a table descriptor is refused, a split cannot help */
    EL2_S2R_POOL_EMPTY, /* an address size fault whose block cannot be split: no table left */
};

/*
 * The answer to a fault from the guest at ipa (HPFAR_EL2's address). It goes by the level in the FSC. An address
 * size fault at level 2 splits the block, or retries when the entry is a table already; at level 3 it is ON_PAGE,
 * at level 0 and 1 ABOVE_BLOCK. A translation fault is retried while the descriptor is valid. A fault on an ipa
 * nothing maps, and every other kind of fault, is not the map's. The caller holds the stage-2 lock: a split makes the
 * descriptor invalid for a moment.
 */
enum el2_s2_reaction el2_s2_react(struct el2_s2 *s, struct el2_s2_retry *r, u64 esr, u64 ipa);

#endif
