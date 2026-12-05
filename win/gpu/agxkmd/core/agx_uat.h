// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* GPU MMU (UAT) of the AGX G17X: GPTBAT + one address space of 16 KiB pages.
 *
 * Source of every hardware fact: driver notes via
 * (D = the observed behaviour, R = index/registers.tsv). The Asahi notes
 * (web-asahi-agx.md §2) lend names only (TTB, bank); where they disagree with the observation the observation wins.
 *
 * Geometry (D:444 [PROVEN]): VA bit 42 = bank, VA[41:36] = root (PCE) index, VA[35:25] = PDE index,
 * VA[24:14] = PTE index, VA[13:0] = offset in a 16 KiB page. The GPTBAT holds one 16-byte record per
 * context (D:445); qword 0 names the bank-0 root, qword 1 the bank-1 root (D:1257-1264 [PROVEN], disasm
 * of mapTaskIdIntoGPTBAT; supersedes the "same root PA" reading of D:445). Each bank has its own 64-entry
 * root (D:1270-1273: this+0x30 bank 0, this+0x70 bank 1), so a VA with bit 42 set walks a different root.
 *
 * PTE: leaf = (pa & 0x3ffffffc000) | template, template = base | p6 << 2 | p2 << 6 | p3 << 53 | p4 << 54 | 1 << 55
 * with base 0xc03 (bank 0) or 0x403 (bank 1); p2/p3/p4 come from kDPRRIndexLookup[(opt >> 8 & 3) | (opt & 3) << 2]
 * (opt = the kext's options word) and p6 from options bit 2 (-> 1) else bit 3 (-> 2)  (D:1093-1100, D:1156-1191
 * [PROVEN bits]; bit 55 is 0x0080000000000000). The encoder reproduces every
 * leaf template of the observation table (D:1185-1190) from one fixed options word per class; test_uat.c asserts each
 * template, bank 0 and bank 1, as a literal. Which kext call site each class belongs to is INFERRED where noted;
 * the bit patterns are PROVEN. Block descriptors are never emitted (D:1254: the kext has none; hardware acceptance
 * UNRESOLVED). agx_uat_tlb_invalidate (the unmap path) stays UNRESOLVED; agx_uat_attach issues the one invalidate the observation
 * proves, the setClientContextID one (flags 0).
 *
 * UAT_CFG / ownership (D:1214-1243, section 23 D:1929-2066): agx_uat_program mirrors the kext guard. 0xd08000 zero = the full
 * kext sequence (setupMMUConfig), the driver's own GPTBAT and 0x80d8 included. Nonzero = iBoot owns the MMU: it stays
 * enabled, no config register and not 0xd0802c is written (live replace of the root or a disable/reprogram is UNPROVEN,
 * D:2041-2050); agx_uat_attach adopts iBoot's GPTBAT (the table at 0xd0802c << 14), writes the context record into it and
 * issues the per-context 0xd08030 invalidate with flags 0 (D:2051-2057). */
#ifndef AGX_UAT_H
#define AGX_UAT_H

#include <stdbool.h>
#include "agx.h"

#define AGX_UAT_PAGE 0x4000ULL        /* 16 KiB granule                    D:443 [PROVEN] */
#define AGX_UAT_ROOT_ENTRIES 64       /* VA[41:36], 512-byte root per bank  D:444 [PROVEN] */
#define AGX_UAT_TABLE_ENTRIES 2048    /* VA[35:25] and VA[24:14]           D:444 [PROVEN] */
/* 16 KiB GPTBAT / 16-byte record; 0xd08004 = 0x3ff  D:422 [value PROVEN, meaning INFERRED] */
#define AGX_UAT_NCTX 1024
#define AGX_UAT_VA_BITS 43            /* per-context VA                    D:444 [PROVEN] */
#define AGX_UAT_PA_MASK 0x3ffffffc000ULL /* PTE output address, bits 41:14  D:448, D:454 [PROVEN] */

/* The context whose GPTBAT record agx_uat_program installs. The observation only bounds ctx below 1024
 * (D:513 [INFERRED]); whether the firmware needs its address space at a particular context is
 * UNRESOLVED (settled by a observation pass on AGXUAT::getFirmwareAddressSpaceHandle 0xc01ef0, D:535). */
#define AGX_UAT_CTX_FW 0

/* A leaf class: the options word the kext's doMap hands encodePTEFlags. Templates are for bank 0; bank 1 (VA bit 42)
 * replaces base 0xc03 by 0x403 and agx_uat_map derives it from gpu_va. Every class is "PROVEN bits"; the class names
 * and the call-site association are INFERRED (D:1185-1190). */
