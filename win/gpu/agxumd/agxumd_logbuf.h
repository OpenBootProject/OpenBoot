// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_logbuf.h - the write buffer of the UMD log file (agxumd_log.c), portable so that the host tests can run it.
 * Lines are appended to a fixed buffer and written with ONE call when the next line would not fit (or on agx_logbuf_flush).  INTEGRATION.md 028: the log used to open, write and close the file for every
 * line (1.6 ms per frame in M2-PREP 70). */
#pragma once
#include <stddef.h>
#include <string.h>

typedef struct agx_logbuf {
    char *buf;
    size_t cap, len;
    int (*write)(void *user, const char *p, size_t n);   /* one write of n bytes; 0 = ok */
    void *user;
    unsigned long nwrites, nlines;
} agx_logbuf;

static inline void agx_logbuf_flush(agx_logbuf *b)
{
    if (b->len) {
        (void)b->write(b->user, b->buf, b->len);
        b->nwrites++;
        b->len = 0;
    }
}

static inline void agx_logbuf_put(agx_logbuf *b, const char *line, size_t n)
{
    if (n > b->cap) {                     /* a line longer than the buffer: what is buffered first, then the line itself */
        agx_logbuf_flush(b);
        (void)b->write(b->user, line, n);
        b->nwrites++;
        b->nlines++;
        return;
    }
    if (b->len + n > b->cap)
        agx_logbuf_flush(b);
    memcpy(b->buf + b->len, line, n);
    b->len += n;
    b->nlines++;
}
