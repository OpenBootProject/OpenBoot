// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* PERF.md section 9: where the ~311 us between our render kick and the stamps go (LAT4), and the kick-side switches.
 *
 * LAT4 (registry KickLat 1, printed with LatLog 1) splits kick -> stamps with clocks that already exist:
 *  - now_ticks (QPC) right before the first doorbell and after the last one;
 *  - the KSM completion-queue records of the job's TA and 3D kick entries: rec[4] = start, rec[5] = end (54 bits, GPU / firmware time, role 0 adds
 *    blk0+0x2698 = 0 on our boots: F:0xbfd8:97-98, wake-p13-report.md step 9); a record is matched by its queue (rec0 bits 15:9) and its kick TS
 *    (rec0 bits 47:16 = TS 39:8, bits 55:48 = TS 7:0, F:0xbfd8:84-86);
 *  - the ISR and DPC times of the first AGX_KICKLAT_IRQS interrupts after the kick (the OS layer writes them while `armed`);
 *  - the generic timer (CNTVCT, 24 MHz) read next to the kick's QPC (PERF.md section 10: M2-PREP 85 showed PB+0x12188 is no live clock and the stamps
 *    are 24 MHz ticks): a first start stamp 0 .. 1 s after it = one domain, and the stamps map onto QPC through it; else a mismatch with the offset;
 *  - PB+0x38 (perf state) and role 0's e730+0xe71c (1 = role 0 considers the GPU powered for work, F:0x2411c) before the kick and after the job.
 * Pure helpers only; the reads are in agx_gpu_render.c, the line in wddm/agx_wddm.c. */
#ifndef AGX_KICKLAT_H
#define AGX_KICKLAT_H

#include <stddef.h>
#include <stdint.h>

#define AGX_KICKLAT_IRQS 4u
#define AGX_KICKLAT_CQ_WINDOW 32u   /* records scanned forward from the cursor of a CQ before a full scan */
#define AGX_KICKLAT_FULL_SCANS 4u   /* full scans of the four CQs after a miss, per instance (a CQ layout we got wrong must not cost 512 KiB of reads per job) */
#define AGX_KICKLAT_STAMP_MASK 0x3fffffffffffffULL
#define AGX_KICKLAT_STAMP_HZ 24000000u /* the CQ stamps and the generic timer: 24 MHz (M2-PREP 85: 3D of triangle_4k = 31179 ticks = 1299 us) */

struct agx_kicklat {
    uint64_t kick0, kick1;            /* now_ticks before the first doorbell, after the last */
    uint64_t done;                    /* now_ticks when the stamp loop saw both stamps */
    volatile uint64_t isr[AGX_KICKLAT_IRQS], dpc[AGX_KICKLAT_IRQS]; /* written by the OS layer while armed */
    volatile uint32_t nisr, ndpc, armed;
    uint64_t ts[2];                   /* kick TS of the TA / 3D entry */
    uint32_t q[2];                    /* their queues */
    unsigned which;                   /* 1 = TA only, 2 = TA + 3D */
    uint64_t start[2], end[2];        /* CQ record stamps (GPU time), valid where `found` has the bit */
    uint32_t found;                   /* bit 0 TA, bit 1 3D */
    uint32_t cursor[4];               /* next record index per CQ */
    uint32_t full_scans;
    uint64_t near_rec0[2];            /* on a miss: rec0 of the newest non-empty record seen in the window of CQ 0 (raw, for the log) */
    uint64_t tlast, tlast_now;        /* PB+0x12188 and now_ticks right after its read (0 = not read); printed raw only (M2-PREP 85: not a live clock for the domain test) */
    uint64_t gt0;                     /* the generic timer (CNTVCT, 24 MHz) read next to kick0; 0 = the OS has no timer hook */
    uint32_t pstate0, pstate1;        /* PB+0x38 before the kick / after the job */
    uint32_t e71c0, e71c1;            /* role-0 e730+0xe71c before the kick / after the job */
    uint32_t spin_us;                 /* KickSpinUs window of this job (0 = off) */
    uint32_t spin_hit;                /* 1 = the stamps landed inside the spin */
    uint32_t once;                    /* KickOnce was in effect */
    uint32_t jobs;                    /* LAT4 records taken */
    uint64_t prev_start, prev_end;    /* PERF.md section 12: the previous job's first start / last end stamp (0 = none), rolled by agx_kicklat_arm: the GPU idle gap the firmware's busy reading sees */
};