enum agx_uat_class {
    /* (a) mapWithAddress, upper VA band, firmware-style fixed mappings: options 0x108 -> t = 0, p6 = 2 (bit 3), bit 55.
     * 0x0080000000000c0b (bank 1 0x008000000000040b)                                       D:1156-1175, D:1185 */
    AGX_UAT_CLASS_FW = 0,
    /* (a-neg) the same in the kext's negative-VA band ((VA + 0x3e000200000) >> 21 < 0xc2b): options 0x109 -> t = 1 adds
     * bit 53. 0x00a0000000000c0b (bank 1 0x00a000000000040b). The driver's firmware buffers sit in the upper band, so no
     * call site uses it                                                                    D:1186, D:1196-1212 */
    AGX_UAT_CLASS_FW_NEG,
    /* (b) mapInThisGart default shared read-write: options 0x003 -> t = 6, bits 7:6 = 01, bit 54, bit 55.
     * 0x00c0000000000c43 (bank 1 0x00c0000000000443)                                       D:1187 */
    AGX_UAT_CLASS_SHARED_RW,
    /* (b') the same with options bit 8: options 0x103 -> t = 7 adds bit 53. 0x00e0000000000c43 (bank 1
     * 0x00e0000000000443)                                                                   D:1188 */
    AGX_UAT_CLASS_SHARED_RW_B8,
    /* (d) cacheable normal, mapInThisGart with p5 = 1: options 0x100 -> t = 0, p6 = 0, bit 55. 0x0080000000000c03
     * (bank 1 0x0080000000000403)                                                           D:1190 */
    AGX_UAT_CLASS_NORMAL,
    /* FW_MMIO (AU4-3: flags 0x7 PROVEN for region 17 (configureDevice:433 flag word 2, mapping flag 1, md direction storage); the AU2-5 owner
     * decision is not needed for the class): options 0x007, the firmware register window (region 17); bank 0 0x00c0000000000c47, bank 1 0x00c0000000000447. The bits are
     * PROVEN on the AGXUAT path (VR2 Q1 2.6) and on the SPTM path (VR2 Q3, agx_uat_pte_live of flags 0x7); that createFWPIOMapping(range 10,
     * flag 1) maps with flags 0x7 is PROVEN by VR4 Q4 (this supersedes the earlier INFERRED 0x005 reading).
     * The bank-1 nG (bit 11 clear) is the driver's bank rule, the SPTM's own nG writer is UNRESOLVED (HWQ-A18 add. 4, 5). No caller maps with it
     * yet (the 'fw-regwin' stop of agx_bringup stays).                                  VR2 Q1/Q3 [bits PROVEN, flags PROVEN (VR4 Q4)] */
    AGX_UAT_CLASS_FW_MMIO,
    /* FWBUF_RO: options 0x009 (flags 0x9), createFWGPUMapping(md, 0, 8) and makeFWMapping(perm 0, caching 0); bank 0 0x0080000000000c4b, bank 1
     * 0x008000000000044b. The flags are PROVEN by replay of the kext's own arithmetic (VR3 Q1; asm AGXSecureMemoryMap::init <kext address>-
     * 0xbebdcc, mapInThisGart 0xbecdf4-0xbece8c, getUATOptions 0xbec030-0xbec0a4) and the leaf by agx_uat_pte_live (SPTM table at file 0x168d0);
     * "RO" is the Asahi name (pgtable.rs:76-128, older SoCs), INFERRED. The driver's options encoder gives the same leaf for options 0x009
     * (dprr_index_lookup[4] = 4, p6 = 2 from bit 3). map_fw maps CFG, RECORD and BLOCK with it (AU4-3, R-VR3-1 decided by VR4 Q3).   VR3 Q1 [flags PROVEN, name INFERRED] */
    AGX_UAT_CLASS_FWBUF_RO,
    /* FWBUF_RW (AU4-3: md direction 3 or 7 PROVEN (initInner | 0x100023, initWithOptions store), flags 0xb; used by map_fw for T2): options 0x00b (flags 0xb), makeFWMapping(perm 1, caching 0) (the MemDesc ring, ba83a8:141-153); bank 0 0x00c0000000000c4b, bank 1
     * 0x00c000000000044b. Flags PROVEN by replay for md direction 1 and 3 (direction 2 gives 0x9); md direction 3 or 7 (VR4 Q3); the
     * replay tests only direction == 2, so flags 0xb hold; "RW" INFERRED. map_fw maps T2 with it (AU4-3).   VR3 Q1 [flags PROVEN, name INFERRED] */
    AGX_UAT_CLASS_FWBUF_RW,
    /* GPU_RW: what the GPU hardware itself may read and write through context 0 (the KSM kick and completion queues). The kext maps them into
     * getGPUTask() with options 0x600000085 / 0x600000087: range 6, table byte b = 0, so getUATOptions gives flags 0x308 (kext,
     * mapInThisGart kext, commit kext [PROVEN, 363.3.1]) and the leaf is written by the SPTM, not by the kext's
     * encodePTEFlags: agx_uat_pte_live(pa, 0x308) = permission index 0xa, bank 0 0x00c0000000000c8b, bank 1 0x00c000000000048b. The kext's own
     * lookup table gives index 0 for the same flags (class FW), and hardware answers that with "No Access" for requestor gKSM_DSFR (runs
     * gpu-real-m3e / -m3f8, fault 0x2c81b619 decoded by getMMUFaultInfo kext); so does index 6 (SHARED_RW). iBoot's 0xd08014/18
     * word 0x3680d8 read as 2 bits per index (bit 0 read, bit 1 write) gives 0 for indices 0 and 6 and 3 for index 0xa [INFERRED reading, it
     * fits both faults]. Not a slot-2 class. */
    AGX_UAT_CLASS_GPU_RW,
    /* GPU_RW_CACHED (CACHEMAP, RE-ANSWER-NATIVEPERF Q1/Q4 section 1.5 C1): the same as GPU_RW with flags 0x300: bits 0, 1, 8, 9 are equal, so the SPTM permission index is 0xa
     * as before, but bit 3 (not cacheable) is clear and the leaf's AttrIndx is 0 (cacheable) instead of 2. This is the attribute the kext uses for a mapping whose options bit 41 is set
     * (its firmware data T1/E4). Bank 0 0x00c0000000000c83, bank 1 0x00c0000000000483. ONLY for UMD / user allocations (agx_xl_set_user_cached, registry / runtime knob UatUserCached);
     * every firmware- or ASC-facing buffer (KSM queues, headers, stamps, FWBUF_*) stays on GPU_RW / FWBUF_*: the ASC's private data cache is not coherent (RE Q1 1.1, C3). [leaf PROVEN
     * by agx_uat_pte_live; that the hardware accepts it and the firmware tolerates a GPU-cached user buffer is UNPROVEN: test T1-a/T1-b/T1-c] */
    AGX_UAT_CLASS_GPU_RW_CACHED,
    AGX_UAT_CLASS_COUNT,
    /* (c) "device/uncached" (attribute index 2, PTE bit 3) is bit-identical to (a): the kext maps its own firmware and
     * shared buffers with attribute index 2, there is no (a)/(c) distinction in the PTE. "Device" is INFERRED.
     * Flags 0x10c (bit 2 as well, 0x...0c0f) is unreachable from getUATOptions and not encoded   D:1189, D:1192-1195 */
    AGX_UAT_CLASS_DEVICE = AGX_UAT_CLASS_FW,
};

