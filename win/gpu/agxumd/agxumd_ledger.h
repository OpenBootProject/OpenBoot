// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_ledger.h - NATIVE-PERF S0: the per-process UMD perf ledger.  Logging only, opt-in: with the switch off (the default) every site is one load of g_agx_ul.on and a branch.
 * Switch: AGXUMD_LEDGER=1 in the environment, or the DWORD HKLM\SOFTWARE\AgxUmd\Ledger (the registry form reaches dwm.exe / explorer.exe; they read it at their first ExecuteCommandLists, so restart them after setting it).
 * What it counts, per process, cumulative:
 *   - every flush that executed a list: flushes, ops and passes recorded, the reason it ended (the pass-end reasons of agx_d11_flush) and the UMD stages of agxumd_lat3.h summed over the flushes (build =
 *     scene + image generation, place, SubmitCommandCb calls, completion waits, the kernel lock calls and the bytes written to the pools, the gap to the previous flush);
 *   - the CPU fallbacks, each as calls / time / amount: the re-twiddle of level 0 after a CPU write (amount = texels), VideoProcessorBlt on the CPU (amount = destination texels; refusals counted apart),
 *     CPU copies of memory-only resources, Map for read (a readback: includes the flush and the wait it forces) and Map for write, UpdateSubresource.
 * One machine-readable line (tools/agxpkg/perfledger.py parses it; the last line of a pid is its total, a delta is two lines subtracted):
 *     agxumd: AGXPERF v1 pid=<n> flush=<n> ops=<n> passes=<n> ecl_us=.. build_us=.. place_us=.. submit_us=.. wait_us=.. lock_us=.. locks=.. subs=.. poolkib=.. gap_us=..
 *             retw=<calls>/<us>/<ktexels> vpblt=<calls>/<us>/<ktexels> vprefused=<n> cpucopy=<calls>/<us> maprd=<calls>/<us> mapwr=<calls>/<us> update=<calls>/<us> fr.<reason>=<n> ...
 * Written to the LAT3 file (AGXUMD_LATFILE, else %TEMP%\agxumd-lat3-<pid>.txt: its own buffered file, so a process without a UMD log, dwm, has it) at device destroy, at process detach and while the process
 * keeps flushing, at most every AGX_UL_PERIOD_MS.  Portable: the counters and the formatter live in agxumd_skip.c (no dependency), so every host group that links the front links them. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define AGX_UL_PERIOD_MS 2000u
#define AGX_UL_REASONS 16u

enum agx_ul_ev {
    AGX_ULE_RETWIDDLE, AGX_ULE_VPBLT, AGX_ULE_VPREFUSED, AGX_ULE_CPUCOPY, AGX_ULE_MAPRD, AGX_ULE_MAPWR, AGX_ULE_UPDATE,
    AGX_ULE_N
};

typedef struct agx_ul {
    int on;                                 /* -1 not read yet, 0 off, 1 on (set by agx_lat3_enter at the first flush) */
    void (*periodic)(void);                 /* the line writer of the Windows UMD (agx_ul_emit); NULL in the host tests */
    unsigned long long ev[AGX_ULE_N][3];    /* calls, ticks, amount */
    unsigned long long flush, ops, passes;
    unsigned long long ecl, build, place, submit, wait, lock, locks, subs, pool_bytes, gap;   /* ticks, counts, bytes */
    unsigned long long reasons[AGX_UL_REASONS];
    const char *reason_name[AGX_UL_REASONS];
    unsigned long long gen;                 /* bumped by every add: the writer skips a line when nothing moved */
    unsigned long long t_period;            /* ticks of the last periodic line */
} agx_ul;

extern agx_ul g_agx_ul;
#define AGX_UL_ON() (g_agx_ul.on > 0)

uint64_t agx_query_now_ticks(void);
uint64_t agx_query_ticks_per_sec(void);

/* sites: t0 = AGX_UL_T0() before the work (0 = off), AGX_UL_END after it */
#define AGX_UL_T0() (AGX_UL_ON() ? agx_query_now_ticks() : 0ull)
#define AGX_UL_END(ev, t0, amount) do { if ((t0) != 0) agx_ul_add((ev), agx_query_now_ticks() - (t0), (unsigned long long)(amount)); } while (0)

void agx_ul_add(unsigned ev, unsigned long long ticks, unsigned long long amount);
/* a flush that executed a list: `reason` index with its name (a string literal), the ops / passes recorded since the previous flush */
void agx_ul_flush(unsigned reason, const char *name, unsigned long long ops, unsigned long long passes);
/* the LAT3 record of that flush (agxumd_lat3.h, ticks): total, build, place, submitcb, wait, lock ticks + count, pool bytes, submissions, the gap to the previous flush */
void agx_ul_ecl(unsigned long long total, unsigned long long build, unsigned long long place, unsigned long long submit, unsigned long long wait,
                unsigned long long lock, unsigned long long locks, unsigned long long pool_bytes, unsigned long long subs, unsigned long long gap);
/* 1 when a periodic line is due at `now` (ticks, hz ticks per second); marks it taken */
int agx_ul_due(unsigned long long now, unsigned long long hz);
unsigned long long agx_ul_generation(void);
/* the line (no "agxumd: " prefix, no newline) into buf; ticks become microseconds with hz.  Returns the length, 0 when buf is too small */
size_t agx_ul_format(char *buf, size_t cap, unsigned long pid, unsigned long long hz);
