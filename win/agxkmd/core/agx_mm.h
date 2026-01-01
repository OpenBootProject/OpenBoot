// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* GPU virtual address bands and the mapping record list on top of agx_uat (design 6.2 as amended by design 14 item 7 and by the
 * round-4 amendment C.1, plan AU4-4).
 *
 * agx_mm owns which GPU VA ranges the driver hands out and what is mapped in them. It does not allocate physical memory: the caller
 * passes a physical range (agx_os.alloc_coherent, below 2^42, 16 KiB aligned) and keeps it alive as long as the mapping lives.
 * Bands (plan AU4-4, design round-4 C.1; supersedes the bank-0 RTKIT and FW bands of design 307/664 and Ruling R-U1):
 *     FW8      [0xfffffc2000000000, +0xc0000000)  kext gart record 8: T2, CFG, RECORD, BLOCK (agx_fwinit)
 *     FW9      [0xfffffc20c0000000, +0xc0000000)  kext gart record 9: T1, E4 (agx_fwinit, lower part) and the RTKit buffers (agx_rtkit,
 *                                                  from AGX_MM_FW9_RTKIT_BASE up); replaces the reserved "aperture 9" of design 27.2
 *     REGWIN   [0xfffffc2180000000, +0x1400000)   kext gart record 10: the firmware register window (region 17); registered only, never
 *                                                  allocated by agx_mm_map
 *     HOSTPTR  [0xfffffc2181400000, +0x4000000)   kext gart record 11: the window the firmware writes host pointers through (0x2850 +0x28);
 *                                                  reserved, no caller (neither registered nor allocated)
 *     SEGMENT  [0x1000000000, +1 GiB)             the one WDDM memory segment (AGX_WDDM_SEGMENT_GPUVA_BASE, wddm/agx_wddm.c), bank 0,
 *                                                  GPU-only memory, unchanged
 * The gart records are PROVEN (kext __const <kext address> + 0x20 * (r - 8)); they lie in TTBR1 slot 2 of the firmware CPU, the only
 * part of its address space a buffer the firmware dereferences can live in (design round-4 A.1: EPD0 = 1, so a bank-0 VA is untranslatable
 * for the firmware CPU, INFERRED-high). Where a buffer sits inside its range is driver policy [INFERRED; the firmware checks no fwva, VR4 Q4].
 * Reserved, never allocated or registered: the firmware's private VM and HOSTPTR.
 *
 * Grow-only (Ruling D-11): once uat->fw_live is set nothing is unmapped, no VA is handed out a second time, and agx_mm_unmap
 * returns AGX_EUNRESOLVED (the TLB invalidate that reaches the GPU translation caches is unproven, K-02/K-03, recon-unk-S5
 * U-1b / HWQ-A8). The extent list is a first-fit list sorted by VA (design 14 item 7), not a bitmap.
 *
 * No lock: the caller serializes agx_mm_map / agx_mm_unmap (DDI threads and the poll DPC must not call them concurrently; T14 review
 * I-3). Bring-up (fw buffers, bands FW8 and FW9) and agx_rtkit (shared buffers, band FW9) map into those bands themselves, at VAs they pick, and
 * record each range with agx_mm_register before they map it (FR2-R1, closes T14 review M-1): when agx_dev.mm is set (the glue sets it
 * after agx_mm_init) a later agx_mm_map there goes around those ranges and can never pick their VA. A range that cannot be recorded (an
 * overlap, the table full, a VA outside the band) is refused by its owner before anything is mapped. agx_mm_forget and agx_mm_leak are the
 * bookkeeping ends of a registered range: forget when its owner unmapped it (not live), leak when a failed map left leaves that cannot be
 * cleared (live, Ruling D-11). The WDDM glue owns a struct agx_mm and starts it with agx_mm_start (a second StartDevice after a live run keeps the extents), and calls agx_mm_map nowhere yet. */
#ifndef AGX_MM_H
#define AGX_MM_H