struct agx_uat {
    agx_os *os;
    /* S1-B: the EXCLUSIVE end of Windows-owned RAM, copied from agx_dev.winram_top by bring-up (0 =
     * not supplied, the checks stay off, see core/agx_winram.h). Every page-table page allocated
     * here passes agx_winram_check before it enters the tables. */
    uint64_t winram_top;
    uint64_t *gptbat; /* 16 KiB, AGX_UAT_NCTX records of two qwords            D:403-405, D:445 */
    uint64_t gptbat_pa;
    /* per bank (VA bit 42): a 16 KiB page whose first 512 bytes are the 64 PCEs  D:409, D:513, D:1270. Both are
     * allocated by agx_uat_init, as the kext maps both banks of the firmware UAT before setClientContextID in the
     * observed paths (D:1276, D:1344 item 4 [INFERRED]). */
    uint64_t *root[2];
    uint64_t root_pa[2];
    /* CPU access to the physical page of iBoot's GPTBAT for agx_uat_attach; the core maps no physical memory itself. Set by
     * the OS glue after agx_uat_init (which leaves both NULL) and before agx_uat_program. map_phys returns a read/write
     * mapping of `bytes` at pa, or NULL. unmap_phys is where the stores made through the mapping become visible to the
     * GPU (cache maintenance and barrier, the kext's DMB, D:1984) and then releases it; the core calls it before the
     * invalidate. Neither is called on the iBoot-disabled path. */
    void *(*map_phys)(agx_os *os, uint64_t pa, size_t bytes);
    void (*unmap_phys)(agx_os *os, void *va, size_t bytes);
    /* CPU-side mirrors of the tables behind root[b][i] and pde[b][i][j] (the kext keeps the same, D:455) */
    uint64_t *pde[2][AGX_UAT_ROOT_ENTRIES];
    uint64_t **leaf[2][AGX_UAT_ROOT_ENTRIES];
    /* Set by bring-up right before agx_asc_start; never cleared while the firmware may run. While set the address space is
     * grow-only: agx_uat_unmap changes nothing and returns AGX_EUNRESOLVED and agx_uat_map refuses to replace a valid leaf, because no TLB invalidate that reaches the GPU
     * translation caches is proven (K-02/K-03, Ruling D-11). */
    bool fw_live;
    /* Plan AU4-4 (U-13b, U-13c): the shared L2 page (gfx-shared-l2-region-base, the page the firmware CPU's TTBR1 root entry 2 names) as the
     * CPU sees it (AGX_UAT_SHL2_ENTRIES qwords) and its PA. agx_uat_init leaves both 0; bring-up sets them from params.shl2_pa with map_phys,
     * only after its "shared-l2" pre-check passed. While either is unset a map into slot 2 is AGX_EUNRESOLVED and writes nothing. */
    uint64_t *shl2;
    uint64_t shl2_pa;
    /* CPU views and PAs of the L3 pages this driver linked into shl2, indexed by the shared-L2 index (each one 16 KiB page of AGX_UAT_SHL2_ENTRIES
     * slots), allocated at the first slot-2 map; NULL = none yet. The L3 pages stay with the other UAT tables (the glue's). */
    uint64_t **shl2_l3;
    uint64_t *shl2_l3_pa;
};

agx_status agx_uat_init(struct agx_uat *uat, agx_os *os);
/* Two VA forms (plan AU4-4):
 * - gpu_va below 2^43 (the UAT's own VA, D:444): the driver's ctx-0 tables; the bank (p1) comes from gpu_va bit 42; AGX_EINVAL for an unknown
 *   class, and for a class with slot-2 flags (agx_uat_slot2_flags != 0: SHARED_RW, FWBUF_RW, FWBUF_RO, FW_MMIO) in bank 1 (firmware-visible memory
 *   lives in slot 2, which the firmware CPU reaches only through the shared L2). A range touching bank 1 root entry 2 ([0x42000000000,
 *   0x43000000000), the 43-bit form of slot 2) is AGX_EUNRESOLVED with nothing written: the driver never writes that root entry (whether the GPU's
 *   ctx 0 needs it is UNRESOLVED, HWQ-A25 addendum 1).
 * - gpu_va in the firmware CPU's slot 2 (agx_fwcpu_va_ok(gpu_va, 1), the sign-extended form 0xfffffc2...): [gpu_va, gpu_va + len) must lie in
 *   slot 2 and cls must have slot-2 flags (else AGX_EINVAL). Needs uat->shl2 and uat->shl2_pa (else AGX_EUNRESOLVED, nothing allocated). Every
 *   shared-L2 entry of the range is checked first: an entry that is neither zero nor the driver's own descriptor gives AGX_EUNRESOLVED with
 *   nothing written or allocated for the whole range (an Apple-owned entry is never changed). Then the missing L3 pages are allocated
 *   (AGX_ENOMEM, nothing linked, when one cannot be had or its PA is not below 2^41), linked into the zero entries with agx_uat_shl2_link, and
 *   the leaves written as agx_uat_pte_live(pa, agx_uat_slot2_flags(cls), bank 1). The driver's bank-1 root entry 2 is not written.
 * Both forms: while fw_live is set, a range that holds any valid leaf is refused with AGX_EUNRESOLVED, nothing written and no table allocated
 * (grow-only, Ruling D-11); AGX_EINVAL checks come first. */
