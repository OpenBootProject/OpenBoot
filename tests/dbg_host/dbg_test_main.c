// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dbg_test.h"
#include "j716s_layout.h"
#include "ob_layout.h"

#define MAX_TESTS 512

/* The layout of every host test is the M5 Pro's: the values the firmware used to hold as literals (j716s_layout.h). The firmware derives them at the
 * start of _start_c; test_devlayout.c checks that derivation against these. */
__attribute__((weak)) struct ob_layout ob_layout = { /* weak: test_oblayout links the real one */
    .state = OB_LAYOUT_READY,
    .lifeline_log_base = M5_LIFELINE_LOG_BASE,
    .dbg_base = M5_DBG_REGION_BASE,
    .fd_base = M5_FD_BASE_DEFAULT,
    .dram_base = M5_DRAM_BASE,
    .dram_end = M5_DRAM_END,
    .dram_source = 1,
    .fd_source = OB_FD_FROM_HEADER,
};

static struct {
    const char *name;
    void (*fn)(void);
} tests[MAX_TESTS];
static int ntests;

static int checks;     /* CHECK* executed by the running test */
static int failures;   /* failed CHECK* in the running test */
static char first_failure[512];

void dbg_test_register(const char *name, void (*fn)(void))
{
    if (ntests == MAX_TESTS) {
        fprintf(stderr, "dbg_test: more than %d tests\n", MAX_TESTS);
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

void dbg_check(int ok, const char *file, int line, const char *expr)
{
    checks++;
    if (!ok)
        fail(file, line, "%s", expr);
}

void dbg_check_eq(unsigned long long a, unsigned long long b, const char *file, int line, const char *expr)
{
    checks++;
    if (a != b)
        fail(file, line, "%s (0x%llx != 0x%llx)", expr, a, b);
}

void dbg_check_mem(const void *a, const void *b, size_t n, const char *file, int line, const char *expr)
{
    const u8 *x = a, *y = b;

    checks++;
    for (size_t i = 0; i < n; i++) {
        if (x[i] != y[i]) {
            fail(file, line, "%s (differ at offset %zu: 0x%02x != 0x%02x)", expr, i, x[i], y[i]);
            return;
        }
    }
}

void dbg_check_str(const char *a, const char *b, const char *file, int line, const char *expr)
{
    checks++;
    if (!a || !b || strcmp(a, b))
        fail(file, line, "%s (\"%s\" != \"%s\")", expr, a ? a : "(null)", b ? b : "(null)");
}

int main(int argc, char **argv)
{
    const char *only = argc > 1 ? argv[1] : NULL;
    const char *group = strrchr(argv[0], '/');
    int run = 0, pass = 0;

    group = group ? group + 1 : argv[0];
    for (int i = 0; i < ntests; i++) {
        if (only && strcmp(only, tests[i].name))
            continue;
        run++;
        checks = failures = 0;
        tests[i].fn();
        if (failures)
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
    printf("%s: %d/%d pass\n", group, pass, run);
    return pass != run;
}
