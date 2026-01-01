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

/* PKG192: the default mask of package 191, for tests that were written against it */
#define AGX_GG_D191 0x607f93d3dull
/* PKG193: the default mask of package 192 (LEDGER1 joined the default in 193), for tests that pin the LEDGER1-clear form */
#define AGX_GG_D192 0x2ce07f93dbdull
/* PKG194: the default mask of package 193 (SO + GS joined the default in 194), for tests that pin the SO / GS-clear form */
#define AGX_GG_D193 0x22ce07f93dbdull
/* PKG196: the default mask of package 195 (PSUAV + CSFIX joined the default in 196), for tests that pin the PSUAV / CSFIX-clear form */
#define AGX_GG_D195 0x22ce37f93dbdull
/* PKG197: the default mask of package 196 (RTVIEW joined the default in 197), for tests that need the RTVIEW-clear form */
#define AGX_GG_D196 0x62cf37f93dbdull

#define CHECK(c) agx_check((c) != 0, __FILE__, __LINE__, #c)
#define CHECK_EQ(a, b) agx_check_eq((unsigned long long)(a), (unsigned long long)(b), __FILE__, __LINE__, #a " == " #b)
#define CHECK_MEM(a, b, n) agx_check_mem((a), (b), (n), __FILE__, __LINE__, #a " == " #b)
#define CHECK_STR(a, b) agx_check_str((a), (b), __FILE__, __LINE__, #a " == " #b)

#endif