agx_status agx_uat_map(struct agx_uat *uat, uint64_t gpu_va, uint64_t pa, uint64_t len, enum agx_uat_class cls);
agx_status agx_uat_map_replace(struct agx_uat *uat, uint64_t gpu_va, uint64_t pa, uint64_t len, enum agx_uat_class cls); /* like agx_uat_map, but valid leaves may be replaced while fw_live (the caller invalidates) */
/* Clears the leaves of [gpu_va, gpu_va + len) (either VA form; slot 2: AGX_EINVAL unless the range lies in slot 2). Tables stay, an L3 page
 * stays linked into the shared L2. AGX_EUNRESOLVED, nothing changed, while fw_live (Ruling D-11). */
agx_status agx_uat_unmap(struct agx_uat *uat, uint64_t gpu_va, uint64_t len);
/* 1 when a page of [gpu_va, gpu_va + len) holds a valid leaf (not for slot-2 VAs); nothing is written */
_Bool agx_uat_any_mapped(struct agx_uat *uat, uint64_t gpu_va, uint64_t len);
/* the PA a valid leaf maps gpu_va's page to (bits 41:14), 0 when the page has no valid leaf (no table is made); a slot-2 VA is looked up in the driver's L3 pages of the shared L2 */
uint64_t agx_uat_leaf_pa(struct agx_uat *uat, uint64_t gpu_va);
/* The SPTM flags word a slot-2 leaf of cls carries (plan AU4-4; per-buffer kext flags PROVEN, design round-4 A.3): SHARED_RW 0x3 (T1, E4),
 * FWBUF_RW 0xb (T2), FWBUF_RO 0x9 (CFG, RECORD, BLOCK), FW_MMIO 0x7 (region 17); 0 for every other class (not allowed in slot 2). Each is the
 * options word of the class, so agx_uat_pte_live(pa, flags, b) == agx_uat_pte_encode(pa, cls, b). Pure. */
uint32_t agx_uat_slot2_flags(enum agx_uat_class cls);
/* Before the firmware is live: every shared-L2 entry this driver linked goes back to zero, but only while it still holds the driver's own
 * descriptor (a load, then a store of 0, a full-system DSB and a read-back, no compare-and-swap on the no-cache view, A8-SWITCH; an entry
 * somebody changed is left as it is and logged: a value that is not the driver's at the load; a foreign store between the load and our store of 0 is overwritten (pre-live only, no compare-and-swap); a store after ours is seen by the read-back), and the driver forgets the L3 page (the page itself
 * stays allocated with the other UAT tables, the glue's). Bring-up teardown calls it before the L3 pages can be freed, so the shared page never
 * names freed memory. AGX_EUNRESOLVED, nothing written, while fw_live (an L3 page this driver linked is never unlinked while the firmware may run);
 * AGX_EINVAL for NULL; AGX_OK otherwise (also with no view or nothing linked). */
agx_status agx_uat_shl2_unlink_all(struct agx_uat *uat);
/* the GPTBAT record words naming this address space under ctx: word 0 = bank-0 root, word 1 = bank-1 root
 * (D:1263-1264 [PROVEN]) */
uint64_t agx_uat_ttb(const struct agx_uat *uat, unsigned ctx);
uint64_t agx_uat_ttb1(const struct agx_uat *uat, unsigned ctx);
/* 0 only for a pa outside the 42-bit, 16 KiB-aligned field (isPhysicalAddressValid, D:454) or an unknown class */
uint64_t agx_uat_pte_encode(uint64_t pa, enum agx_uat_class cls, bool bank1);
/* false for anything agx_uat_pte_encode cannot have produced; (a) and (c) are the same class, reported as AGX_UAT_CLASS_FW */
bool agx_uat_pte_decode(uint64_t pte, uint64_t *pa, enum agx_uat_class *cls, bool *bank1);
/* The SPTM MAP_CONTINUE leaf composition as pure code (VR2 Q3, SPTM vendor monitor code, 0xb9008-0xb9080, 0xb9a98-0xb9ab4, table bytes at SPTM
 * file 0x168d0 [PROVEN]): leaf = pa | aw | ((T >> 2) & 3) << 6 | (T & 3) << 53 | 1 << 10 | (ng ? 1 << 11 : 0) | 1 << 55, with ng = !bank1 (the
 * driver's bank rule, Ruling VR2 3; the SPTM takes nG from the context type, writer UNRESOLVED). AGX_EINVAL: pa outside AGX_UAT_PA_MASK, out == NULL,
 * or a flags word the SPTM refuses (bits outside 0x000f030f, or attribute-table code 0xff); *out is untouched on failure. Pure, no caller maps
 * with it. */
