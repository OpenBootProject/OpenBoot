// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <intrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_M_ARM64)
#define ARCH_NAME "ARM64"
#define ORDERED_MP_NAME "MP-ISB"
#define ORDERED_MP_GATE 0
#elif defined(_M_X64)
#define ARCH_NAME "x64"
#define ORDERED_MP_NAME "MP-LFENCE"
#define ORDERED_MP_GATE 1
#else
#error "tso-litmus supports only native ARM64 and x64"
#endif

#define DEFAULT_ITERATIONS 1000000UL
#define MAX_ITERATIONS 100000000UL
#define EXIT_USAGE_OR_ERROR 1
#define EXIT_GATE_FAILURE 2
#define EXIT_INCONCLUSIVE 3
#define ARRAY_COUNT(a) (sizeof(a) / sizeof((a)[0]))

/* All architectural accesses inside an iteration are in the assembly files. */
extern ULONG64 tso_mp_store(volatile LONG *x, volatile LONG *y);
extern ULONG64 tso_mp_load(volatile LONG *y, volatile LONG *x);
extern ULONG64 tso_mp_ordered_load(volatile LONG *y, volatile LONG *x);
extern ULONG64 tso_sb_relaxed(volatile LONG *own, volatile LONG *peer, volatile LONG *dummy);
extern ULONG64 tso_sb_fenced(volatile LONG *own, volatile LONG *peer, volatile LONG *dummy);
extern ULONG64 tso_sb_locked(volatile LONG *own, volatile LONG *peer, volatile LONG *dummy);

typedef __declspec(align(64)) struct CACHE_LINE_LONG {
    volatile LONG value;
    unsigned char pad[64 - sizeof(LONG)];
} CACHE_LINE_LONG;

typedef __declspec(align(64)) struct SHARED_STATE {
    CACHE_LINE_LONG x;
    CACHE_LINE_LONG y;
    CACHE_LINE_LONG dummy[2];
    volatile LONG arrive;
    volatile LONG release;
    volatile LONG64 result[2];
} SHARED_STATE;

enum TEST_ID {
    TEST_MP,
    TEST_SB_RELAXED,
    TEST_SB_FENCED,
    TEST_SB_LOCKED,
    TEST_MP_ORDERED
};

enum TEST_KIND {
    KIND_MP,
    KIND_SB
};

typedef struct TEST_SPEC {
    const char *name;
    enum TEST_ID id;
    enum TEST_KIND kind;
    int forbidden_is_gate;
} TEST_SPEC;

static const TEST_SPEC g_tests[] = {
    { "MP", TEST_MP, KIND_MP, 1 },
    { "SB-RELAXED", TEST_SB_RELAXED, KIND_SB, 0 },
    { "SB-FENCED", TEST_SB_FENCED, KIND_SB, 1 },
    { "SB-LOCKED", TEST_SB_LOCKED, KIND_SB, 1 },
    { ORDERED_MP_NAME, TEST_MP_ORDERED, KIND_MP, ORDERED_MP_GATE }
};

typedef struct WORKER_ARGS {
    SHARED_STATE *shared;
    const TEST_SPEC *spec;
    unsigned long iterations;
    unsigned int thread_index;
    unsigned long long histogram[4];
} WORKER_ARGS;

static SHARED_STATE g_shared;

/* Interlocked operations are full-fence Win32 handshakes outside the measured region. */
static void full_barrier(SHARED_STATE *shared, LONG *phase)
{
    LONG old_phase = *phase;

    if (InterlockedIncrement(&shared->arrive) == 2) {
        InterlockedExchange(&shared->arrive, 0);
        InterlockedIncrement(&shared->release);
    } else {
        while (InterlockedCompareExchange(&shared->release, 0, 0) == old_phase) {
            YieldProcessor();
        }
    }
    *phase = old_phase + 1;
}

static ULONG64 execute_measurement(const WORKER_ARGS *args)
{
    SHARED_STATE *s = args->shared;
    unsigned int tid = args->thread_index;

    if (args->spec->kind == KIND_MP) {
        if (tid == 0) {
            return tso_mp_store(&s->x.value, &s->y.value);
        }
        if (args->spec->id == TEST_MP_ORDERED) {
            return tso_mp_ordered_load(&s->y.value, &s->x.value);
        }
        return tso_mp_load(&s->y.value, &s->x.value);
    }

    {
        volatile LONG *own = tid == 0 ? &s->x.value : &s->y.value;
        volatile LONG *peer = tid == 0 ? &s->y.value : &s->x.value;
        volatile LONG *dummy = &s->dummy[tid].value;

        switch (args->spec->id) {
        case TEST_SB_RELAXED:
            return tso_sb_relaxed(own, peer, dummy);
        case TEST_SB_FENCED:
            return tso_sb_fenced(own, peer, dummy);
        case TEST_SB_LOCKED:
            return tso_sb_locked(own, peer, dummy);
        default:
            return 0;
        }
    }
}

