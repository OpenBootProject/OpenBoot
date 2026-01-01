/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* S1-B: the bounded per-GPU allow list of DRAM ranges EL2 must keep readable for the AGX device surface,
 * and the policy that validates a registration against the TrustZone/deny sets before it may be used.
 * Pure: no printf, no MMIO, no globals, so the host tests run it on ADTs built here and (through
 * tests/dbg_host) on the real M5 Pro ADT.
 *
 * The S1-B.1 inventory this implements (PROVEN on ~/m1n1-work/dumps/adt-t6050.bin and the
 * 2026-11-04 runtime ADT, HWQ-A9; the addresses below are the macOS-run values):
 * - The _DSM pages of /arm-io/sgx are iBoot carve-outs: gfx-handoff (0x10bfff20000+0x4000 = region-id-56),
 *   gfx-shared-region (0x10bfff28000+0x80000 = region-id-52), gfx-shared-l2-region (0x10bfff24000+0x4000 =
 *   region-id-217), gpu-region (0x10bfffa8000+0x4000 = region-id-8). They sit ABOVE the top of normal RAM
 *   (0x10bc89f8000 on the runtime ADT), so tz_deny_collect lists them and EL2_DRAM_DENY would take them out
 *   of EL2's own map. The guest's stage 2 keeps them (only the TZ regions and their guard bands leave
 *   stage 2), so the Windows KMD map_phys's them; the allow list is what keeps them readable at EL2 too —
 *   the bounded alternative to EL2_DRAM_DENY=0. gfx-data/gfx1-data and their shared-ro pages (region-id-25)
 *   sit below the top: not denied, readable by construction, registered here so the RUN gate checks one
 *   mechanism for every page.
 * - UAT page-table pages (the GPTBAT page, both bank roots, the PDE and leaf tables, the shared-L2 L3
 *   pages the driver links, agx_uat.h) and every RTKit-requested buffer the KMD answers with are
 *   driver-allocated guest RAM below the top: readable by construction. Nothing publishes them here for S1:
 *   a Windows allocation can only come from RAM the guest owns (the carve-outs are EFI reserved), which is
 *   below the top. If that ever changes (a firmware buffer out of an iBoot carve-out) there is no
 *   guest->EL2 publication channel today; this map is the bounded mechanism such a channel would feed, and
 *   el2_agx_map_add's refusal is the stop — never allow-all, never a blind fault.
 *
 * Claim rule: a registered region may fully contain carve-out entries of the deny set (that is the claim:
 * el2_agx_map_keep then withholds them from mmu_rm_carveout, exactly the "kept" mechanism of mcc.c for the
 * framebuffer and the display DART tables). A region that only PARTIALLY overlaps a deny entry is refused:
 * keeping would expose coprocessor memory the GPU did not claim, denying would leave GPU pages unreadable.
 * TZ regions, their guard bands, and everything else the deny set refuses without a claim stay denied.
 *
 * Lifetime: the keep runs in the deny-set builder itself (tz_deny_collect, tz_map.c, under AGX_EXT) so every
 * consumer of the deny set — the mcc.c deny loop, uefi_launch prepare — sees the kept entries; uefi_launch
 * re-validates at prepare, so a launch on an ADT whose gfx regions collide with the TZ/deny sets refuses with
 * a named line before the guest can answer a firmware pointer or run the ASC. del() revokes an entry before
 * its pages can be reused; add() registers nothing until every check passed. The map never touches the page
 * tables: the keep step only changes which deny entries the deny loop unmaps.
 *
 * Permissions of a kept entry: it stays at the RW attributes of EL2's identity DRAM map (all of DRAM is mapped
 * RW at EL2). mmu_pt has no read-only remap — its API is add/rm/text/views — so downgrading just these pages
 * would need a new mapping-stack path; per the project rule (no new mapping stack for one consumer) the smallest
 * exception is kept instead: exactly the claimed whole carve-out entries, RW at EL2, nothing more. The guest's
 * stage 2 is a separate translation and never denied these ranges, so KMD writes through stage 2 are unaffected.
 * agxmem itself writes nothing (read-only probes); if an EL2 RO remap API ever appears, the keep point in
 * tz_deny_collect is the single place to apply it.
 */

#ifndef EL2_AGX_MAP_H
#define EL2_AGX_MAP_H

#include "types.h"
#include "tz_map.h"
#include "agx_reserve.h"
#include "dbg/dbg_config.h" /* AGX_GUEST: defined only via build/dbg_cfg.h (host tests: -DDBG_HOST and -DAGX_GUEST); include this before testing it */

/* one slot per enum agx_region DRAM entry; bounded, no growth. AGX_GUEST (task H gap 12) adds the ninth: gfx1-data-shared-ro */
#ifdef AGX_GUEST
#define EL2_AGX_MAP_MAX  9
#else
#define EL2_AGX_MAP_MAX  8
#endif
#define EL2_AGX_MAP_PAGE 0x1000ull /* the stage-2 granule: every registration is page-exact */

struct el2_agx_map {
    u32 n;
    struct {
        u64 base, size;
    } e[EL2_AGX_MAP_MAX];
};