agx_status agx_uat_pte_live(uint64_t pa, uint32_t flags, bool bank1, uint64_t *out);
/* AGXSecureMemoryMap::init + getUATOptions + the mapInThisGart post-masks as pure code (VR3 Q1, asm <kext address>-0xbebdcc, 0xbecdf4-0xbece8c,
 * 0xbec030-0xbec0a4 [PROVEN]; vectors PROVEN by replay). options = the createFWGPUMapping/makeFWMapping options word, va = the GPU VA (the band it
 * lies in is INFERRED-high), b = the getUATOptions b argument (0x14 in every replayed vector; unused when m bit 4 is set), dir = the
 * IOMemoryDescriptor direction (1..3). AGX_EINVAL: flags == NULL, dir not 1..3, options with bit 39 set and bit 48 clear (refused as a superset of the
 * init remap branch, which applies only to r in {1..5, 15}: AGXSecureMemoryMap::init static analysis :31-34 [PROVEN]; not modelled), or the range nibble
 * 0xe (mapInThisGart static analysis :36-39: r == 0xe with IOUAT getMode() == 1 maps nothing [PROVEN static analysis; mode on the M5 UNRESOLVED]; not modelled); AGX_EUNRESOLVED: the result carries bit 9, which depends on the unread gart gate (mapInThisGart
 * 0xbece38-0xbece40). *flags is untouched on every non-OK return. Pure: no caller maps with the result, it is not wired into agx_bringup or
 * agx_rtkit (R-VR3-1). */
agx_status agx_uat_kext_flags(uint64_t options, uint64_t va, uint8_t b, unsigned dir, uint32_t *flags);
/* setupMMUConfig (D:411-425) with the kext's guard (D:1226-1243, D:1963-1966). 0xd08000 == 0: steps 5-10 in the kext order,
 * every write read back, then the GPTBAT record of AGX_UAT_CTX_FW. 0xd08000 != 0 (iBoot enabled the MMU): agx_uat_attach
 * with AGX_UAT_CTX_FW. */
/* ---- user contexts with their own page tables (gate 7, SPTM set_ctx_id format, the analysis notes) ----
 * agx_uat_ctx_init: a second address space `cu` of its own bank-0 root (bank 0 = VA bit 42 clear: map only such VAs with agx_uat_map(cu, ...)); bank 1 is the base's root,
 * shared, because every context carries the same kernel half. cu has no GPTBAT of its own. agx_uat_ctx_record: the two record qwords (pure): q0 = root0 | ctx << 48 | 1,
 * q1 = root1 | ctx << 48 | 1. agx_uat_ctx_install writes them into iBoot's GPTBAT (0xd0802c) at slot ctx (1..63, AGX_UAT_NCTX_USER), then runs the invalidate
 * selected by inv: AGX_UAT_INV_REG = 0xd08030 = ctx << 8 | reg_flags (read back, logged), AGX_UAT_INV_CPU = tlbi(os, ctx << 48), the operand of
 * `tlbi aside1os` (the EL2 host supplies the instruction), both bits = both, none = neither (the SPTM install issues none). A slot that holds another
 * record is refused (AGX_EUNRESOLVED) unless AGX_UAT_INV_REPLACE: then the SPTM remove sequence (valid bits cleared, invalidate) runs first. */
#define AGX_UAT_NCTX_USER 64
enum { AGX_UAT_INV_NONE = 0, AGX_UAT_INV_REG = 1, AGX_UAT_INV_CPU = 2, AGX_UAT_INV_REPLACE = 4 };
typedef void (*agx_uat_cpu_tlbi_fn)(agx_os *os, uint64_t operand);
agx_status agx_uat_ctx_init(struct agx_uat *cu, const struct agx_uat *base, agx_os *os);
/* pool-001: free the bank-0 leaf tables of a user context that map nothing any more (all 2048 entries zero), and a PDE table whose leaf tables are all gone (with its CPU mirror page);
 * the PDE / root entries that named them are cleared. A process that leaves its slot takes the tables of its own VAs with it: before this every new owner's VA layout added leaf tables
 * to the slot for the boot (the per-cycle growth of M2-PREP 47 / 56). ONLY for a context that no GPU walker can use: its TTBAT record removed and the TLB invalidated (a parked slot).
 * Refused (AGX_EUNRESOLVED) while fw_live is set; returns the number of table pages freed in *freed (may be NULL). */
agx_status agx_uat_ctx_trim(struct agx_uat *cu, unsigned *freed);
agx_status agx_uat_ctx_fini(struct agx_uat *cu, unsigned *freed); /* pool-002: every table page of a dropped private context goes back */
void agx_uat_ctx_record(const struct agx_uat *cu, unsigned ctx, uint64_t rec[2]);
uint64_t agx_uat_tlbi_asid_operand(unsigned ctx);
agx_status agx_uat_ctx_invalidate(agx_dev *dev, unsigned ctx, unsigned inv, uint32_t reg_flags, agx_uat_cpu_tlbi_fn tlbi);
/* SECS2: REG + CPU invalidate, AGX_EIO when no tlbi hook exists or it failed (the reconcile's fail-closed form) */
agx_status agx_uat_ctx_invalidate_closed(agx_dev *dev, unsigned ctx);
agx_status agx_uat_ctx_install(agx_dev *dev, const struct agx_uat *cu, unsigned ctx, unsigned inv, uint32_t reg_flags, agx_uat_cpu_tlbi_fn tlbi);
/* Remove ctx's record pair from iBoot's GPTBAT: the SPTM remove step of the replace branch of agx_uat_ctx_install: both qwords become (u32)record & ~1 (valid bit cleared, the low
 * address bits stay), then the invalidate selected by inv (AGX_UAT_INV_CPU = the CPU TLBI by ASID, AGX_UAT_INV_REG = the 0xd08030 write). ONE function for both users:
 *  - the stop path (task E: ctx 1..3 and, with AGX_STOP_CTX0_CLEAR, ctx 0; cu = dev->uat), after the firmware is verified halted;
 *  - the multi-context tests (task F: ctx 1..7, cu = that context's tables).
 * cu supplies only map_phys / unmap_phys; nothing is freed (the caller decides when the memory is reusable: not before the invalidate, never while a job of the context runs; whether
 * the GPU has stopped walking the tables after this is UNRESOLVED, F QUESTIONS Q-C1). A record that reads all zero is left alone: AGX_OK, nothing written, no invalidate.
 * Reads 0xd0802c (the GFX domain must be on). AGX_EINVAL: ctx >= AGX_UAT_NCTX_USER, no cu / map_phys, or a CPU invalidate without a callback; AGX_EIO: 0xd0802c holds no table base. */
