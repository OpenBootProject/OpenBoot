// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Detach / attach: a driver instance that is unloaded while the GPU firmware keeps running, and a NEW instance that finds it again.
 *
 * The firmware runs on after the host went away (AP_PWR_STATE quiesced, agx_rtkit_suspend): everything it references stays where it is. A new host instance knows nothing but
 * what it reads back from memory that survived. This file is the whole contract between the two instances:
 *   - struct agx_desc: ONE versioned, checksummed, pointer-free block at a place the new instance can find (the monitor: a static pointer; the Windows driver: the first page of
 *     a physical range the hypervisor reserves and describes to the guest, never ordinary driver pool). It holds every address and size the new instance cannot rediscover from
 *     hardware or from the firmware's shared memory: the pool extents and the allocator's high-water mark, where every firmware-visible buffer is (init data, UAT roots, RTKit
 *     buffers, KSM and render buffers, the replay arena), the firmware roles that are up, the boot word the firmware was initialised with.
 *   - NOT in it: anything the firmware's shared memory already says. Ring read / write indices live in the ring headers (agx_chan_ring.hdr, agx_fwring header words) and are
 *     bound, not stored; the kick-queue timestamps are read back from the queue entries (agx_attach_ts_scan); the stamp values from the stamp page; the page-table mirrors of
 *     the UAT (pde / leaf pointer arrays, the shared-L2 L3 table) are rebuilt by walking the tables the GPU itself walks.
 * agx_desc_capture fills it from the live host structures; the caller then memsets them (the driver image unloads); agx_attach_adopt rebuilds every structure from the
 * descriptor and the surviving memory. Neither sends a message to the firmware: the RTKit resume (AP_PWR_STATE on) and the alive check are the caller's, because they are
 * the mailbox's. Pure data handling apart from reads of surviving memory through agx_os.adopt_coherent / coherent_pa (and the shared L2 view through map_phys). */
#ifndef AGX_ATTACH_H
#define AGX_ATTACH_H

#include "agx.h"
#include "agx_uat.h"
#include "agx_mm.h"
#include "agx_fwinit.h"
#include "agx_rtkit.h"
#include "agx_chan.h"
#include "agx_render.h"

#define AGX_DESC_MAGIC     0x3130435344584741ull /* "AGXDSC01" */
#define AGX_DESC_VERSION   1u
#define AGX_DESC_MAX_RES   8u   /* >= AGX_FWRES_COUNT */
#define AGX_DESC_MAX_KSM   24u  /* >= AGX_KSM_BUFS */
#define AGX_DESC_MAX_RB    24u  /* >= AGX_RB_COUNT */
#define AGX_DESC_MAX_EXT   128u /* == AGX_MM_MAX_EXT */
#define AGX_DESC_MAX_MIRROR 128u /* (bank, top) pairs with a leaf-mirror page: 2 banks x 64 */
#define AGX_DESC_ARENA_BITS 64u /* bytes of one arena page bitmap (AGX_RPL_ARENA_PAGES / 8 rounded up) */

struct agx_desc_buf {
    uint64_t pa, fwva, gpu, bytes; /* the CPU pointer is never stored: the new instance maps the PA again */
};

/* SLOTPARK2: three CPU addresses in the space of one struct agx_desc_buf; zero = the earlier `bytes` word, always 0 */
struct agx_desc_kva {
    uint64_t va[3], zero;
};
#define AGX_DESC_RSLOT_RB 16u /* render buffers of a slot record (>= AGX_RB_COUNT); the rest of the AGX_DESC_MAX_RB records hold the kept-block addresses */

struct agx_desc_shmem {
    uint64_t pa, gpu_va;
    uint32_t bytes, map_bytes;
};

struct agx_desc_ext {
    uint64_t va, pa, len;
    uint32_t cls, owner, band, pad;
};

struct agx_desc_role {
    uint32_t up;            /* the role's firmware is running */
    uint32_t buf_flags;
    uint64_t announced;     /* RTKit endpoint map: endpoints 0..63 the firmware announced at roll call */
    uint64_t buf_va_next;   /* next free VA of the RTKit buffer band */
    uint64_t crash_addr;    /* the IOP crashlog buffer the firmware offered on endpoint 1 */
    uint32_t crash_info;    /* unit | count << 8 | seen << 16 */
    uint32_t iop_power;
    uint64_t guard_pa;      /* firmware data +0x458: 0xBAADF1AC while the firmware runs */
    struct agx_desc_shmem shmem[AGX_RTKIT_NSHMEM]; /* buffers given to the firmware, by endpoint (crashlog, syslog, ioreport, analytics, ...) */
};

struct agx_desc_mirror {
    uint32_t bank, top;
    uint64_t pa;            /* the pool page that holds the CPU-pointer mirror of the leaf tables under root[bank][top] */
};