/* microsecond split of one record; AGX_KICKLAT_NA where a part is missing */
#define AGX_KICKLAT_NA ((int64_t)-999999)
struct agx_kicklat_us {
    int64_t kick;          /* kick0 -> kick1: the doorbell writes and mailbox sends */
    int64_t kick_ta;       /* kick0 -> TA start (CQ) */
    int64_t ta;            /* TA start -> end */
    int64_t ta_3d;         /* TA end -> 3D start */
    int64_t d3;            /* 3D start -> end */
    int64_t end_isr;       /* last end -> the first ISR at or after it */
    int64_t isr_dpc;       /* that ISR -> the first DPC at or after it */
    int64_t dpc_done;      /* that DPC -> the stamp loop saw the stamps */
    int64_t end_done;      /* last end -> done (whatever the path: spin, wake, poll) */
    int64_t total;         /* kick0 -> done */
    int64_t stamp_off;     /* first CQ start stamp - gt0, us (24 MHz); 0 .. 1 s = one clock domain */
    int64_t gap;           /* PERF.md section 12: previous job's last end -> this job's first start (GPU idle, stamp time); NA without both */
    int64_t period;        /* previous job's first start -> this job's first start */
    int64_t busy_pct;      /* previous job's span / period x 100: the busy share role 0 measures (F:0x1c504 sums exactly these stamp intervals) */
    int domain_ok;
};

/* rec0 of a KSM completion record -> queue, kick TS, record type (bits 2:0) */
void agx_kicklat_rec_decode(uint64_t rec0, unsigned *queue, uint64_t *ts, unsigned *type);
/* rec0 of a record that F:0xbfd8 would read for queue q, TS ts and type (inverse of the decode; host tests and the fake firmware) */
uint64_t agx_kicklat_rec_encode(unsigned queue, uint64_t ts, unsigned type);

/* Find the record of (queue, ts) in one CQ of `entries` 64-byte records: first AGX_KICKLAT_CQ_WINDOW records from *cursor (wrapping), then, if
 * `full` is set, the whole ring. *near_rec0 (may be NULL) = rec0 of the last non-empty record of the window. On a hit: *start / *end (masked), *cursor = the index after the hit, returns the index; else -1. */
int agx_kicklat_cq_find(const volatile uint64_t *cq, uint32_t entries, uint32_t *cursor, int full, unsigned queue, uint64_t ts, uint64_t *start, uint64_t *end, uint64_t *near_rec0);

/* the split; hz = now_ticks frequency (the CQ stamps are taken as the same clock only when domain_ok) */
void agx_kicklat_split(const struct agx_kicklat *k, uint64_t hz, struct agx_kicklat_us *o);

/* re-arm for a new job: clears the per-job fields, keeps cursors, full_scans and jobs; rolls the ending job's first start / last end into prev_start / prev_end */
void agx_kicklat_arm(struct agx_kicklat *k);

/* the OS layer's ISR / DPC hook (any IRQL): records `now` into the next free slot while armed */
static inline void agx_kicklat_isr(struct agx_kicklat *k, uint64_t now)
{
    uint32_t i;

    if (!k->armed)
        return;
    i = k->nisr;
    if (i < AGX_KICKLAT_IRQS) {
        k->isr[i] = now;
        k->nisr = i + 1;
    }
}
static inline void agx_kicklat_dpc(struct agx_kicklat *k, uint64_t now)
{
    uint32_t i;

    if (!k->armed)
        return;
    i = k->ndpc;
    if (i < AGX_KICKLAT_IRQS) {
        k->dpc[i] = now;
        k->ndpc = i + 1;
    }
}