agx_status agx_uat_ctx_remove(agx_dev *dev, const struct agx_uat *cu, unsigned ctx, unsigned inv, uint32_t reg_flags, agx_uat_cpu_tlbi_fn tlbi);
agx_status agx_uat_program(agx_dev *dev);
/* The iBoot-owned path (0xd08000 != 0), documented at the definition. Reads 0xd0802c, maps that page (map_phys), writes the
 * two record qwords of ctx there, unmaps (unmap_phys), then writes 0xd08030 = (ctx << 8) | 0 and reads it back: that is the
 * only register write. AGX_EINVAL: ctx >= AGX_UAT_NCTX or no map_phys/unmap_phys; AGX_EIO: 0xd0802c holds no table base;
 * AGX_ENOMEM: map_phys failed; AGX_EUNRESOLVED: the record of ctx is not zero (reserved, the observation says iBoot programs none).
 * Every failure leaves the table and the registers untouched. */
agx_status agx_uat_attach(agx_dev *dev, unsigned ctx);
/* The unmap-side invalidate: AGX_EUNRESOLVED, no write. (agx_uat_attach does issue 0xd08030 = (ctx << 8) | 0 after a record
 * write, the setClientContextID call, D:1982-1988; which flags a doUnmap invalidate takes is not in the observation.) The kext's live path is a CPU TLBI sequence (D:1299 [PROVEN, AP side]) whose
 * reach into the GPU translation caches is UNRESOLVED (K-03, D:1300, D:1339); the 0xd08030 write
 * (ctx << 8) | flags has no caller in the kext or the boot kernel collection and its flags are UNRESOLVED
 * (K-02/K-56, D:1287-1290, D:1340-1341; next evidence: the system kernelcache). */
agx_status agx_uat_tlb_invalidate(agx_dev *dev, unsigned ctx);

/* The SPTM unmap-invalidate operands as pure code (plan AU1-10, narrows U-1a). Per segment (VA, bytes), SPTM vendor monitor code [PROVEN]
 * (recon-unk-S5.md 3.1, op table vendor monitor code, VR 2 S5): while bytes remain, bytes < 0x8000 gives one `tlbi vale1osnxs` (op 1) with
 * Xt = asid << 48 | (VA >> 12) & (2^44 - 1) and advances 0x4000; otherwise npages = min(bytes >> 14, 0x200000) gives one `tlbi rvale1osnxs`
 * (op 5) with Xt = asid << 48 | 1 << 47 (TG 16 KiB) | scale << 44 | (units - 1) << 39 | (VA >> 14) & (2^37 - 1), scale = npages == 2 ? 0 :
 * (bitlen(npages - 1) - 2) / 5, e = 5 * scale + 1, units = ceil(npages / 2^e), and advances npages << 14. The barriers (`dsb oshst` before,
 * `dsb oshnxs` after) and the handoff-slot step are not emitted by this encoder. The all-ASID forms (state type bit 1 or 3) are not used by the
 * driver. Whether a CPU broadcast TLBI reaches the GPU UAT cache (U-1b) is UNRESOLVED (HWQ-A8 addendum 2). */
enum agx_tlbi_op { AGX_TLBI_VALE1OSNXS = 1, AGX_TLBI_RVALE1OSNXS = 5 }; /* SPTM op-table indices, recon-unk-S5.md 3.1 [PROVEN] */
struct agx_tlbi_step {
    enum agx_tlbi_op op;
    uint64_t xt;
};
/* Fills up to max steps for one segment and returns the count. Returns 0, with steps untouched, when bytes == 0, bytes is not a 16 KiB multiple,
 * va is not 16 KiB aligned, asid > 0x3f (SPTM SET_CTX_ID bound, recon-unk-S5.md 3.1), steps is NULL, va + bytes wraps past 2^64, or max is too small.
 * Pure: no register, no table, no log. Not called by agx_uat_tlb_invalidate, which stays AGX_EUNRESOLVED (Ruling D-11) until HWQ-A8. */
unsigned agx_uat_tlbi_encode(unsigned asid, uint64_t va, uint64_t bytes, struct agx_tlbi_step *steps, unsigned max);