/* run5 (Problem 2, in-place driver replace after a render context existed): one PARKED render context of the pool (struct agx_gpu_rctx + the user context's tables). The firmware keeps the
 * registration of its two queues (record 0xf, DM ring entry, kick-queue binding) and the context's config; the new instance finds the slot parked and the next CreateContext reuses it (rctx_reuse). */
#define AGX_DESC_MAX_RSLOT 31u /* == AGX_RND_S6_SLOTS: the descriptor page (16 KiB, the reserved range's first page) cannot hold the slots, they live in a block of the pool (struct agx_desc_rslots, desc.rslot_pa) */
struct agx_desc_rmir {
    uint32_t top, pad;
    uint64_t pa;                   /* the pool page that holds the CPU-pointer mirror of the leaf tables under root[0][top] of the slot's user context */
};
struct agx_desc_rslot {
    uint32_t used;                 /* 1 = a parked slot */
    uint32_t slot, ctx, hwbuf, owners;
    uint32_t c0_mask, c0_only;
    uint64_t win6;
    uint64_t alias[4];             /* pmb, rtm, pml, opb */
    struct agx_desc_buf b[AGX_DESC_RSLOT_RB];
    /* SLOTPARK2 (P9HANG round 27): the CPU address of each buffer outside the pool (a kept pool-overflow block), kva_of(): b[i] -> i, OUT -> AGX_DESC_RSLOT_RB; 0 = in the pool.
     * The old b[16..23] (always zero): the size and the layout id stay, and `bytes` stays 0 so an older driver's pool record never cuts at these words. */
    struct agx_desc_kva kva[AGX_DESC_MAX_RB - AGX_DESC_RSLOT_RB];
    uint64_t uat_root_pa;          /* bank-0 root of the context's tables (bank 1 is context 0's, shared) */
    uint64_t out_pa;               /* the private compute OUT buffer of the context */
    uint32_t out_bytes, mirror, no_out, n_mirror;
    struct agx_desc_rmir mir[64];  /* AGX_UAT_ROOT_ENTRIES: recorded so that the next instance adopts the mirror pages instead of allocating (and leaking) new ones from the pool at every attach */
};
#define AGX_DESC_RSLOTS_MAGIC 0x5253544c4f545331ull /* "RSTLOTS1" */
struct agx_desc_rslots {
    uint64_t magic;
    uint32_t n, pad;
    struct agx_desc_rslot s[AGX_DESC_MAX_RSLOT];
};

struct agx_desc {
    /* header: the checksum covers the whole struct with `crc` as zero */
    uint64_t magic;
    uint32_t version, size;
    uint32_t crc, detach_count; /* detach_count: detaches of this firmware so far, this one included */
    uint64_t layout_id;         /* hash of the compile-time shape of the structures below (buffer counts, pool geometry): a different image refuses to adopt */
    /* what the firmware was started with */
    uint64_t boot_word;         /* the `agxfw boot` word (every input flag the firmware's init data was built from) */
    uint64_t init_magic;
    uint32_t roles_up;          /* bit r: role r's firmware is up */
    uint32_t flags;             /* AGX_DESC_F_* */
    /* the pool: the memory the firmware references. The new instance continues allocating at pool_high and never below it. */
    uint64_t pool_pa, pool_bytes, pool_used, pool_high;
    uint32_t pool_allocs, pool_leaked_frees;
    /* init data */
    uint32_t fw_n_res, fw_has_block1;
    struct agx_desc_buf fw_res[AGX_DESC_MAX_RES];
    struct agx_desc_buf fw_block1;
    /* UAT: the tables of context 0 (kernel half, firmware slot 2 through the shared L2) */
    uint64_t uat_gptbat_pa, uat_root_pa[2], uat_shl2_pa;
    uint64_t uat_shl2_l3_page_pa, uat_shl2_l3_pa_page_pa; /* the two pool pages that mirror the linked L3 tables (rebuilt from the shared L2 page) */
    uint32_t uat_n_mirror, uat_pad;
    struct agx_desc_mirror uat_mirror[AGX_DESC_MAX_MIRROR];
    /* GPU VA bookkeeping */
    uint32_t mm_n, mm_pad;
    struct agx_desc_ext mm_ext[AGX_DESC_MAX_EXT];
    /* RTKit of both roles */
    struct agx_desc_role role[2];
    /* KSM (queue 0, the compute path) */
    uint32_t ksm_n;
    uint32_t ksm_cl_n, ksm_cl_x, ksm_cl_m, ksm_pad;
    uint64_t ksm_va_next;
    struct agx_desc_buf ksm_b[AGX_DESC_MAX_KSM];
    struct agx_desc_buf ksm_low, ksm_rtb;
    /* render (TA + 3D queues, the replay arena) */
    uint32_t rnd_allocated, rnd_n;
    uint64_t rnd_alias[4];      /* pmb, rtm, pml, opb */
    struct agx_desc_buf rnd_b[AGX_DESC_MAX_RB];
    uint64_t arena_pa;          /* the replay staging arena, mapped page by page in context 0 */
    uint8_t arena_amap[AGX_DESC_ARENA_BITS], arena_aalias[AGX_DESC_ARENA_BITS]; /* which arena pages are mapped (at the captured VA / + alias): the UAT leaves are the truth, this is their index */
    uint32_t own_have;          /* an own-buffer replay exists (its mappings are permanent) */
    uint32_t own_bytes, own_nseg;
    uint64_t own_pa;
    uint64_t own_dst[AGX_RPL_MAXSEG];
    uint32_t own_size[AGX_RPL_MAXSEG], own_off[AGX_RPL_MAXSEG];
    uint8_t own_alias[AGX_RPL_MAXSEG];
    /* run5, contexts task: the parked render contexts, in a pool block (struct agx_desc_rslots) allocated once and re-used by every later instance; 0 = none ever carried */
    uint64_t rslot_pa;
    uint32_t rslot_bytes, rslot_n;  /* block size; slots in state "used" */
    uint32_t rslot_crc, rslot_pad;  /* FNV-1a of the block: the descriptor's own checksum covers this field */
};

