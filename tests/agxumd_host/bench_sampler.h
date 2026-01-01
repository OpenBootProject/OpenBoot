// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* PERFCPU.md: a poor man's profiler for the host benches (no perf / gdb on the build host): SIGPROF every 1 ms records the interrupted PC; bench_sampler_dump prints the PC histogram
 * (resolve with addr2line -f -e <exe> -a <pc>; the exe is non-PIE, built with -g -no-pie).  Test tooling only. */
#ifndef BENCH_SAMPLER_H
#define BENCH_SAMPLER_H
#define _GNU_SOURCE
#include <signal.h>
#include <sys/time.h>
#include <ucontext.h>
#include <execinfo.h>
#include <stdio.h>
#include <stdlib.h>
static unsigned long g_bs_pc[1 << 20], g_bs_c1[1 << 20], g_bs_c2[1 << 20];
static volatile unsigned g_bs_n;
static void bs_handler(int sig, siginfo_t *si, void *uc)
{
    (void)sig; (void)si;
    if (g_bs_n < (1u << 20)) {
        void *bt[6];
        int n = backtrace(bt, 6);

        g_bs_pc[g_bs_n] = (unsigned long)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP];
        g_bs_c1[g_bs_n] = n > 3 ? (unsigned long)bt[3] : 0;      /* [0] handler, [1] the signal trampoline, [2] the interrupted function's frame, [3] its caller */
        g_bs_c2[g_bs_n] = n > 4 ? (unsigned long)bt[4] : 0;
        g_bs_n++;
    }
}
static void bench_sampler_start(void)
{
    struct sigaction sa = { 0 };
    struct itimerval it = { { 0, 1000 }, { 0, 1000 } };

    sa.sa_sigaction = bs_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGPROF, &sa, NULL);
    setitimer(ITIMER_PROF, &it, NULL);
}
static void bench_sampler_dump(const char *path)
{
    struct itimerval off = { { 0, 0 }, { 0, 0 } };
    FILE *f;
    unsigned i;

    setitimer(ITIMER_PROF, &off, NULL);
    f = fopen(path, "w");
    for (i = 0; f && i < g_bs_n; i++)
        fprintf(f, "%lx %lx %lx\n", g_bs_pc[i], g_bs_c1[i], g_bs_c2[i]);
    if (f)
        fclose(f);
}
#endif