/* ---- Secure-unmap MemDesc ring as pure code (plan AU3-2, narrows U-1c) ----
 * Layout and rules from VR3 Q2, PROVEN asm: notifyNewUnmapping <kext address>-0xba0ddc, insertNewMappingEntry <kext address>-0xba0f0c,
 * blockForRingEmpty <kext address>, unmapFromThisGart <kext address>-0xbec5b0. Ring = 0x20 header {u32 read +0x00, u32 write +0x10}
 * at +0, 256 entries of 0x18 bytes at +0x40. Nothing calls these from bring-up or an armed path; agx_uat_unmap, agx_mm_unmap and
 * agx_uat_tlb_invalidate stay AGX_EUNRESOLVED: the firmware consumer of the ring is UNRESOLVED (HWQ-A8 addendum 3). */
#define AGX_MEMDESC_HDR_READ    0x00u
#define AGX_MEMDESC_HDR_WRITE   0x10u
#define AGX_MEMDESC_HDR_BYTES   0x20u   /* <kext address> [PROVEN bytes] */
#define AGX_MEMDESC_ENT_OFF     0x40u   /* align64(0x20), allocateSharedData b77050:42 [PROVEN] */
#define AGX_MEMDESC_ENT_BYTES   0x18u
#define AGX_MEMDESC_N           256u    /* 0x1800 / 0x18, <kext address> [PROVEN bytes] */
#define AGX_MEMDESC_BYTES       0x1840u
#define AGX_MEMDESC_KICK        0x0085000000000000ull /* kick sub-type 5, fw 0x253d4 [PROVEN]; endpoint 0x21 INFERRED */
#define AGX_MEMDESC_TIMEOUT_NS  150000000ull          /* accel+0x1157c = 0x08f0d180 [PROVEN bytes] */
#define AGX_MEMDESC_CTX_BANK1   0x40u
#define AGX_MEMDESC_BAND_LO     0xfffffc20bfffffffull /* exclusive */
#define AGX_MEMDESC_BAND_HI     0xfffffc2180000000ull /* exclusive */
/* Entry of an unmap: +0 u64 va, +8 u32 0, +0xc u32 ctx, +0x10 u16 1 << (page_shift - 14), +0x12 u16 flags (2 iff the va is strictly inside the
 * band and !(byte_2b1 & 1), else 0), +0x14 u32 0. page_shift < 14 or > 29 gives a zero +0x10 field (not a kext case). */
void agx_memdesc_entry_unmap(uint64_t va, uint32_t ctx, unsigned page_shift, uint8_t byte_2b1, uint8_t out[AGX_MEMDESC_ENT_BYTES]);
/* The handshake applies only to a band va with map+0x58 bit 3 clear. */
bool agx_memdesc_handshake_applies(uint64_t va, uint8_t map58);
/* AGX_EINVAL: NULL ring, entry or kick, or read/write >= 0x100 in the header (the kext panics); AGX_EAGAIN: full ((write + 1) & 0xff == read;
 * the kext spins, the driver does not), nothing written. *kick is written only on AGX_OK. On AGX_EAGAIN the kext would already have sent
 * AGX_MEMDESC_KICK (insertNewMappingEntry <kext address>-0xea8 runs before the spin at 0xeb0-0xec8 [PROVEN]), so a caller that retries sends the
 * kick first. On AGX_OK *kick = ((write - read) & 0xc0) == 0xc0 before the copy (the kick word is
 * AGX_MEMDESC_KICK; sending it is not done here). Copy, dmb ish, write = (write + 1) & 0xff. */
agx_status agx_memdesc_push(void *ring, const uint8_t entry[AGX_MEMDESC_ENT_BYTES], bool *kick);
/* Empty = read == write. NULL or an out-of-range index reads as not empty. */
bool agx_memdesc_empty(const void *ring);

/* ---- The firmware CPU's own address space (plan AU4-1, U-13b; VR4 Q1, design round-4 A.1) ----
 * The g17s firmware runs with TCR_EL1 = 0x40168080 | IPS: T1SZ 22 and EPD0 = 1, so only TTBR1 walks happen and a bank-0 (positive) VA
 * cannot be translated by the firmware CPU [PROVEN armfw 0xfffffc0000000458-0x52c, words 0x...49668 = 2, 0x...49688 = 0x2a, 0x...08e0 =
 * 0x40008000; the only EPD0 clear, 0x...44e2c, has no static reference, PROVEN negative; "TTBR0 walks stay disabled" is INFERRED-high].
 * Root entries 0-1 are the firmware's private window, root entry 2 is the shared-L2 slot [PROVEN 0x43f80-0x43fd4]; no writer of root entries
 * 3..63 was found [UNRESOLVED, so they are refused here]. A buffer the firmware CPU dereferences must therefore lie in slot 2. */
#define AGX_FWCPU_SLOT2_BASE 0xfffffc2000000000ull /* TTBR1 root entry 2 (T1SZ 22, 64 GiB per entry) [PROVEN armfw 0x52c, 0x43fd4] */
#define AGX_FWCPU_SLOT2_END  0xfffffc3000000000ull /* exclusive */
/* true iff len != 0, va + len does not wrap, and [va, va + len) lies inside [AGX_FWCPU_SLOT2_BASE, AGX_FWCPU_SLOT2_END) */
bool agx_fwcpu_va_ok(uint64_t va, uint64_t len);
/* SECNEXT: the raw leaf PTE of gpu_va as the driver's tables hold it (slot 2: the shared-L2 L3 pages; else the base tables, either bank); 0 = not mapped. Read only. */
uint64_t agx_uat_leaf_pte(struct agx_uat *uat, uint64_t gpu_va);
/* the VA the firmware dereferences for an init word: 0xfffff00000000000 | (word & 0xfffffffffff)   [PROVEN vendor function, orr 0x214b8, ldr 0x214bc] */
uint64_t agx_fwcpu_init_va(uint64_t word);
/* the VA the firmware uses for a 44-bit RTKit reply address: sign-extend bit 43                    [PROVEN `sbfx x22,x8,#0,#44` 0x...382fc, handler 0x...38268
 * type 0; observation RTBuddy 20.2 item 1]. Only the low 44 bits of addr44 are used. */
