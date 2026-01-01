// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* BATCHRUN harness test: a fake d3d11_test.exe (our own code, no Wine code).
 * Speaks the same switches and markers as the patched Wine test binary: d3d11 --list --single --strict --warp --only a,b --from X --to Y,
 * "WINETESTS-ADAPTER:" line, "AGXTEST start/end" markers, a summary line.
 * Behaviour per test from the environment (comma lists of test names):
 *   FAKE_CRASH (access violation)  FAKE_HANG (sleeps 10 min)  FAKE_EXIT (exit(3) inside the test)  FAKE_REMOVE (prints a device-removed line)  FAKE_FAIL (one "Test failed:")
 *   FAKE_N (number of tests, default 30)  FAKE_INIT_MS (startup cost, default 1500)  FAKE_TEST_MS (per test, default 100)
 * Build: x86_64-w64-mingw32-clang -O1 fake_d3d11_test.c -o fake_d3d11_test.exe */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int listed(const char *envname, const char *name)
{
    const char *p = getenv(envname); size_t n = strlen(name);
    while (p && *p) {
        const char *e = strchr(p, ','); size_t l = e ? (size_t)(e - p) : strlen(p);
        if (l == n && !strncmp(p, name, n)) return 1;
        if (!e) break;
        p = e + 1;
    }
    return 0;
}
static int geti(const char *n, int d) { const char *v = getenv(n); return v ? atoi(v) : d; }

int main(int argc, char **argv)
{
    const char *only = NULL, *from = NULL, *to = NULL; int list = 0, i, n = geti("FAKE_N", 30), started = 0, ended = 0, failures = 0, run = 0;
    ULONGLONG t0 = 0; char names[200][24]; int total = 0, seen_from = 0, seen_to = 0, warp = 0;
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--list")) list = 1;
        else if (!strcmp(argv[i], "--warp")) warp = 1;
        else if (!strcmp(argv[i], "--only") && i + 1 < argc) only = argv[++i];
        else if (!strcmp(argv[i], "--from") && i + 1 < argc) from = argv[++i];
        else if (!strcmp(argv[i], "--to") && i + 1 < argc) to = argv[++i];
    }
    if (n > 200) n = 200;
    for (i = 0; i < n; i++) sprintf(names[i], "test_fake_%03d", i + 1);
    if (!list) { Sleep(geti("FAKE_INIT_MS", 1500)); printf("WINETESTS-ADAPTER: Fake Adapter vid=1414 did=008c warp=%d strict=1\n", warp); fflush(stdout); }
    for (i = 0; i < n; i++) {
        const char *t = names[i];
        if (!seen_from) { if (from && strcmp(from, t)) continue; seen_from = 1; }
        if (to) { if (seen_to && strcmp(to, t)) continue; if (!strcmp(to, t)) seen_to = 1; }
        if (only) { /* --only is a comma list */
            const char *p = only; size_t l = strlen(t); int hit = 0;
            while (*p) { const char *e = strchr(p, ','); size_t k = e ? (size_t)(e - p) : strlen(p); if (k == l && !strncmp(p, t, l)) hit = 1; if (!e) break; p = e + 1; }
            if (!hit) continue;
        }
        if (list) { printf("TEST %s\n", t); continue; }
        total++; started++;
        t0 = GetTickCount64(); printf("AGXTEST start %s\n", t); fflush(stdout);
        Sleep(geti("FAKE_TEST_MS", 100));;
        int f = 0;
        if (listed("FAKE_FAIL", t)) { printf("%s.c:2: Test failed: fake failure\n", t); f = 1; }
        if (listed("FAKE_REMOVE", t)) { printf("%s.c:3: Test failed: Got unexpected hr 0x887a0005 (DXGI_ERROR_DEVICE_REMOVED).\n", t); f = 1; }
        fflush(stdout);
        if (listed("FAKE_EXIT", t)) { fprintf(stderr, "fake exit in %s\n", t); exit(3); }
        if (listed("FAKE_HANG", t)) Sleep(600000);
        if (listed("FAKE_CRASH", t)) { printf("%04x:%s: unhandled exception c0000005 at 0000000000000000\n", (unsigned)GetCurrentProcessId(), t); fflush(stdout); *(volatile int *)0 = 1; }
        failures += f; run += 3;
        printf("AGXTEST end %s %d 0 0 3 %lu\n", t, f, (unsigned long)(GetTickCount64() - t0)); fflush(stdout); ended++;
    }
    if (from && !seen_from) { printf("AGXTEST error --from %s: no such test\n", from); return 2; }
    if (!list) printf("%04x:fake: %d tests executed (0 marked as todo, 0 as flaky, %d failures), 0 skipped.\n", (unsigned)GetCurrentProcessId(), run, failures);
    return failures ? 1 : 0;
}
