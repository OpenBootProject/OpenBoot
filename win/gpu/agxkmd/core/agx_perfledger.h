// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* NATIVE-PERF S0: the KMD perf ledger. Per user process, the sums and a log2 histogram of the stage times of its render submissions, the cache-maintenance bytes
 * and time, the passes and chained blobs, the P-state at job end and the firmware's "powered" word. Log-only and opt-in (registry / runtime knob PerfLedger, wddm/agx_wddm.c): the glue feeds one
 * agx_pl_job per completed submission from the sq thread and prints the lines from the poll DPC; nothing here decides anything.
 *
 * Pure and freestanding (stdint, string): no OS call, no printf. The caller serialises (one spin lock).
 *
 * Lines (key=value, machine readable; tools/agxpkg/perfledger.py parses them; the last line of a pid is its total, the counts are cumulative, a delta is two lines subtracted):
 *   PL v1 pid=<n> img=<name> jobs=<n> passes=<n> chains=<n> c0kib=<n> c1kib=<n> pst=<state>:<jobs>,... pow=<jobs with the firmware's e71c word = 1>
 *   PL v1 pid=<n> s1 ddi_thr=<n>:<sum us>:<max us> cache0=... prepare=... kick_ta=...        (stages 0-3)
 *   PL v1 pid=<n> s2 ta=... ta_3d=... d3=... end_seen=...                                     (stages 4-7)
 *   PL v1 pid=<n> s3 cache1=... report=... total=...                                          (stages 8-10)
 *   PLH v1 pid=<n> <stage> <bucket>:<count> ...                                               (histograms, nonzero buckets; PerfLedger 2)
 * A bucket b holds the values us with floor(log2(us)) + 1 == b (b 0 = 0 us), the last bucket everything above. n = samples of that stage (a stage the job could not measure is not counted).
 *
 * Stages (us): ddi_thr = SubmitCommandVirtual -> the sq thread took it; cache0 = the cache hook's phase 0 (before the prepare); prepare = agx_rnd_prepare; kick_ta = first doorbell -> TA start (CQ stamp,
 * only when the stamp clock is the generic timer's); ta, ta_3d, d3 = the CQ stamps (KickLat bit 0, which PerfLedger turns on); end_seen = the job's last end stamp -> the stamp loop saw it; cache1 = the
 * cache hook's phase 1 (after the job); report = core return -> dxgkrnl told; total = ddi -> reported. A chain of N passes has one record of the LAST pass's stamps (the chain's passes count in `passes`). */
#ifndef AGX_PERFLEDGER_H
#define AGX_PERFLEDGER_H

#include <stddef.h>
#include <stdint.h>

#define AGX_PL_PROCS 24u
#define AGX_PL_NAME 24u         /* image name bytes kept, with the NUL (AGX_CHURN_NAME) */
#define AGX_PL_BUCKETS 20u      /* bucket 19 = 262144 us and above */
#define AGX_PL_PSTATES 16u      /* P-states 0..15; a state above that is counted in 15 */
#define AGX_PL_NA ((int64_t)-999999) /* a stage the job could not measure (the same value as AGX_KICKLAT_NA) */

enum agx_pl_stage {
    AGX_PLS_DDI_THR, AGX_PLS_CACHE0, AGX_PLS_PREPARE, AGX_PLS_KICK_TA,
    AGX_PLS_TA, AGX_PLS_TA_3D, AGX_PLS_D3, AGX_PLS_END_SEEN,
    AGX_PLS_CACHE1, AGX_PLS_REPORT, AGX_PLS_TOTAL,
    AGX_PLS_N
};

struct agx_pl_stat {
    uint64_t n, sum_us, max_us;
    uint32_t hist[AGX_PL_BUCKETS];
};

struct agx_pl_proc {
    uint32_t used;                  /* 0 = free slot */
    uint32_t pid;
    char img[AGX_PL_NAME];
    uint64_t jobs, passes, chains;
    uint64_t c0_bytes, c1_bytes;
    uint64_t powered;               /* jobs whose end-of-job e71c word was 1 */
    uint32_t pstate[AGX_PL_PSTATES]; /* jobs by the P-state at job end */
    struct agx_pl_stat st[AGX_PLS_N];
    uint64_t emitted_jobs;          /* jobs at the last emission (the glue prints a process when jobs moved) */
};

struct agx_pl {
    struct agx_pl_proc p[AGX_PL_PROCS];
    uint64_t evicted;               /* slots taken over from the process with the fewest jobs */
};

/* what the glue hands over per completed render submission; a stage it could not measure is AGX_PL_NA (anything negative is skipped) */
struct agx_pl_job {
    int64_t us[AGX_PLS_N];
    uint64_t c0_bytes, c1_bytes;
    uint32_t passes;                /* passes of the blob (0 / 1 = one) */
    uint32_t pstate;                /* P-state at job end, 0xffffffff = not read */
    uint32_t powered;               /* e71c at job end, 0xffffffff = not read */
};

void agx_pl_init(struct agx_pl *pl);
/* the slot of (pid, img): found, else a free one, else the one with the fewest jobs is taken over (counted in `evicted`). A pid whose image changed is a new process. Never NULL for a valid pl */
struct agx_pl_proc *agx_pl_slot(struct agx_pl *pl, uint32_t pid, const char *img);
/* the slot of (pid, img) when it exists (no creation), else NULL */
struct agx_pl_proc *agx_pl_find(struct agx_pl *pl, uint32_t pid, const char *img);
void agx_pl_job(struct agx_pl_proc *p, const struct agx_pl_job *j);
unsigned agx_pl_bucket(uint64_t us);
const char *agx_pl_stage_name(unsigned stage);

/* Formatting into buf (cap bytes, always NUL terminated); each returns the length, 0 when nothing is to be said (an empty histogram). `which` of agx_pl_fmt_stages: 1, 2 or 3. agx_pl_fmt_hist: one stage. */
size_t agx_pl_fmt_head(const struct agx_pl_proc *p, char *buf, size_t cap);
size_t agx_pl_fmt_stages(const struct agx_pl_proc *p, unsigned which, char *buf, size_t cap);
size_t agx_pl_fmt_hist(const struct agx_pl_proc *p, unsigned stage, char *buf, size_t cap);

#endif