#include <stdbool.h>
#include "agx.h"
#include "agx_uat.h"

/* the kext gart records 8..11 (base, size)                                      kext __const <kext address> + 0x20 * (r - 8) [PROVEN] */
#define AGX_MM_FW8_BASE     0xfffffc2000000000ull
#define AGX_MM_FW8_SIZE     0xc0000000ull
#define AGX_MM_FW9_BASE     0xfffffc20c0000000ull
#define AGX_MM_FW9_SIZE     0xc0000000ull
#define AGX_MM_REGWIN_BASE  0xfffffc2180000000ull
#define AGX_MM_REGWIN_SIZE  0x1400000ull
#define AGX_MM_HOSTPTR_BASE 0xfffffc2181400000ull /* = 0x2850 +0x28, the firmware's host-pointer window (design round-4 A.4 [PROVEN]) */
#define AGX_MM_HOSTPTR_SIZE 0x4000000ull
/* inside range 9, three parts (A8-MM): the fw init buffers (T1, E4) in [AGX_MM_FW9_BASE, AGX_MM_FW9_MAP_BASE), the agx_mm_map window in
 * [AGX_MM_FW9_MAP_BASE, this VA), the RTKit buffers from this VA to the end of the range (== AGX_RTKIT_BUF_VA_BASE);
 * driver policy [INFERRED: placement inside a range is the driver's, VR4 Q4] */
#define AGX_MM_FW9_RTKIT_BASE 0xfffffc2140000000ull
/* A8-MM (final-review-4 L-2): agx_fwinit_alloc and agx_rtkit are bump allocators that pick their VAs without asking agx_mm, so agx_mm_map never
 * hands out a VA they can reach. The lower AGX_MM_FWBUMP_SIZE of FW8 and FW9 belong to agx_fwinit_alloc (range 8: T2, CFG, RECORD, BLOCK; range 9:
 * T1, E4), which refuses a base or a buffer past that part; FW9 from AGX_MM_FW9_RTKIT_BASE up belongs to agx_rtkit. agx_mm_map's first fit runs
 * only in the part left over: FW8 [AGX_MM_FW8_MAP_BASE, end of FW8) and FW9 [AGX_MM_FW9_MAP_BASE, AGX_MM_FW9_RTKIT_BASE). The split is driver policy
 * [INFERRED: placement inside a gart range is the driver's, VR4 Q4]; 1 GiB is far above the fwinit footprint (about 2 MiB). agx_mm_register
 * still takes any range inside the band, so the owners record what they map. */
#define AGX_MM_FWBUMP_SIZE  0x40000000ull
#define AGX_MM_FW8_MAP_BASE (AGX_MM_FW8_BASE + AGX_MM_FWBUMP_SIZE) /* == the end of agx_fwinit_alloc's range-8 part */
#define AGX_MM_FW9_MAP_BASE (AGX_MM_FW9_BASE + AGX_MM_FWBUMP_SIZE) /* == the end of agx_fwinit_alloc's range-9 part */
/* DESIGN HAZARD (hardware fact, hypothesis, not yet tested on hardware; evidence #1104, #1397, #1413, #1511): 0x1000000000 = 2^36 is the +2^36 alias base
 * the GPU units (USC, gPM_0, gVDM_CSD_0, VCE4, mesh state) apply to low VAs, and the render replays map an alias of the RTM / replay segments there. A WDDM
 * segment placed here collides with that alias; the base must move (or the alias go elsewhere) before the driver maps the segment. Left unchanged on purpose. */
#define AGX_MM_SEGMENT_BASE 0x1000000000ull  /* WDDM segment, AGX_WDDM_SEGMENT_GPUVA_BASE, driver policy [INFERRED] */
#define AGX_MM_SEGMENT_SIZE 0x40000000ull    /* 1 GiB, driver policy [INFERRED] */
/* the firmware's private VM window, [base, base + size) (ADT rtkit-private-vm-region [PROVEN], RU R-08); never allocated */
#define AGX_MM_FWPRIV_BASE  0xfffffc0000000000ull
#define AGX_MM_FWPRIV_SIZE  0x2000000000ull

