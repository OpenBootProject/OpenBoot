/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* DWMHANG.md Q4: a copy of the render pass the core kicked last (one per device, overwritten at every kick). The submission blob and the process's extent list are gone by the time a hang
 * report runs (submit_proc_current clears rpl.pvm when the job returns), so the report of a hung job had nothing to say about the job itself: which target, which stream / state / shader
 * ranges, which user-block addresses, which memory the process had mapped. agx_gpu_submit.c fills it right before the kick (agx_jobsnap_take); core/agx_gpudiag_job.c prints it and
 * names the extent that holds the GPU MMU fault address. Plain data, no ABI include: agx_gpu.h carries it. */
#ifndef AGX_JOBSNAP_H
#define AGX_JOBSNAP_H

#include <stdint.h>

#define AGX_JOBSNAP_HEAD_BYTES 152u   /* sizeof(agx_cmd_render), static-asserted in agx_gpu_submit.c */
#define AGX_JOBSNAP_ADDR_WORDS 29u    /* AGX_USER_ADDR_WORD_COUNT, static-asserted in agx_gpu_submit.c */
#define AGX_JOBSNAP_EXT 64u           /* process extents kept (VA order; the count says how many there were) */

struct agx_jobsnap {
    uint32_t valid;                                  /* 1 = filled by a kick since boot */
    uint32_t job_n;                                  /* the job number the kick used (slot queue job_n of the GPUDIAG queue line) */
    uint32_t pass, pass_count;                       /* pass index in its submission, passes of the submission */
    uint32_t ctx;                                    /* the render instance's user context id */
    uint8_t head[AGX_JOBSNAP_HEAD_BYTES];            /* the validated agx_cmd_render head (target descriptor, stream / state / shader ranges, load action) */
    uint16_t addr_off[AGX_JOBSNAP_ADDR_WORDS];       /* user-block offset of every address word */
    uint64_t addr[AGX_JOBSNAP_ADDR_WORDS];           /* its value (0 = unused) */
    uint32_t next;                                   /* extents the process had mapped (all of them, may exceed AGX_JOBSNAP_EXT) */
    uint32_t nseg;                                   /* replay path: staged segments instead (next 0) */
    uint64_t ext_va[AGX_JOBSNAP_EXT], ext_bytes[AGX_JOBSNAP_EXT];
};

/* F6V3.md Q1: the GPU MMU fault record of a firmware-initiated stop, read while the firmware waits for the host's ack (recovery state 1). The firmware's type-4 path (F:0x6780) reads the
 * record (d800 = select of the source word, d8c0 / d8c8) and then spins until the host writes state 2; only after the ack does it run its reset (F:0xb578 and the steps behind it), and a
 * hang report taken after that reads 0 (agx-int-113 p113a report #1: the ack ran inside the render wait, before the report). t3e-1 read the same bank (src 0x14) at state 1 and found the
 * fault. agx_gpu_recover fills this before its ack; agx_gpudiag_job.c prints it. Plain data. */
#define AGX_FAULTSNAP_BANKS 4u        /* other latched banks kept */
#define AGX_FAULTSNAP_BLK_WORDS 26u   /* table 1 entry 5 (state +0x26c, 0x68 bytes): +0x20.. = F:0x9938's pipe blame, +0x40 select, +0x48 kind */

struct agx_faultsnap {
    uint32_t valid;                                  /* 1 = the last firmware-initiated stop was a kind-3 (MMU fault) stop and this is its record */
    uint32_t taken;                                  /* snapshots taken since boot */
    uint32_t rec_cnt;                                /* the device-recovery count (e730+0x4ad0) at the snapshot */
    uint32_t job_n, ctx;                             /* the job snapshot's job_n / user context at the snapshot (the pass the fault belongs to, if it matches) */
    uint32_t nbank;                                  /* other latched banks found (bsel / bst / baw) */
    uint64_t src, sel, st, aw;                       /* the packet's source word, the d800 written, d8c0, d8c8 */
    uint64_t bsel[AGX_FAULTSNAP_BANKS], bst[AGX_FAULTSNAP_BANKS], baw[AGX_FAULTSNAP_BANKS];
    uint32_t blk_ok;                                 /* blk holds table 1 entry 5 */
    uint32_t blk[AGX_FAULTSNAP_BLK_WORDS];
};

#endif