static DWORD WINAPI litmus_worker(LPVOID parameter)
{
    WORKER_ARGS *args = (WORKER_ARGS *)parameter;
    SHARED_STATE *s = args->shared;
    unsigned int tid = args->thread_index;
    unsigned long iteration;
    LONG phase = 0;

    for (iteration = 0; iteration < args->iterations; ++iteration) {
        ULONG64 outcome;

        if (tid == 0) {
            InterlockedExchange(&s->x.value, 0);
            InterlockedExchange(&s->y.value, 0);
        }
        InterlockedExchange(&s->dummy[tid].value, 0);
        full_barrier(s, &phase);

        outcome = execute_measurement(args);

        InterlockedExchange64(&s->result[tid], (LONG64)outcome);
        full_barrier(s, &phase);

        if (tid == 0) {
            unsigned int result0 = (unsigned int)InterlockedCompareExchange64(&s->result[0], 0, 0);
            unsigned int result1 = (unsigned int)InterlockedCompareExchange64(&s->result[1], 0, 0);
            unsigned int index = args->spec->kind == KIND_MP
                               ? (result1 & 3U)
                               : ((result0 & 1U) | ((result1 & 1U) << 1));
            ++args->histogram[index];
        }
    }
    return 0;
}

static void print_histogram(const TEST_SPEC *spec, const unsigned long long histogram[4])
{
    if (spec->kind == KIND_MP) {
        printf("TSO-LITMUS-HIST arch=%s test=%s outcomes=rY,rX 0,0=%llu 0,1=%llu 1,0=%llu 1,1=%llu\n",
               ARCH_NAME, spec->name, histogram[0], histogram[2], histogram[1], histogram[3]);
    } else {
        printf("TSO-LITMUS-HIST arch=%s test=%s outcomes=r0,r1 0,0=%llu 0,1=%llu 1,0=%llu 1,1=%llu\n",
               ARCH_NAME, spec->name, histogram[0], histogram[2], histogram[1], histogram[3]);
    }
}

static unsigned long long forbidden_count(const TEST_SPEC *spec, const unsigned long long histogram[4])
{
    if (spec->id == TEST_SB_RELAXED) {
        return 0; /* Both-zero is allowed by TSO, so relaxed SB has no forbidden outcome. */
    }
    return spec->kind == KIND_MP ? histogram[1] : histogram[0];
}

static int run_test(const TEST_SPEC *spec, unsigned long iterations,
                    unsigned long cpu0, unsigned long cpu1,
                    unsigned long long histogram[4])
{
    WORKER_ARGS args[2];
    HANDLE threads[2] = { NULL, NULL };
    DWORD wait_result;
    DWORD error = ERROR_SUCCESS;
    unsigned int i;

    ZeroMemory(&g_shared, sizeof(g_shared));
    ZeroMemory(args, sizeof(args));
    for (i = 0; i < 2; ++i) {
        args[i].shared = &g_shared;
        args[i].spec = spec;
        args[i].iterations = iterations;
        args[i].thread_index = i;
    }

    for (i = 0; i < 2; ++i) {
        threads[i] = CreateThread(NULL, 0, litmus_worker, &args[i], CREATE_SUSPENDED, NULL);
        if (threads[i] == NULL) {
            error = GetLastError();
            goto exit;
        }
    }
    for (i = 0; i < 2; ++i) {
        unsigned long cpu = i == 0 ? cpu0 : cpu1;
        if (SetThreadAffinityMask(threads[i], ((ULONG_PTR)1) << cpu) == 0) {
            error = GetLastError();
            goto exit;
        }
    }
    for (i = 0; i < 2; ++i) {
        if (ResumeThread(threads[i]) == (DWORD)-1) {
            error = GetLastError();
            goto exit;
        }
    }

    wait_result = WaitForMultipleObjects(2, threads, TRUE, INFINITE);
    if (wait_result != WAIT_OBJECT_0) {
        error = wait_result == WAIT_FAILED ? GetLastError() : ERROR_GEN_FAILURE;
        goto exit;
    }
    for (i = 0; i < 2; ++i) {
        DWORD thread_status = ERROR_GEN_FAILURE;
        if (!GetExitCodeThread(threads[i], &thread_status) || thread_status != 0) {
            error = thread_status;
            goto exit;
        }
    }

    memcpy(histogram, args[0].histogram, sizeof(args[0].histogram));

exit:
    for (i = 0; i < 2; ++i) {
        if (threads[i] != NULL) {
            CloseHandle(threads[i]);
        }
    }
    if (error != ERROR_SUCCESS) {
        printf("TSO-LITMUS-ERROR arch=%s test=%s win32=%lu\n", ARCH_NAME, spec->name, error);
        return EXIT_USAGE_OR_ERROR;
    }
    print_histogram(spec, histogram);
    printf("TSO-LITMUS arch=%s test=%s iterations=%lu pair=%lu,%lu forbidden=%llu\n",
           ARCH_NAME, spec->name, iterations, cpu0, cpu1, forbidden_count(spec, histogram));
    if (spec->id == TEST_SB_RELAXED) {
        printf("TSO-LITMUS-NOTE arch=%s test=%s both-zero=%llu verdict=ALLOWED\n",
               ARCH_NAME, spec->name, histogram[0]);
    }
    return 0;
}

