// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"

#define MAX_TESTS 512

static struct {
    const char *name;
    void (*fn)(void);
} tests[MAX_TESTS];
static int ntests;

static int checks;     /* CHECK* executed by the running test */
static int failures;   /* failed CHECK* in the running test */
static char first_failure[512];
static const char *skip_reason;   /* set by agx_skip() in the running test */

void agx_test_register(const char *name, void (*fn)(void))
{
    if (ntests == MAX_TESTS) {
        fprintf(stderr, "agx_test: more than %d tests\n", MAX_TESTS);
        exit(2);
    }
    tests[ntests].name = name;
    tests[ntests].fn = fn;
    ntests++;
}

static void fail(const char *file, int line, const char *fmt, ...)
{
    if (!failures++) {
        int n = snprintf(first_failure, sizeof first_failure, "%s:%d ", file, line);
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(first_failure + n, sizeof first_failure - n, fmt, ap);
        va_end(ap);
    }
}

void agx_skip(const char *reason) { skip_reason = reason; }

void agx_check(int ok, const char *file, int line, const char *expr)
{
    checks++;
    if (!ok)
        fail(file, line, "%s", expr);
}

void agx_check_eq(unsigned long long a, unsigned long long b, const char *file, int line, const char *expr)
{
    checks++;
    if (a != b)
        fail(file, line, "%s (0x%llx != 0x%llx)", expr, a, b);
}

void agx_check_mem(const void *a, const void *b, size_t n, const char *file, int line, const char *expr)
{
    const uint8_t *x = a, *y = b;

    checks++;
    for (size_t i = 0; i < n; i++) {
        if (x[i] != y[i]) {
            fail(file, line, "%s (differ at offset %zu: 0x%02x != 0x%02x)", expr, i, x[i], y[i]);
            return;
        }
    }
}

void agx_check_str(const char *a, const char *b, const char *file, int line, const char *expr)
{
    checks++;
    if (!a || !b || strcmp(a, b))
        fail(file, line, "%s (\"%s\" != \"%s\")", expr, a ? a : "(null)", b ? b : "(null)");
}

int main(int argc, char **argv)
{
    const char *only = argc > 1 ? argv[1] : NULL;
    const char *group = strrchr(argv[0], '/');
    int run = 0, pass = 0, skipped = 0;

    /* INTEGRATION.md 066: the UMD's hardware-kept switches are built-in defaults now (agxumd_kmt.h AGXUMD_DEF_*). The host groups check the byte paths of the
     * switch-off build (Python parity, blob sizes, fence order), so they pin 0 here unless the caller set a value (check_perf5_switches.sh runs them with the
     * switches on; test_kmt checks the built-in values themselves with the variables removed) */
    {
        static const char *const off[] = {"AGXUMD_COMPUTEBATCH", "AGXUMD_ASYNC", "AGXUMD_RENDERSCOPE", "AGXUMD_COMPUTESCOPE", "AGXUMD_GENFAST", "AGXUMD_POOLMAP",
                                          "AGXUMD_GENARENA", "AGXUMD_RENDERDEFER", "AGXUMD_CODESAME", "AGXUMD_CLEARHIST", "AGXUMD_BUSY"};

        for (size_t i = 0; i < sizeof off / sizeof off[0]; i++)
            setenv(off[i], "0", 0);
    }

    group = group ? group + 1 : argv[0];
    for (int i = 0; i < ntests; i++) {
        if (only && strcmp(only, tests[i].name))
            continue;
        run++;
        checks = failures = 0;
        skip_reason = NULL;
        tests[i].fn();
        if (skip_reason && !failures) {
            skipped++;
            printf("SKIP %s: %s\n", tests[i].name, skip_reason);
        } else if (failures)
            printf("FAIL %s: %s\n", tests[i].name, first_failure);
        else if (!checks)
            printf("FAIL %s: no CHECK executed\n", tests[i].name);
        else {
            pass++;
            printf("PASS %s\n", tests[i].name);
        }
    }
    if (only && !run) {
        fprintf(stderr, "%s: no test named %s\n", group, only);
        return 2;
    }
    printf("%s: %d/%d pass%s", group, pass, run, skipped ? "" : "\n");
    if (skipped)
        printf(", %d SKIPPED (data not present, see the SKIP lines)\n", skipped);
    return pass + skipped != run;
}
