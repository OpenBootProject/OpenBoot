/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * Formatting, the trace ring and the string helpers of the debug core. The debug core may not call
 * libc string functions (spec 5.1 allow-list), so these replace them.
 */

#ifndef DBG_UTIL_H
#define DBG_UTIL_H

#include <stdarg.h>

#include "types.h"

/* %c %s %d %u %x %ld %lu %lx %llx %p %%, width, the 0 flag and %.*s. Returns the full length; the
 * output is always NUL-terminated. */
int dbg_snprintf(char *buf, u32 size, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
int dbg_vsnprintf(char *buf, u32 size, const char *fmt, va_list ap);

/* write_off counts every byte ever written; data[write_off % size] is the next byte. */
struct dbg_ring {
    volatile u64 write_off;
    u32 size;
    char *data;
};

/* One line into the trace ring (header at DBG_TRACE_HDR_OFF, data at DBG_TRACE_OFF); a missing
 * '\n' is appended. */
void dbg_trace(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
struct dbg_ring *dbg_trace_ring(void);

/* Copies up to max bytes from *cursor on and advances it. A cursor the writer has lapped, or one
 * ahead of write_off (the ring was reset), resumes at the first whole line still in the ring. */
u32 dbg_ring_read(const struct dbg_ring *r, u64 *cursor, char *dst, u32 max);

void *dbg_memmove(void *d, const void *s, u32 n);
u32 dbg_strlen(const char *s);
int dbg_strcmp(const char *a, const char *b);
int dbg_strncmp(const char *a, const char *b, u32 n);
/* 0..15, or -1 for a non-hex character. */
int dbg_hex_val(char c);
/* Two lowercase hex digits, no NUL. */
void dbg_hex_byte(char out[2], u8 v);
/* CRC-32 as zlib.crc32 computes it: start with 0 and chain the return value over the pieces. */
u32 dbg_crc32(u32 crc, const void *p, u64 n);

#endif