#define AGX_DESC_F_GPU_R6     1u
#define AGX_DESC_F_CS_USER    2u
#define AGX_DESC_F_GEN_LAYOUT 4u
#define AGX_DESC_F_GEN_VALLOC 8u
#define AGX_DESC_F_FW1_PRESENT 16u
#define AGX_DESC_F_DM_DONE    32u  /* queue 0 was registered with the firmware (agxfw dmring): a message the firmware cannot be asked about */
#define AGX_DESC_F_RND_QUEUES 64u  /* the TA / 3D queues were registered (agxfw render 3) */

/* the host structures of one device instance (all pointers into the caller's device struct) */
struct agx_attach_ctx {
    agx_dev *dev[2];                 /* role 0, role 1 (NULL: absent) */
    struct agx_uat *uat;
    struct agx_mm *mm;
    struct agx_fwinit *fw;
    struct agx_rtkit *rtkit[2];
    struct agx_chans *chans;
    struct agx_ksm *ksm;
    struct agx_rnd *rnd;
    uint64_t guard_pa[2];
    uint64_t pool_pa, pool_bytes, pool_used, pool_high;
    uint32_t pool_allocs, pool_leaked_frees;
    uint64_t boot_word, init_magic;
    _Bool dm_done, rnd_queues;       /* in: what the firmware was told; out of adopt: the same two bits back */
    void *(*map_phys)(agx_os *os, uint64_t pa, size_t bytes);
    void (*unmap_phys)(agx_os *os, void *va, size_t bytes);
};

/* ---- pure ---- */
uint32_t agx_desc_crc(const struct agx_desc *d);              /* crc over the whole struct with crc taken as 0 */
void agx_desc_seal(struct agx_desc *d);                      /* magic, version, size, crc */
/* 0 = valid; else a code and *why names it: 1 magic, 2 version, 3 size, 4 checksum, 5 layout id */
int agx_desc_check(const struct agx_desc *d, uint64_t layout_id, const char **why);
uint64_t agx_attach_layout_id(void);                         /* the compile-time shape of this image's structures */
/* the next kick-queue timestamp from the entries of a queue (agx_attach_ts_scan): word 0 of an entry is (skip | ts << 2 | q << 42 | x << 59); an entry counts when ts != 0 and
 * (ts & 0xff) == its slot index. Returns max ts + 1 (1 for a queue nothing was ever kicked on) and the newest ts (0 = none) in *last. */
uint64_t agx_attach_ts_scan(const void *queue, unsigned slots, unsigned entry_bytes, uint64_t *last);

/* ---- capture / adopt ---- */
/* Fill d from the live structures. AGX_EINVAL for a NULL argument or an os without coherent_pa; AGX_EUNRESOLVED when a structure holds more than the descriptor can (extent table). The checksum is NOT set (agx_desc_seal). */
agx_status agx_desc_capture(struct agx_desc *d, const struct agx_attach_ctx *c);
/* Rebuild every host structure of c from d and the surviving memory; c's structures must be zeroed and c->dev[r] / uat / rtkit pointers set; dev[0] must carry os, gfx_base, gfx_len, asc_base,
 * winram_top and the pointer fields the boot sets (uat, rtkit, fw, chans, mm) and asc_outbox_late; fw->params must hold the boot inputs (the boot word's params) the way agx_fwboot_boot
 * sets them. Reads the shared-L2 page and the page tables, writes nothing the firmware sees. The firmware roles are left with the RTKit in AGX_RX_BRINGUP: agx_rtkit_ap_on follows.
 * AGX_EUNRESOLVED when a surviving block is not inside the surviving range (adopt_coherent refuses it). */
agx_status agx_attach_adopt(const struct agx_desc *d, struct agx_attach_ctx *c);

#endif
