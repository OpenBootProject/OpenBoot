/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Stage-1 shim: route stdio to the UART debug logger. */

#ifndef OPENBOOT_SYSINC_STDIO_H
#define OPENBOOT_SYSINC_STDIO_H

int debug_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#define printf(...) debug_printf(__VA_ARGS__)
#define fprintf(stream, ...) debug_printf(__VA_ARGS__)
int snprintf(char *str, size_t size, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
#define stderr ((void *)0)
#define stdout ((void *)0)

#endif