enum agx_mm_band { AGX_MM_BAND_FW8, AGX_MM_BAND_FW9, AGX_MM_BAND_REGWIN, AGX_MM_BAND_HOSTPTR, AGX_MM_BAND_SEGMENT, AGX_MM_BANDS };

/* owner value of an extent whose pages must never be released: a map that failed part way while the firmware was live (leaves
 * may be installed that cannot be removed, Ruling D-11). The caller of the failed agx_mm_map must keep its physical pages too. */
#define AGX_MM_OWNER_LEAKED 0xffffffffu
/* owner tags of the callers that register the ranges they map themselves (opaque to agx_mm, for diagnostics) */
#define AGX_MM_OWNER_BRINGUP 1u /* agx_bringup map_fw: the firmware init buffers (bands FW8, FW9) */
#define AGX_MM_OWNER_RTKIT   2u /* agx_rtkit: the shared buffers handed to the firmware (band FW9, AGX_MM_FW9_RTKIT_BASE up) */

struct agx_mm_ext {
    uint64_t va, pa, len; /* len: whole 16 KiB pages */
    enum agx_uat_class cls;
    uint32_t owner; /* caller's tag, opaque to agx_mm */
    enum agx_mm_band band;
    bool live; /* DWMCHAIN2: recorded by agx_mm_reserve_at in THIS driver image (an extent adopted from the descriptor is not live: another image's range, which agx_mm_reserve_at may take over) */
};

#define AGX_MM_MAX_EXT 128

struct agx_mm {
    agx_os *os;
    struct agx_uat *uat;
    struct agx_mm_ext ext[AGX_MM_MAX_EXT];
    unsigned n; /* used entries of ext, sorted by va, never overlapping */
};

/* AGX_EINVAL for a NULL argument. Clears the whole struct; StartDevice uses agx_mm_start instead, which keeps a live table. */
agx_status agx_mm_init(struct agx_mm *mm, agx_os *os, struct agx_uat *uat);
/* What StartDevice calls (final-review-3 L-A, FR3-LOWS). Not live (uat->fw_live clear): the same as agx_mm_init, so a first start and a
 * start after a run that never went live begin with an empty table. Live: nothing is cleared, the table keeps the extents of the
 * mappings the firmware may still read (Ruling D-11) and AGX_OK is returned; a table that was not bound to this os and uat (never
 * initialised, or bound to another uat) cannot be kept and gives AGX_EPOLICY with nothing changed, because an empty table over live
 * mappings is worse than a refused start. AGX_EINVAL for a NULL argument. Pointers only, no hardware access. */
agx_status agx_mm_start(struct agx_mm *mm, agx_os *os, struct agx_uat *uat);
/* len is rounded up to 16 KiB; the VA is the first gap of that size in the band (first fit; in FW8 and FW9 only in the part no bump allocator
 * reaches, AGX_MM_FW8_MAP_BASE / AGX_MM_FW9_MAP_BASE, A8-MM above, and a gap there is still ENOMEM when that part is full), then agx_uat_map installs the leaf of
 * class cls for pa .. pa + len (in FW8 / FW9 through the shared L2, agx_uat.h). AGX_EINVAL: bad band (REGWIN and HOSTPTR are never
 * allocated) or class, len 0 or so large it overflows, va NULL, or a refusal of agx_uat_map (pa not 16 KiB aligned, not below 2^42, a class
 * the band's bank does not take). AGX_EUNRESOLVED: agx_uat_map's (no shared-L2 view, a foreign shared-L2 entry, a live leaf). AGX_ENOMEM: no gap in the band, extent table full, or a UAT table could not be allocated.
 * On a failure the VA is released and the leaves of a part-way map are cleared, with one exception: if agx_uat_map ran out of memory while
 * uat->fw_live is set, leaves may remain that cannot be cleared (Ruling D-11), so the range stays reserved as an extent with owner
 * AGX_MM_OWNER_LEAKED and the caller must keep pa .. pa + len. *va is written only on AGX_OK. */