uint64_t agx_fwcpu_reply_va(uint64_t addr44);

/* ---- The shared L2 (plan AU4-2, U-13c; VR4 Q1.5 and Q2, design round-4 A.2). Pure helpers; agx_uat_map's slot-2 path (AU4-4) calls them ----
 * Slot 2 of the firmware CPU's TTBR1 and entry 2 of the SPTM's shared root name the same 16 KiB page, gfx-shared-l2-region-base
 * (S2xG, M5 ADT 0x10bfff24000, size 0x4000) [PROVEN for both writers: armfw 0x43fbc-0x43fd4 and 0x41eec-0x41f04; sptm vendor monitor code;
 * iBoot 0x19c138-0x19c160 and 0x19c55c/0x19c870 for S2xG = that ADT property, the patch-helper write is INFERRED-high]. Whether the GPU's own
 * context-0 root carries entry 2 is INFERRED-low (HWQ-A25 addendum 1) and is not decided here. The page holds 2048 qwords of L2 entries; the
 * walker indices are those of the SPTM [PROVEN sptm vendor function]: L2 = (VA >> 25) & 0x7ff, L3 = (VA >> 14) & 0x7ff.
 * Driver policy: an existing (non-zero) entry is never modified, the same rule as the DCP rule for DART entries. The firmware itself drops and
 * restores root entry 2 [PROVEN 0x3a0f8/0x3a100, the genter index is INFERRED-high], so the page may be absent from the root at times. */
#define AGX_UAT_SHL2_ENTRIES 2048u
/* AGX_EINVAL (*idx untouched) when idx is NULL or !agx_fwcpu_va_ok(va, 1); else *idx = (va >> 25) & 0x7ff */
agx_status agx_uat_shl2_index(uint64_t va, unsigned *idx);
/* MAP_TABLE table descriptor (l3_pa & 0x1fffffff000) | 3 [PROVEN sptm b9f68:60]; 0 when l3_pa is 0 (driver fail-closed policy), not 16 KiB aligned or >= 1ull << 41 */
uint64_t agx_uat_shl2_table_desc(uint64_t l3_pa);
/* 0 when shl2_pa is 0 (fwcpu: PROVEN, the firmware never writes entry 2 for S2xG == 0; sptm: driver policy, SPTM behaviour UNRESOLVED), not 16 KiB aligned or >= 1ull << 47 */
uint64_t agx_uat_root2_desc_sptm(uint64_t shl2_pa);  /* (pa & 0xfffffffff000) | 3 [PROVEN sptm vendor monitor code] */
uint64_t agx_uat_root2_desc_fwcpu(uint64_t shl2_pa); /* pa | 0x00200000000004cb [PROVEN armfw 0x43fbc-0x43fd4, 0x41eec-0x41f04] */
/* The firmware TTBR1 root qwords HWQ-A25 addendum 2 expects: q[0] = bptp + 0x4403 [PROVEN armfw 0x584-0x61c], q[1] = 0 (no writer of root entry 1
 * was found, UNRESOLVED), q[2] = s2xg ? agx_uat_root2_desc_fwcpu(s2xg) : 0. */
void agx_fwcpu_root_expect(uint64_t bptp, uint64_t s2xg, uint64_t q[3]);
/* Fill the shared-L2 entry of va (CPU view shl2, AGX_UAT_SHL2_ENTRIES qwords) with agx_uat_shl2_table_desc(l3_pa), only if it is zero.
 * AGX_EINVAL (nothing written, *installed = false when installed is not NULL): NULL shl2 or installed, va outside slot 2, bad l3_pa.
 * AGX_OK, *installed = false: the entry already equals the wanted descriptor.
 * AGX_EUNRESOLVED (nothing written, *installed = false): the entry is non-zero and differs (an Apple-owned or earlier entry is never changed).
 * AGX_OK, *installed = true: written, then a full-system DSB, and the read-back still shows the descriptor. Pure otherwise.
 * AGX_EUNRESOLVED, *installed = TRUE (A8-SWITCH fix 1): our descriptor was stored, then the read-back shows another value (somebody stored after
 *   us); it is left as it is. The caller must treat the L3 page as possibly seen by a table walker and never free it (slot2_map forgets it and
 *   leaks it on purpose, and marks it with agx_keep_coherent so the OS layer's own teardown skips it too: A9-L1). *installed is true whenever the store happened, whatever the status.
 * A8-SWITCH (final-review-4 L-1; design note A8-SWITCH (b)): shl2 is the map_phys view, no-cache on Windows, on which a compare-and-swap is not
 * known to be defined (S-1), so the entry gets only aligned 64-bit volatile loads and stores and the DSB, and no cache maintenance. What the
 * former CAS also caught and this does not: a foreign store landing between the zero test and the store (a few instructions) is overwritten
 * undetected; on OpenBoot no SPTM runs, and whether the firmware ever writes a shared-L2 entry is UNRESOLVED (S-4). Driver-side callers are
 * serialized by agx_uat_map's caller (bring-up, or the agx_rtkit buffer path, the agx_mm rule). */
agx_status agx_uat_shl2_link(uint64_t *shl2, uint64_t va, uint64_t l3_pa, bool *installed);

#endif