enum {
    EL2_AGX_MAP_OK = 0,
    EL2_AGX_MAP_INVAL, /* NULL map, zero size, unaligned, or wraps past 2^64 */
    EL2_AGX_MAP_RANGE, /* outside the DRAM window */
    EL2_AGX_MAP_BLOCK, /* overlaps a blocker, or only partially claims a deny-set carve-out entry */
    EL2_AGX_MAP_BUSY,  /* partially overlaps a live entry: del() it first (revoke before reuse) */
    EL2_AGX_MAP_FULL,  /* every slot is taken */
};

/* The parenthesised word of the diagnostic lines ("... not EL2-readable (TZ or denied carve-out)"). */
const char *el2_agx_map_err(int rc);

/* Validates, then registers [base, size). Nothing is registered on any non-OK return. An entry identical
 * to a live one is OK and adds no duplicate (idempotent re-registration while fw lives).
 * blockers are the absolute no-claims (from el2_agx_blockers: the TZ regions and their guard bands): any
 * overlap is EL2_AGX_MAP_BLOCK — those leave every map before the deny loop and no keep can rescue them.
 * deny is the tz_deny_collect output: a non-allowed entry may be claimed only whole — it must lie fully
 * inside the registered region, else EL2_AGX_MAP_BLOCK. Allowed entries (framebuffer, display DART page
 * tables) stay mapped already and are not blockers. deny/blockers may be NULL/0. */
int el2_agx_map_add(struct el2_agx_map *m, u64 base, u64 size, const struct agx_range *blockers, u32 nblockers,
                    const struct tz_deny *deny, u32 ndeny);
/* Revokes the exact live entry, so the range is not readable through the map again until a fresh add()
 * validates it (buffer replace/free: access is revoked before the pages can be reused). Anything that is
 * not an exact live entry is EL2_AGX_MAP_INVAL and changes nothing. */
int el2_agx_map_del(struct el2_agx_map *m, u64 base, u64 size);
/* The gate a firmware pointer or ASC RUN waits on: every 4 KiB page of [base, size) lies in a live entry.
 * False for a NULL map and for an empty or wrapping range. The the analysis RTKit-buffer rule, GPU-local: an
 * unregistered or blocked page is refused, exactly as rtkit.c refuses a pre-allocated buffer that
 * mmu_el2_readable() denies (rtkit.c rtkit_handle_buffer_request). */
bool el2_agx_map_covers(const struct el2_agx_map *m, u64 base, u64 size);

/* The absolute blocker list: each TZ region with status TZ_OK and its guard band (tz_band, clipped at
 * top). Fills out (at most max) and returns how many. NULL inputs give 0. */
u32 el2_agx_blockers(const struct tz_region *tz, u32 ntz, u64 top, struct agx_range *out, u32 max);

/* The DRAM regions of /arm-io/sgx this build vouches for: AGX_RSV_DRAM_REGIONS pairs, plus gfx1-data-shared-ro under AGX_GUEST (index 8). */
#ifdef AGX_GUEST
#define EL2_AGX_NREGIONS AGX_RSV_MAX_REGIONS
#else
#define EL2_AGX_NREGIONS AGX_RSV_DRAM_REGIONS
#endif
/* The ADT property names of region i (the base, or the size when `size`); NULL for i >= EL2_AGX_NREGIONS. The one table the allow list, the launch
 * planner (uefi_launch.c) and the launch gate read, so they cannot drift apart. */
const char *el2_agx_region_prop(u32 i, bool size);
/* The regions the ADT holds, for the launch gate: out[] gets every present (size != 0) pair of the table above in table order, named by the base
 * property; *n is how many. EL2_AGX_MAP_INVAL for half a pair or a NULL argument, OK with *n 0 when there is no sgx node. Pure over the ADT. */
int el2_agx_regions_adt(const void *adt, struct agx_range out[EL2_AGX_NREGIONS], u32 *n);
/* The deny-set entries a region may claim whole, for the launch gate (rule 4): every entry of deny[] that is not allowed for another reason
 * (the framebuffer and the display DART tables stay mapped by themselves), i.e. the ones still denied and the ones the gpu allow list kept
 * (why "gpu allow"). Names are the entries' own `why` text or "carve-out"; at most max are written, the count is returned. */
u32 el2_agx_carve_list(const struct tz_deny *deny, u32 ndeny, struct agx_range *out, u32 max);

/* Registers every /arm-io/sgx gfx-* DRAM region the ADT holds (the EL2_AGX_NREGIONS {base,size} pairs). Absent (0/0) pairs are skipped; a pair with only one property is an ADT shape
 * error (EL2_AGX_MAP_INVAL). A region the policy refuses is the error: the caller reports it and the
 * launch refuses — never a partial allow list. On OK *nreg is how many regions were registered (may be 0:
 * no sgx node is not an error here, the GPU is simply not published). */
int el2_agx_map_fill_adt(struct el2_agx_map *m, const void *adt, const struct agx_range *blockers, u32 nblockers,
                         const struct tz_deny *deny, u32 ndeny, u32 *nreg);

/* The keep step of the deny loop: a non-allowed deny entry overlapping a live allow entry is marked
 * allowed (why "gpu allow"), so the deny loop does not mmu_rm_carveout it — but only when the allow list
 * covers the entry whole (the claim rule add() enforced; the check here is the defence in depth). Returns
 * how many were kept; a second call keeps 0 (idempotent). */
u32 el2_agx_map_keep(struct tz_deny *deny, u32 ndeny, const struct el2_agx_map *m);

#endif