agx_status agx_mm_map(struct agx_mm *mm, enum agx_mm_band b, uint64_t pa, uint64_t len, enum agx_uat_class cls, uint32_t owner, uint64_t *va);
/* agx-p1 (M2-PREP 61: the process walk stopped at 7 with "extent table full (128)"): reserves the first gap of len (rounded up to 16 KiB) in the allocatable part of band b (as agx_mm_map's
 * first fit) and records it as ONE extent with pa 0, without mapping anything. The caller maps its buffers inside [*va, *va + len) itself with agx_uat_map; one render instance (16 buffers) then costs one
 * extent instead of 16, so boot + 31 render slots fit the 128 entries of the table and of the descriptor (layout unchanged). AGX_EINVAL / AGX_ENOMEM as agx_mm_map; *va written only on AGX_OK. */
agx_status agx_mm_reserve(struct agx_mm *mm, enum agx_mm_band b, uint64_t len, uint32_t owner, uint64_t *va);
/* DWMCHAIN2: like agx_mm_reserve, but at the caller's own VA (16 KiB aligned, inside the allocatable part of band b). Any overlap with a recorded extent: AGX_EAGAIN and nothing changed;
 * *stale is then set when an extent starts at exactly va and was NOT recorded by this driver image (it came from the attach descriptor: an earlier image of this boot made it, which for a
 * chain slot range means that image's firmware registration still holds the HW-buffer IDs bound to that range's S1). AGX_EINVAL: bad band / range; AGX_ENOMEM: table full. Nothing is mapped. */
agx_status agx_mm_reserve_at(struct agx_mm *mm, enum agx_mm_band b, uint64_t va, uint64_t len, uint32_t owner, bool *stale);
/* Records [va, va + len) as an extent of band b for a range its caller maps (or has mapped) itself; nothing is mapped, allocated or written
 * here. va, pa and len must be 16 KiB aligned, len nonzero, pa .. pa + len below 2^42, the range wholly inside the band and clear of every
 * recorded extent, cls valid; HOSTPTR is refused (reserved). AGX_EINVAL otherwise (nothing recorded); AGX_ENOMEM when the extent table is full. */
agx_status agx_mm_register(struct agx_mm *mm, enum agx_mm_band b, uint64_t va, uint64_t pa, uint64_t len, enum agx_uat_class cls, uint32_t owner);
/* Drops the extent that starts exactly at va without touching the UAT (the caller unmapped the range, or never mapped it). AGX_EINVAL: no
 * extent starts at va. */
agx_status agx_mm_forget(struct agx_mm *mm, uint64_t va);
/* Marks the extent that starts exactly at va AGX_MM_OWNER_LEAKED (leaves that cannot be cleared stay behind it, Ruling D-11). AGX_EINVAL: no
 * extent starts at va. */
agx_status agx_mm_leak(struct agx_mm *mm, uint64_t va);
/* Unmaps the extent that starts exactly at va and forgets it. AGX_EINVAL: no extent starts at va (checked first). AGX_EUNRESOLVED while
 * uat->fw_live (Ruling D-11, logged by agx_uat_unmap); nothing changes. */
agx_status agx_mm_unmap(struct agx_mm *mm, uint64_t va);
/* true when [va, va + len) touches the firmware's private VM or the HOSTPTR window (gart record 11); false for len 0 */
bool agx_mm_overlaps_reserved(uint64_t va, uint64_t len);
/* first VA of the band, and the first VA after it; base 0 and end 0 for an unknown band */
uint64_t agx_mm_band_base(enum agx_mm_band b);
uint64_t agx_mm_band_end(enum agx_mm_band b);

#endif
