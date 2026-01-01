// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Minimal host test runner, a copy of tests/dbg_host/dbg_test.h. TEST() registers through a
 * constructor; agx_test_main.c runs them. */
#ifndef AGX_TEST_H
#define AGX_TEST_H

#include <stddef.h>
#include <stdint.h>

void agx_test_register(const char *name, void (*fn)(void));
void agx_check(int ok, const char *file, int line, const char *expr);
void agx_check_eq(unsigned long long a, unsigned long long b, const char *file, int line, const char *expr);
void agx_check_mem(const void *a, const void *b, size_t n, const char *file, int line, const char *expr);
void agx_check_str(const char *a, const char *b, const char *file, int line, const char *expr);

/* The test cannot run here (a data file it needs is absent): call this FIRST and return.  The runner prints "SKIP name: reason" and counts it
 * apart from PASS; a skipped test is never reported as passing. */
void agx_skip(const char *reason);

#define TEST(name)                                                                            \
    static void name(void);                                                                   \
    __attribute__((constructor)) static void register_##name(void) { agx_test_register(#name, name); } \
    static void name(void)

#define CHECK(c) agx_check((c) != 0, __FILE__, __LINE__, #c)
#define CHECK_EQ(a, b) agx_check_eq((unsigned long long)(a), (unsigned long long)(b), __FILE__, __LINE__, #a " == " #b)
#define CHECK_MEM(a, b, n) agx_check_mem((a), (b), (n), __FILE__, __LINE__, #a " == " #b)
#define CHECK_STR(a, b) agx_check_str((a), (b), __FILE__, __LINE__, #a " == " #b)

#endif