/* NATIVE-PERF S0: the real GPU busy time, from the same CQ stamps (24 MHz): the union of the TA and 3D intervals of every pass, kept as a running total.
 * `mark` = the newest end seen; an interval adds only what lies beyond it, so the TA of job n+1 running over the 3D of job n counts once (a TA that starts inside the idle gap between a TA and
 * its own 3D, when the previous 3D has ended later, is counted as covered: the total can only be low by that gap, never above 100 %). 64-bit fields written by the submit thread and read racily
 * by the health tick (aligned 64-bit loads). Log-only: nothing in the driver decides on it. */
struct agx_kl_busy {
    uint64_t mark;                    /* newest end stamp counted */
    uint64_t ticks;                   /* busy time so far, 24 MHz ticks */
    uint64_t intervals;               /* intervals counted */
    uint64_t jobs;                    /* passes with at least one found stamp pair */
};
/* adds the found TA / 3D intervals of the record k (found bit 0 / 1); an interval with end <= start is skipped (a wrapped or garbage stamp) */
void agx_kl_busy_add(struct agx_kl_busy *b, const struct agx_kicklat *k);

/* PERF.md section 13 (registry JobStamps 1): the GPU time of each render job, from the same KSM completion records as LAT4, kept for the escape AGX_ESCAPE_JOBSTAMPS ('AGXJ') that gpubench
 * --gpustamps reads: per job the TA and 3D start / end stamps (24 MHz, masked to 54 bits), `found` as in struct agx_kicklat. A job whose records were not found keeps 0 there. */
#define AGX_JOBSTAMP_RING 256u
#define AGX_ESCAPE_JOBSTAMPS 0x4A584741u   /* 'AGXJ' */
struct agx_jobstamp {
    uint64_t seq;                     /* 0, 1, 2 ... per adapter */
    uint64_t ta_start, ta_end, d3_start, d3_end;
    uint32_t found, which;
};
#define AGX_JOBSTAMP_ANY 0xffffffffu      /* agx_jobstamp_read_owner: every owner (the host tests; the escape never passes it) */
struct agx_jobstamp_ring {
    struct agx_jobstamp e[AGX_JOBSTAMP_RING];
    uint8_t owner[AGX_JOBSTAMP_RING]; /* SECFIX1 F9: the user context id of the job that made entry seq % RING (0 = context 0 / the device's own instance); not part of struct agx_jobstamp, so the escape's record layout is unchanged */
    volatile uint64_t n;              /* jobs pushed so far; entry seq lives at e[seq % AGX_JOBSTAMP_RING] while seq >= n - AGX_JOBSTAMP_RING */
};
/* the job just recorded in k (after kicklat_after) as the next entry, made by the user context `owner` */
void agx_jobstamp_push(struct agx_jobstamp_ring *r, const struct agx_kicklat *k, uint32_t owner);
/* entries with seq >= from, oldest first, at most cap (the newest cap when more are kept); entries overwritten while copying are dropped. Returns the count; *total = n */
unsigned agx_jobstamp_read(const struct agx_jobstamp_ring *r, uint64_t from, struct agx_jobstamp *out, unsigned cap, uint64_t *total);
/* SECFIX1 F9: the same, only the entries of jobs made by user context `owner` (the caller's own process); AGX_JOBSTAMP_ANY = all. seq numbers stay the device's, so `from` and *total keep their meaning */
unsigned agx_jobstamp_read_owner(const struct agx_jobstamp_ring *r, uint64_t from, struct agx_jobstamp *out, unsigned cap, uint64_t *total, uint32_t owner);
#endif