static int parse_bounded(const char *text, unsigned long maximum, unsigned long *value)
{
    char *end = NULL;
    unsigned long parsed = strtoul(text, &end, 10);

    if (end == text || end == NULL || *end != '\0' || parsed > maximum) {
        return 0;
    }
    *value = parsed;
    return 1;
}

static void usage(const char *program)
{
    printf("Usage: %s weak|tso [iterations [cpu0 cpu1]]\n", program);
    printf("iterations: 1..%lu (default %lu); CPUs default to 0 and min(8,n-1).\n",
           MAX_ITERATIONS, DEFAULT_ITERATIONS);
    printf("exit: 0=PASS, 2=gate FAIL, 3=weak MP INCONCLUSIVE, 1=usage/setup error.\n");
}

int main(int argc, char **argv)
{
    SYSTEM_INFO system_info;
    unsigned long processors;
    unsigned long iterations = DEFAULT_ITERATIONS;
    unsigned long cpu0 = 0;
    unsigned long cpu1;
    unsigned long long histogram[4];
    unsigned long long mp_forbidden = 0;
    int weak;
    int failed = 0;
    unsigned int i;

    if (argc < 2 || argc > 5 || argc == 4 ||
        (strcmp(argv[1], "weak") != 0 && strcmp(argv[1], "tso") != 0)) {
        usage(argv[0]);
        return EXIT_USAGE_OR_ERROR;
    }
    weak = strcmp(argv[1], "weak") == 0;
    if (argc >= 3 && (!parse_bounded(argv[2], MAX_ITERATIONS, &iterations) || iterations == 0)) {
        usage(argv[0]);
        return EXIT_USAGE_OR_ERROR;
    }

    GetSystemInfo(&system_info);
    processors = system_info.dwNumberOfProcessors;
    if (processors < 2) {
        printf("TSO-LITMUS-ERROR arch=%s reason=need-two-vCPUs processors=%lu\n", ARCH_NAME, processors);
        return EXIT_USAGE_OR_ERROR;
    }
    cpu1 = processors <= 8 ? processors - 1 : 8;
    if (argc == 5) {
        if (!parse_bounded(argv[3], 63, &cpu0) || !parse_bounded(argv[4], 63, &cpu1)) {
            usage(argv[0]);
            return EXIT_USAGE_OR_ERROR;
        }
    }
    if (cpu0 == cpu1 || cpu0 >= processors || cpu1 >= processors) {
        printf("TSO-LITMUS-ERROR arch=%s reason=bad-cpu-pair pair=%lu,%lu processors=%lu\n",
               ARCH_NAME, cpu0, cpu1, processors);
        return EXIT_USAGE_OR_ERROR;
    }

    printf("TSO-LITMUS-CONFIG arch=%s expectation=%s processors=%lu\n",
           ARCH_NAME, weak ? "weak" : "tso", processors);
    for (i = 0; i < ARRAY_COUNT(g_tests); ++i) {
        unsigned long long forbidden;
        int rc = run_test(&g_tests[i], iterations, cpu0, cpu1, histogram);
        if (rc != 0) {
            return rc;
        }
        forbidden = forbidden_count(&g_tests[i], histogram);
        if (g_tests[i].id == TEST_MP) {
            mp_forbidden = forbidden;
            if ((weak && forbidden != 0) || (!weak && forbidden == 0)) {
                continue;
            }
            if (!weak) {
                failed = 1;
            }
        } else {
            if (weak && g_tests[i].id == TEST_MP_ORDERED && forbidden == 0) {
                printf("TSO-LITMUS-NOTE arch=%s test=%s status=INCONCLUSIVE reason=zero-is-not-weak-ordering-proof\n",
                       ARCH_NAME, g_tests[i].name);
            }
            if (g_tests[i].forbidden_is_gate && forbidden != 0) {
                failed = 1;
            }
        }
    }

    if (failed) {
        printf("TSO-LITMUS-RESULT arch=%s expectation=%s status=FAIL\n",
               ARCH_NAME, weak ? "weak" : "tso");
        return EXIT_GATE_FAILURE;
    }
    if (weak && mp_forbidden == 0) {
        printf("TSO-LITMUS-RESULT arch=%s expectation=weak status=INCONCLUSIVE reason=MP-forbidden-zero\n",
               ARCH_NAME);
        return EXIT_INCONCLUSIVE;
    }
    printf("TSO-LITMUS-RESULT arch=%s expectation=%s status=PASS\n",
           ARCH_NAME, weak ? "weak" : "tso");
    return 0;
}
