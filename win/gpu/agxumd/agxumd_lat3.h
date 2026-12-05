// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_lat3.h - PERF.md section 7: the UMD side of one ExecuteCommandLists, in QPC ticks (agx_query_now_ticks), as the LAT3 line.
 * Switch AGXUMD_LATLOG / HKLM\SOFTWARE\AgxUmd\LatLog (default 0), read at the first ExecuteCommandLists. Off: every stamp site is one load of g_agx_lat3.on and a branch. On: the DDI layer sets the
 * line sink (agxumd_log.c: a buffered file of its own, AGXUMD_LATFILE or %TEMP%\agxumd-lat3-<pid>.txt), so the measurement does not need the UMD log (which costs per line).
 * One queue per device is serialised by the runtime, so the record is a global, not per thread.
 *   enter          the ECL DDI was entered
 *   gen            generator v1 pass building, split scene (agx_scene_build) / image (agx_g1_build_multi) / place (the pools: allocation, lock, copy, unlock), with the kernel lock calls and bytes
 *   pre            enter -> the first SubmitCommandCb (uploads, copies, generation, range tables)
 *   submitcb       the SubmitCommandCb calls, summed
 *   wait           the completion waits (kernel wait on the monitored fence, or the spin), summed: the KMD + GPU time as the UMD sees it
 *   post           the last wake -> ECL return (readbacks, query stamps)
 *   gap            the previous ECL return -> this enter (the application and the runtime: record, Signal, the app's wait and wake, Map) */
#ifndef AGXUMD_LAT3_H
#define AGXUMD_LAT3_H
#include <stdint.h>

typedef struct agx_lat3 {
    int on;                            /* -1 not read yet, 0 off, 1 on (LatLog, or the NATIVE-PERF S0 ledger: agxumd_ledger.h) */
    int quiet;                         /* 1 = on only for the ledger: the stamps are taken, no LAT3 line is written */
    void (*emit)(const char *line);    /* the line sink (NULL: the front's log) */
    uint64_t t_enter, t_first_sub, t_last_wake, t_prev_exit;
    uint64_t submit_ticks, wait_ticks;
    uint64_t gen_scene, gen_image, gen_place, lock_ticks, pool_bytes;
    uint32_t subs, locks, passes, frames;
    uint64_t mk[6];                    /* PERF8: stamps: 0 before agx_submit_from_cl, 1 after it, 2 before submit_placed */
    uint64_t pl_alloc, pl_copy, pl_free;   /* PERF8: place split: agx_kmt_alloc_buffer_at, the memcpy / memset of the pool, agx_gen1_release (agx_kmt_free_keep) */
    uint64_t p9_settle, p9_reldone, p9_pvwait, p9_freeh;   /* PERF9: async_settle wait, front_release_done (incl. agx_gen1_release), contended g_pv_cs wait, free_handle (kernel) time */
    uint32_t p9_pvn, p9_freehn, p9_settle_n;
} agx_lat3;

extern agx_lat3 g_agx_lat3;
#define AGX_LAT3_MARK(i) do { if (g_agx_lat3.on > 0) g_agx_lat3.mk[i] = agx_query_now_ticks(); } while (0)
#define AGX_LAT3_ON() (g_agx_lat3.on > 0)

uint64_t agx_query_now_ticks(void);
/* ECL enter (reads the switch the first time) / exit (formats and emits the line); log/log_user: the sink when g_agx_lat3.emit is NULL */
void agx_lat3_enter(void);
void agx_lat3_exit(void (*log)(void *user, const char *line), void *log_user);
/* one SubmitCommandCb [t0, t1) and its completion wait ending at t2 (0 = not waited: AsyncSubmit) */
static inline void agx_lat3_submit(uint64_t t0, uint64_t t1, uint64_t t2)
{
    if (!AGX_LAT3_ON())
        return;
    if (!g_agx_lat3.t_first_sub)
        g_agx_lat3.t_first_sub = t0;
    g_agx_lat3.submit_ticks += t1 - t0;
    if (t2) {
        g_agx_lat3.wait_ticks += t2 - t1;
        g_agx_lat3.t_last_wake = t2;
    }
    g_agx_lat3.subs++;
}
/* a completion wait outside a submission (AsyncSubmit's settle) */
static inline void agx_lat3_wait(uint64_t t0, uint64_t t1)
{
    if (!AGX_LAT3_ON())
        return;
    g_agx_lat3.wait_ticks += t1 - t0;
    g_agx_lat3.t_last_wake = t1;
}
#endif
