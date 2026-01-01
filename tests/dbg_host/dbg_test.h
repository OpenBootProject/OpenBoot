// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Minimal host test runner. TEST() registers through a constructor; dbg_test_main.c runs them. */
#ifndef DBG_TEST_H
#define DBG_TEST_H

#include <stddef.h>
#include "types.h"

void dbg_test_register(const char *name, void (*fn)(void));
void dbg_check(int ok, const char *file, int line, const char *expr);
void dbg_check_eq(unsigned long long a, unsigned long long b, const char *file, int line, const char *expr);
void dbg_check_mem(const void *a, const void *b, size_t n, const char *file, int line, const char *expr);
void dbg_check_str(const char *a, const char *b, const char *file, int line, const char *expr);

#define TEST(name)                                                                            \
    static void name(void);                                                                   \
    __attribute__((constructor)) static void register_##name(void) { dbg_test_register(#name, name); } \
    static void name(void)

#define CHECK(c) dbg_check((c) != 0, __FILE__, __LINE__, #c)
#define CHECK_EQ(a, b) dbg_check_eq((unsigned long long)(a), (unsigned long long)(b), __FILE__, __LINE__, #a " == " #b)
#define CHECK_MEM(a, b, n) dbg_check_mem((a), (b), (n), __FILE__, __LINE__, #a " == " #b)
#define CHECK_STR(a, b) dbg_check_str((a), (b), __FILE__, __LINE__, #a " == " #b)

#endif
